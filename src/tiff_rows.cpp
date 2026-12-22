#include "tiff_rows.h"
#include "jpeg_file.h"
#include "system_memory.h"
#include "together.h"
#include <QFile>
#include <QtEndian>
#include <algorithm>
#include <cerrno>
#include <map>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
namespace {
std::atomic<quint64> done{0};
struct Input {
  QFile file;
  quint64 size = 0;
  bool little = true;
  explicit Input(const QString &path) : file(path) {
    struct stat st{};
    if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered) ||
        fstat(file.handle(), &st) || !S_ISREG(st.st_mode))
      throw std::runtime_error("TIFF: cannot open the file");
    size = quint64(st.st_size);
  }
  // Never a mapping: an unplugged disk is an error then, not a crash.
  void get(quint64 at, void *out, quint64 count) const {
    if (at > size || count > size - at)
      throw std::runtime_error("TIFF: data outside the file");
    for (auto *to = static_cast<char *>(out); count;) {
      const auto n = ::pread(file.handle(), to, size_t(count), off_t(at));
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        throw std::runtime_error("TIFF: incomplete input");
      to += n;
      at += quint64(n);
      count -= quint64(n);
    }
  }
  template <typename T> T number(const char *p) const {
    return little ? qFromLittleEndian<T>(p) : qFromBigEndian<T>(p);
  }
};
// Where the rows of the picture are.
struct Rows {
  int width = 0, height = 0, bytesPerSample = 0;
  quint64 row = 0, perStrip = 0; // bytes; rows
  std::vector<quint64> strips;
};
// Reads the first directory of a classic TIFF (up to 4 GB). False when it is
// not the plain kind of file this is for.
bool parse(Input &in, Rows &rows) {
  char head[8];
  in.get(0, head, sizeof head);
  in.little = head[0] == 'I';
  if ((head[0] != 'I' && head[0] != 'M') || head[1] != head[0] ||
      in.number<quint16>(head + 2) != 42)
    return false;
  const quint64 directory = in.number<quint32>(head + 4);
  char two[2];
  in.get(directory, two, 2);
  const quint64 fields = in.number<quint16>(two);
  std::vector<char> table(size_t(fields * 12));
  in.get(directory + 2, table.data(), table.size());
  std::map<int, std::vector<quint64>> values;
  for (quint64 i = 0; i < fields; ++i) {
    const char *entry = table.data() + i * 12;
    const int tag = in.number<quint16>(entry),
              type = in.number<quint16>(entry + 2);
    const quint64 count = in.number<quint32>(entry + 4);
    static constexpr int known[] = {256, 257, 258, 259, 262, 266, 273, 277,
                                    278, 279, 284, 322, 324, 339};
    if (std::find(std::begin(known), std::end(known), tag) == std::end(known))
      continue;
    const quint64 each = type == 3 ? 2 : type == 4 ? 4 : 0;
    if (!each || !count || count > 1000000 || values.contains(tag))
      return false;
    std::vector<char> bytes(size_t(count * each));
    if (bytes.size() <= 4)
      std::copy_n(entry + 8, bytes.size(), bytes.begin());
    else
      in.get(in.number<quint32>(entry + 8), bytes.data(), bytes.size());
    auto &list = values[tag];
    for (quint64 k = 0; k < count; ++k)
      list.push_back(each == 2 ? in.number<quint16>(bytes.data() + 2 * k)
                               : in.number<quint32>(bytes.data() + 4 * k));
  }
  // Whether every value of a field is `wanted` (or it is absent, if allowed).
  auto all = [&](int tag, quint64 wanted, bool mayBeAbsent) {
    const auto it = values.find(tag);
    return it == values.end()
               ? mayBeAbsent
               : std::all_of(it->second.begin(), it->second.end(),
                             [&](quint64 v) { return v == wanted; });
  };
  auto one = [&](int tag, quint64 absent) {
    const auto it = values.find(tag);
    return it == values.end() ? absent : it->second.front();
  };
  if (!all(259, 1, false) || !all(262, 2, false) || !all(266, 1, true) ||
      !all(277, 3, false) || !all(284, 1, true) || !all(339, 1, true) ||
      values.contains(322) || values.contains(324) || !values.contains(273) ||
      !values.contains(279) || values[258].size() != 3 ||
      !(all(258, 8, false) || all(258, 16, false)))
    return false;
  const quint64 width = one(256, 0), height = one(257, 0);
  if (!width || !height || width > 1000000 || height > 1000000)
    return false;
  rows.width = int(width);
  rows.height = int(height);
  rows.bytesPerSample = int(values[258].front() / 8);
  rows.row = width * 3 * quint64(rows.bytesPerSample);
  rows.perStrip = std::min(height, one(278, height));
  if (!rows.perStrip)
    return false;
  rows.strips = values[273];
  const auto &lengths = values[279];
  if (rows.strips.size() != (height + rows.perStrip - 1) / rows.perStrip ||
      lengths.size() != rows.strips.size())
    return false;
  for (size_t i = 0; i < rows.strips.size(); ++i) {
    const quint64 needed =
        std::min(rows.perStrip, height - i * rows.perStrip) * rows.row;
    if (lengths[i] < needed || rows.strips[i] > in.size ||
        needed > in.size - rows.strips[i])
      return false;
  }
  return true;
}
// Rows [from, from + count) one after another; neighbouring strips at once.
void getRows(const Input &in, const Rows &rows, quint64 from, quint64 count,
             char *out) {
  while (count) {
    quint64 strip = from / rows.perStrip;
    const quint64 inside = from % rows.perStrip,
                  at = rows.strips[strip] + inside * rows.row;
    quint64 n = std::min(count, rows.perStrip - inside);
    while (n < count && strip + 1 < rows.strips.size() &&
           rows.strips[strip + 1] == rows.strips[strip] + rows.perStrip * rows.row) {
      ++strip;
      n = std::min(count, n + rows.perStrip);
    }
    in.get(at, out, n * rows.row);
    out += n * rows.row;
    from += n;
    count -= n;
  }
}
// Which of `from` pixels in a row each of `to` larger ones covers, and what
// part of it they make up.
struct Shares {
  int span; // at most so many each
  std::vector<int> first;
  std::vector<float> part;
  Shares(int from, int to)
      : span((from + to - 1) / to + 1), first(size_t(to)),
        part(size_t(to) * size_t(span)) {
    for (qint64 i = 0; i < to; ++i) {
      // In units of 1/to of a small pixel.
      const qint64 begin = i * from, end = begin + from;
      first[size_t(i)] = int(std::min<qint64>(begin / to, from - span));
      for (qint64 k = 0; k < span; ++k) {
        const qint64 at = (first[size_t(i)] + k) * to;
        const qint64 common = std::min(end, at + to) - std::max(begin, at);
        part[size_t(i * span + k)] =
            float(double(std::max<qint64>(0, common)) / double(from));
      }
    }
  }
};
// Adds `part` of one row of samples to `sums`.
template <typename Sample>
void add(const char *row, bool swapped, float part, std::vector<float> &sums) {
  const auto *in = reinterpret_cast<const Sample *>(row);
  float *sum = sums.data();
  const size_t n = sums.size();
  if (swapped)
    for (size_t i = 0; i < n; ++i)
      sum[i] += float(qbswap(in[i])) * part;
  else
    for (size_t i = 0; i < n; ++i)
      sum[i] += float(in[i]) * part;
}
} // namespace
vips::VImage TiffRows::reduced(const QString &path, const vips::VImage &header,
                               QSize size,
                               const std::shared_ptr<std::atomic_bool> &token) {
  const int threads = JpegFile::threads(16), w = size.width(),
            h = size.height();
  const bool deep = header.format() == VIPS_FORMAT_USHORT;
  if (threads < 2 || w < 2 || h < 2 || header.width() < 64 ||
      header.height() < 64 || w > header.width() / 3 * 2 ||
      h > header.height() / 3 * 2 ||
      quint64(header.width()) * quint64(header.height()) < leastPhoto ||
      header.bands() != 3 || (!deep && header.format() != VIPS_FORMAT_UCHAR) ||
      header.interpretation() !=
          (deep ? VIPS_INTERPRETATION_RGB16 : VIPS_INTERPRETATION_sRGB))
    return {};
  const quint64 bytes = quint64(w) * quint64(h) * 6;
  const auto memory = SystemMemory::now();
  if (memory.availableKiB >= 0 &&
      (memory.low() || memory.availableKiB < qint64(bytes * 4 / 1024)))
    return {};
  try {
    Input in(path);
    Rows rows;
    if (!parse(in, rows) || rows.width != header.width() ||
        rows.height != header.height() || rows.bytesPerSample != (deep ? 2 : 1))
      return {};
    std::unique_ptr<void, decltype(&g_free)> pixels(g_try_malloc(bytes),
                                                    &g_free);
    if (!pixels)
      return {};
    auto *const out = static_cast<quint16 *>(pixels.get());
    const Shares across(rows.width, w), down(rows.height, h);
    // Rows of a very long and narrow picture reduced to a few.
    if (rows.row * quint64(down.span) * quint64(threads) > 256 * 1024 * 1024)
      return {};
    const float scale = deep ? 1.0f : 257.0f; // 8 bits to 16
    // About 1 MiB at a time, whole rows of the result.
    const int band = int(std::clamp<quint64>(
        1024 * 1024 / (rows.row * quint64(down.span)), 1, quint64(h)));
    const bool swapped = in.little != (Q_BYTE_ORDER == Q_LITTLE_ENDIAN);
    std::atomic<int> next{0};
    together(threads, [&](const std::atomic_bool &stop) {
      std::vector<char> buffer(size_t(rows.row) * size_t(band) *
                               size_t(down.span));
      std::vector<float> sums(size_t(rows.width) * 3);
      for (int y; !stop && (y = next.fetch_add(band)) < h;) {
        if (token->load())
          throw std::runtime_error("Anulowano");
        const int last = std::min(h, y + band), top = down.first[size_t(y)],
                  count = down.first[size_t(last - 1)] + down.span - top;
        getRows(in, rows, quint64(top), quint64(count), buffer.data());
        for (int o = y; o < last; ++o) {
          std::fill(sums.begin(), sums.end(), 0.0f);
          for (int i = 0; i < down.span; ++i) {
            const float part = down.part[size_t(o) * size_t(down.span) + size_t(i)];
            const char *row = buffer.data() +
                              size_t(down.first[size_t(o)] + i - top) *
                                  size_t(rows.row);
            if (part == 0.0f)
              continue;
            if (deep)
              add<quint16>(row, swapped, part, sums);
            else
              add<quint8>(row, false, part * scale, sums);
          }
          quint16 *target = out + size_t(o) * size_t(w) * 3;
          const float *part = across.part.data();
          for (int x = 0; x < w; ++x, target += 3, part += across.span) {
            const float *sum = sums.data() + size_t(across.first[size_t(x)]) * 3;
            float value[3] = {0.5f, 0.5f, 0.5f};
            for (int i = 0; i < across.span; ++i)
              for (int c = 0; c < 3; ++c)
                value[c] += sum[3 * i + c] * part[i];
            for (int c = 0; c < 3; ++c)
              target[c] = quint16(std::min(value[c], 65535.0f));
          }
        }
      }
    });
    auto *raw = vips_image_new_from_memory(pixels.get(), bytes, w, h, 3,
                                           VIPS_FORMAT_USHORT);
    if (!raw)
      throw vips::VError();
    g_object_set_data_full(G_OBJECT(raw), "prism-pixels", pixels.release(),
                           g_free);
    auto result = vips::VImage(raw).copy(vips::VImage::option()->set(
        "interpretation", VIPS_INTERPRETATION_RGB16));
    JpegFile::copyProfile(header, result);
    ++done;
    return result;
  } catch (const std::exception &) {
    vips_error_clear(); // libvips tells what is wrong with the file
    return {};
  }
}
quint64 TiffRows::photos() { return done.load(); }

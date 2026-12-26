#include "jpeg_file.h"
#include "jpeg_pieces.h"
#include "read_ahead.h"
#include "system_memory.h"
#include "together.h"
#include <QFile>
#include <QThread>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
int JpegFile::threads(int most) {
  return std::clamp(QThread::idealThreadCount(), 1, most);
}
QByteArray JpegFile::beginning(const QString &path) {
  QFile file(path);
  return file.open(QIODevice::ReadOnly) ? beginning(file) : QByteArray();
}
QByteArray JpegFile::beginning(QFile &file) {
  auto bytes = file.read(1024 * 1024);
  // Profiles and notes of an editor may take megabytes.
  if (!file.atEnd() &&
      !jpegSegments(reinterpret_cast<const unsigned char *>(bytes.constData()),
                    size_t(bytes.size()),
                    [](int, const unsigned char *, size_t) {}))
    bytes += file.read(31 * 1024 * 1024);
  return bytes;
}
quint64 JpegFile::longest(const vips::VImage &header) {
  return std::min<quint64>(quint64(header.width()) * quint64(header.height()) *
                                   3 +
                               16 * 1024 * 1024,
                           512 * 1024 * 1024);
}
QByteArray JpegFile::read(const QString &path, const Token &token, int readers,
                          quint64 most) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
    throw std::runtime_error("JPEG: cannot open the file");
  const int fd = file.handle();
  struct stat st{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 2 ||
      quint64(st.st_size) > most)
    throw std::runtime_error("JPEG: invalid compressed source size");
  QByteArray encoded(qsizetype(st.st_size), Qt::Uninitialized);
  char *const out = encoded.data();
  const qint64 size = st.st_size, block = 1024 * 1024;
  std::atomic<qint64> next{0};
  // One reader is enough for a small file, except on a network folder.
  ReadAhead ahead;
  const bool alone = size <= 8 * block;
  if (alone)
    ahead.open(fd, size);
  // Blocks are handed out in order, so a slow disk still reads nearly in a row.
  together(alone ? 1 : threads(readers),
           [&](const std::atomic_bool &stop) {
             for (qint64 at; !stop && (at = next.fetch_add(block)) < size;)
               for (const qint64 end = std::min(size, at + block); at < end;) {
                 if (token->load())
                   throw std::runtime_error("Anulowano");
                 if (alone)
                   ahead.soon(at);
                 const auto n = ::pread(fd, out + at, size_t(end - at), off_t(at));
                 if (n < 0 && errno == EINTR)
                   continue;
                 if (n <= 0)
                   throw std::runtime_error("JPEG: incomplete input");
                 at += n;
               }
           });
  return encoded;
}
bool JpegFile::storesRgb(const QByteArray &jpeg) {
  bool jfif = false, named = false;
  int adobe = -1, components = 0;
  const auto see = [&](int marker, const unsigned char *body, size_t length) {
    if (marker == 0xe0 && jpegJfif(body, length))
      jfif = true;
    else if (marker == 0xee && jpegAdobe(body, length))
      adobe = body[11];
    else if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 &&
             marker != 0xc8 && marker != 0xcc && length >= 6) { // a frame
      components = body[5];
      named = components == 3 && length >= 15 && body[6] == 'R' &&
              body[9] == 'G' && body[12] == 'B';
    }
  };
  // Decided where the picture itself begins: all marks are known there.
  return jpegSegments(reinterpret_cast<const unsigned char *>(jpeg.constData()),
                      size_t(jpeg.size()), see) &&
         components == 3 && !jfif && (adobe >= 0 ? adobe == 0 : named);
}
bool JpegFile::fits(const vips::VImage &header) {
  const auto bytes =
      qint64(header.width()) * qint64(header.height()) * 3;
  const auto memory = SystemMemory::now();
  if (memory.availableKiB >= 0)
    return !memory.low() && memory.availableKiB > bytes * 4 / 1024;
  return qint64(sysconf(_SC_PHYS_PAGES)) * sysconf(_SC_PAGESIZE) > bytes * 12;
}
void JpegFile::copyProfile(const vips::VImage &header, vips::VImage &image) {
  if (!header.get_typeof(VIPS_META_ICC_NAME))
    return;
  const void *profile = nullptr;
  size_t n = 0;
  if (vips_image_get_blob(header.get_image(), VIPS_META_ICC_NAME, &profile,
                          &n) ||
      n > 4 * 1024 * 1024)
    throw std::runtime_error("JPEG: invalid ICC metadata");
  vips_image_set_blob_copy(image.get_image(), VIPS_META_ICC_NAME, profile, n);
}
JpegFile::Pixels::Pixels(QSize size)
    : width(size.width()), height(size.height()),
      bytes(size_t(width) * size_t(height) * 3) {
  constexpr size_t huge = 2 * 1024 * 1024;
  void *memory = nullptr;
  if (posix_memalign(&memory, huge, (bytes + huge - 1) / huge * huge))
    throw std::bad_alloc();
  data = static_cast<uchar *>(memory);
#ifdef MADV_HUGEPAGE
  madvise(data, bytes, MADV_HUGEPAGE); // only a hint
#endif
}
JpegFile::Pixels::~Pixels() { std::free(data); }
vips::VImage JpegFile::Pixels::image(const vips::VImage &header) {
  auto *raw = vips_image_new_from_memory(data, bytes, width, height, 3,
                                         VIPS_FORMAT_UCHAR);
  if (!raw)
    throw vips::VError();
  g_object_set_data_full(G_OBJECT(raw), "prism-pixels", data,
                         +[](void *p) { std::free(p); });
  data = nullptr;
  auto result = vips::VImage(raw).copy(vips::VImage::option()->set(
      "interpretation", VIPS_INTERPRETATION_sRGB));
  copyProfile(header, result);
  return result;
}

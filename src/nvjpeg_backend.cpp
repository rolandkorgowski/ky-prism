#include "exif_orientation.h"
#include "nvjpeg_backend.h"
#include "nvjpeg_abi.h"
#include "system_memory.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThreadPool>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
namespace {
std::atomic<quint64> successes{0}, misses{0}, whole{0};
struct Loader {
  std::timed_mutex mutex;
  bool tried = false;
  void *library = nullptr, *context = nullptr;
  const PrismNvjpegApi *api = nullptr;
  QString note = "nvJPEG: not initialized";
  void shutdown() {
    std::lock_guard lock(mutex);
    if (context)
      api->destroy(context);
    context = nullptr;
    if (library)
      dlclose(library);
    library = nullptr;
    api = nullptr;
    tried = true;
    note = "nvJPEG: stopped";
  }
  ~Loader() { shutdown(); }
  bool init() {
    std::lock_guard lock(mutex);
    if (tried)
      return context;
    tried = true;
    const auto dir = QCoreApplication::applicationDirPath();
    for (const auto &name :
         {dir + "/libprism_nvjpeg.so", dir + "/../lib/libprism_nvjpeg.so"}) {
      if (!QFileInfo(name).isFile())
        continue;
      QFile metadata(QFileInfo(name).dir().filePath("nvjpeg-build.json"));
      if (metadata.exists()) {
        if (!metadata.open(QIODevice::ReadOnly) ||
            !QJsonDocument::fromJson(metadata.read(4096))
                 .object()
                 .value("enabled")
                 .toBool()) {
          note = "nvJPEG disabled by build metadata";
          continue;
        }
      }
      library =
          dlopen(QFile::encodeName(name).constData(), RTLD_NOW | RTLD_LOCAL);
      if (library)
        break;
      note = QString::fromLocal8Bit(dlerror());
    }
    if (!library) {
      if (note == "nvJPEG: not initialized")
        note = "nvJPEG module not built";
      return false;
    }
    auto entry =
        reinterpret_cast<PrismNvjpegEntry>(dlsym(library, "prism_nvjpeg_api"));
    if (!entry || !(api = entry()) || api->version != prismNvjpegAbi ||
        !api->create || !api->destroy || !api->decode || !api->photo ||
        !api->trim) {
      note = "nvJPEG module ABI mismatch";
      return false;
    }
    char text[1024]{};
    context = api->create(text, sizeof(text));
    note = QString::fromUtf8(text);
    return context;
  }
  // Without waiting for CUDA to start: that is then done in the background.
  enum class State { Starting, Ready, Missing };
  State state() {
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock())
      return State::Starting;
    if (tried)
      return context ? State::Ready : State::Missing;
    lock.unlock();
    QThreadPool::globalInstance()->start([this] { init(); });
    return State::Starting;
  }
  // While CUDA starts (up to a second) there is nothing to give back yet, and
  // the interface thread may be the one asking.
  quint64 trim() {
    std::unique_lock lock(mutex, std::chrono::milliseconds(20));
    return lock.owns_lock() && context ? api->trim(context) : 0;
  }
  void error(const QString &text) {
    std::lock_guard lock(mutex);
    note = text.left(1024);
  }
};
Loader &loader() {
  static Loader value;
  return value;
}
void checkCancelled(const std::shared_ptr<std::atomic_bool> &token) {
  if (token->load())
    throw std::runtime_error("Anulowano miniaturę");
}
constexpr quint64 mostPixels = 250000000; // what the module accepts
int stop(void *token) {
  return static_cast<std::atomic_bool *>(token)->load() ? 1 : 0;
}
// Whether three components hold RGB itself, by the rule of libjpeg (JFIF, then
// Adobe's marker, then the names of the components). nvJPEG takes them for
// YCbCr, so such a file goes to the processor.
bool storesRgb(const QByteArray &jpeg) {
  const auto d = reinterpret_cast<const uchar *>(jpeg.constData());
  const qsizetype n = jpeg.size();
  bool jfif = false, named = false;
  int adobe = -1, components = 0;
  for (qsizetype at = 2; at + 4 <= n;) {
    if (d[at] != 0xff) {
      ++at; // libjpeg skips garbage between segments too
      continue;
    }
    const int marker = d[at + 1];
    if (marker == 0xff) { // padding
      ++at;
      continue;
    }
    if (marker == 0 || marker == 1 || (marker >= 0xd0 && marker <= 0xd8)) {
      at += 2; // no length follows
      continue;
    }
    const uchar *body = d + at + 4;
    const qsizetype length = (qsizetype(d[at + 2]) << 8 | d[at + 3]) - 2;
    if (length < 0 || at + 4 + length > n)
      return false;
    if (marker == 0xe0 && length >= 14 && !std::memcmp(body, "JFIF", 5))
      jfif = true;
    else if (marker == 0xee && length >= 12 && !std::memcmp(body, "Adobe", 5))
      adobe = body[11];
    else if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 &&
             marker != 0xc8 && marker != 0xcc && length >= 6) { // a frame
      components = body[5];
      named = components == 3 && length >= 15 && body[6] == 'R' &&
              body[9] == 'G' && body[12] == 'B';
    } else if (marker == 0xda) // the picture itself: all marks are known
      return components == 3 && !jfif && (adobe >= 0 ? adobe == 0 : named);
    else if (marker == 0xd9)
      return false;
    at += 4 + length;
  }
  return false;
}
// The file in memory of our own: avoids SIGBUS if an original is truncated
// while the card reads it.
QByteArray readJpeg(const QString &path,
                    const std::shared_ptr<std::atomic_bool> &token) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
    throw std::runtime_error("nvJPEG: cannot open JPEG");
  struct stat st{};
  if (fstat(file.handle(), &st) || !S_ISREG(st.st_mode) || st.st_size < 2 ||
      st.st_size > 512LL * 1024 * 1024)
    throw std::runtime_error("nvJPEG: invalid compressed source size");
  QByteArray encoded(qsizetype(st.st_size), Qt::Uninitialized);
  qint64 offset = 0;
  while (offset < encoded.size()) {
    checkCancelled(token);
    const auto n =
        file.read(encoded.data() + offset,
                  std::min<qint64>(1024 * 1024, encoded.size() - offset));
    if (n <= 0)
      throw std::runtime_error("nvJPEG: incomplete JPEG input");
    offset += n;
  }
  if (storesRgb(encoded))
    throw std::runtime_error("nvJPEG: RGB components use CPU fallback");
  return encoded;
}
void copyProfile(const vips::VImage &header, vips::VImage &image) {
  if (!header.get_typeof(VIPS_META_ICC_NAME))
    return;
  const void *profile = nullptr;
  size_t n = 0;
  if (vips_image_get_blob(header.get_image(), VIPS_META_ICC_NAME, &profile,
                          &n) ||
      n > 4 * 1024 * 1024)
    throw std::runtime_error("nvJPEG: invalid ICC metadata");
  vips_image_set_blob_copy(image.get_image(), VIPS_META_ICC_NAME, profile, n);
}
// Room for a large picture. Huge pages where the system has them: with small
// ones the first write to 300 MB costs more than the copying.
struct Pixels {
  int width, height;
  size_t bytes;
  uchar *data = nullptr;
  explicit Pixels(QSize size)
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
  Pixels(const Pixels &) = delete;
  Pixels &operator=(const Pixels &) = delete;
  ~Pixels() { std::free(data); }
  // Hands the memory over to an image with the colours of `header`.
  vips::VImage image(const vips::VImage &header) {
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
};
// Whether decoding the whole photo on the card is worth it and safe: smaller
// photos are ready as fast without it, and the picture (3 bytes a pixel) must
// be a small part of the free memory.
bool worthwhile(const vips::VImage &header) {
  const auto pixels = quint64(header.width()) * quint64(header.height());
  if (pixels < NvjpegBackend::leastPhoto)
    return false;
  const auto memory = SystemMemory::now();
  return !memory.low() && memory.availableKiB > qint64(pixels * 3 * 4 / 1024);
}
} // namespace
vips::VImage
NvjpegBackend::thumbnail(const QString &path, const vips::VImage &header,
                         int edge,
                         const std::shared_ptr<std::atomic_bool> &token) {
  const auto mode = qEnvironmentVariable("PRISM_JPEG_BACKEND", "auto");
  if (mode == "cpu")
    return {};
  if (mode != "auto" && mode != "nvjpeg")
    throw std::runtime_error("PRISM_JPEG_BACKEND: auto, cpu lub nvjpeg");
  try {
    checkCancelled(token);
    auto &module = loader();
    if (!module.init())
      throw std::runtime_error(diagnostic().toStdString());
    const int w = header.width(), h = header.height();
    if (header.bands() == 1 && header.get_typeof(VIPS_META_ICC_NAME))
      throw std::runtime_error(
          "nvJPEG: grayscale ICC uses color-managed CPU fallback");
    if (w < 1 || h < 1 || w > 65535 || h > 65535 ||
        quint64(w) * h > mostPixels ||
        (header.bands() != 1 && header.bands() != 3))
      throw std::runtime_error(
          "nvJPEG: unsupported dimensions/components; CPU fallback");
    const auto longest = std::max(w, h);
    const int ow =
        longest > edge ? std::max(1, qRound(double(w) * edge / longest)) : w;
    const int oh =
        longest > edge ? std::max(1, qRound(double(h) * edge / longest)) : h;
    const auto encoded = readJpeg(path, token);
    QByteArray rgb(ow * oh * 3, Qt::Uninitialized);
    char error[1024]{};
    int status = 0;
    do {
      status = module.api->decode(
          module.context,
          reinterpret_cast<const unsigned char *>(encoded.constData()),
          size_t(encoded.size()), w, h,
          reinterpret_cast<unsigned char *>(rgb.data()), ow, oh, stop,
          token.get(), error, sizeof(error));
      checkCancelled(token);
    } while (status == 5 && mode == "nvjpeg"); // asked for the card only
    if (status == 5) { // the card has its hands full: no error
      ++misses;
      return {};
    }
    if (status)
      throw std::runtime_error(error);
    auto pixels = vips_image_new_from_memory_copy(
        rgb.constData(), size_t(rgb.size()), ow, oh, 3, VIPS_FORMAT_UCHAR);
    if (!pixels)
      throw vips::VError();
    auto image = vips::VImage(pixels).copy(vips::VImage::option()->set(
        "interpretation", VIPS_INTERPRETATION_sRGB));
    if (header.get_typeof(VIPS_META_ICC_NAME)) {
      copyProfile(header, image);
      // libvips without lcms2 (OpenBSD package): no ICC, the pixels stay sRGB.
      if (vips_icc_present())
        image = image.icc_transform(
            "srgb",
            vips::VImage::option()->set("embedded", true)->set("depth", 8));
    }
    if (header.get_typeof(VIPS_META_ORIENTATION) ||
        header.get_typeof(VIPS_META_EXIF_NAME)) {
      const int orientation = exifOrientation(header);
      if (orientation < 1 || orientation > 8)
        throw std::runtime_error("nvJPEG: invalid EXIF orientation");
      image = image.copy();
      image.set(VIPS_META_ORIENTATION, orientation);
      image = image.autorot();
    }
    if (image.bands() != 3 || image.width() > 512 || image.height() > 512)
      throw std::runtime_error("nvJPEG: invalid color-managed output");
    ++successes;
    return image;
  } catch (const std::exception &e) {
    loader().error(QString::fromUtf8(e.what()));
    checkCancelled(token);
    if (mode == "nvjpeg")
      throw;
    ++misses;
    vips_error_clear();
    return {};
  }
}
NvjpegBackend::Photo
NvjpegBackend::photo(const QString &path, const vips::VImage &header,
                     QSize reduced,
                     const std::shared_ptr<std::atomic_bool> &token) {
  const auto mode = qEnvironmentVariable("PRISM_JPEG_BACKEND", "auto");
  const bool always = mode == "nvjpeg"; // asked for the card only
  if ((mode != "auto" && !always) || header.bands() != 3 ||
      header.format() != VIPS_FORMAT_UCHAR ||
      header.interpretation() != VIPS_INTERPRETATION_sRGB ||
      header.width() > 65535 || header.height() > 65535 ||
      quint64(header.width()) * quint64(header.height()) > mostPixels ||
      (!always && !worthwhile(header)))
    return {};
  auto &module = loader();
  if (always)
    module.init(); // waits
  if (const auto state = module.state(); state != Loader::State::Ready)
    return {{}, {}, state == Loader::State::Starting};
  try {
    const auto encoded = readJpeg(path, token);
    Pixels full({header.width(), header.height()});
    std::optional<Pixels> less;
    if (!reduced.isEmpty())
      less.emplace(reduced);
    char error[1024]{};
    if (module.api->photo(
            module.context,
            reinterpret_cast<const unsigned char *>(encoded.constData()),
            size_t(encoded.size()), full.width, full.height, full.data,
            less ? less->data : nullptr, less ? less->width : 0,
            less ? less->height : 0, stop, token.get(), error, sizeof(error)))
      throw std::runtime_error(error);
    Photo result{full.image(header), {}, false};
    if (less)
      result.reduced = less->image(header);
    ++whole;
    return result;
  } catch (const std::exception &e) {
    if (!token->load())
      module.error(QString::fromUtf8(e.what()));
    vips_error_clear();
    return {};
  }
}
QString NvjpegBackend::diagnostic() {
  auto &m = loader();
  std::unique_lock lock(m.mutex, std::try_to_lock);
  if (!lock.owns_lock())
    return "nvJPEG: initialization in background";
  return m.note;
}
quint64 NvjpegBackend::decoded() { return successes.load(); }
quint64 NvjpegBackend::fallbacks() { return misses.load(); }
quint64 NvjpegBackend::photos() { return whole.load(); }
bool NvjpegBackend::available() { return loader().init(); }
quint64 NvjpegBackend::trim() { return loader().trim(); }
void NvjpegBackend::shutdown() { loader().shutdown(); }

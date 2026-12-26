#include "exif_orientation.h"
#include "jpeg_file.h"
#include "nvjpeg_backend.h"
#include "nvjpeg_abi.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThreadPool>
#include <chrono>
#include <dlfcn.h>
#include <mutex>
#include <optional>
#include <stdexcept>
namespace {
std::atomic<quint64> successes{0}, misses{0}, whole{0};
struct Loader {
  // Unknown: nobody asked for the card yet.
  enum class State { Unknown, Starting, Ready, Missing };
  std::timed_mutex mutex;
  bool tried = false;
  void *library = nullptr, *context = nullptr;
  const PrismNvjpegApi *api = nullptr;
  // Read without `mutex`, which is held while CUDA starts and while memory is
  // given back: neither says that a card which was ready is not.
  std::atomic<State> known{State::Unknown};
  void shutdown() {
    std::lock_guard lock(mutex);
    known = State::Missing;
    if (context)
      api->destroy(context);
    context = nullptr;
    if (library)
      dlclose(library);
    library = nullptr;
    api = nullptr;
    tried = true;
    say("nvJPEG: stopped");
  }
  ~Loader() { shutdown(); }
  bool init() {
    std::lock_guard lock(mutex);
    if (tried)
      return context;
    tried = true;
    known = State::Starting;
    try {
      load();
    } catch (const std::exception &e) {
      say(QString::fromUtf8(e.what()));
    }
    // Last: whoever reads "ready" may use the context.
    known = context ? State::Ready : State::Missing;
    return context;
  }
  // The text of the diagnostics has a lock of its own, never held for long.
  void say(const QString &text) {
    std::lock_guard lock(noteMutex);
    note = text.left(1024);
  }
  QString said() {
    std::lock_guard lock(noteMutex);
    return note;
  }

private:
  std::mutex noteMutex;
  QString note = "nvJPEG: not initialized";
  void load() {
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
          say("nvJPEG disabled by build metadata");
          continue;
        }
      }
      library =
          dlopen(QFile::encodeName(name).constData(), RTLD_NOW | RTLD_LOCAL);
      if (library)
        break;
      say(QString::fromLocal8Bit(dlerror()));
    }
    if (!library) {
      if (said() == "nvJPEG: not initialized")
        say("nvJPEG module not built");
      return;
    }
    auto entry =
        reinterpret_cast<PrismNvjpegEntry>(dlsym(library, "prism_nvjpeg_api"));
    if (!entry || !(api = entry()) || api->version != prismNvjpegAbi ||
        !api->create || !api->destroy || !api->decode || !api->photo ||
        !api->trim) {
      say("nvJPEG module ABI mismatch");
      return;
    }
    char text[1024]{};
    context = api->create(text, sizeof(text));
    say(QString::fromUtf8(text));
  }

public:
  // Without waiting for CUDA to start: that is then done in the background.
  State state() {
    auto now = State::Unknown;
    if (known.compare_exchange_strong(now, State::Starting)) {
      QThreadPool::globalInstance()->start([this] { init(); });
      return State::Starting;
    }
    return now;
  }
  // While CUDA starts (up to a second) there is nothing to give back yet, and
  // the interface thread may be the one asking.
  quint64 trim() {
    std::unique_lock lock(mutex, std::chrono::milliseconds(20));
    return lock.owns_lock() && context ? api->trim(context) : 0;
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
int stop(void *token) {
  return static_cast<std::atomic_bool *>(token)->load() ? 1 : 0;
}
// The file for the card. nvJPEG takes RGB components for YCbCr, so such a file
// goes to the processor.
QByteArray readJpeg(const QString &path,
                    const std::shared_ptr<std::atomic_bool> &token,
                    int readers = 1, quint64 most = 512 * 1024 * 1024) {
  auto encoded = JpegFile::read(path, token, readers, most);
  if (JpegFile::storesRgb(encoded))
    throw std::runtime_error("nvJPEG: RGB components use CPU fallback");
  return encoded;
}
// Whether decoding the whole photo on the card is worth it and safe: smaller
// photos are ready as fast without it.
bool worthwhile(const vips::VImage &header) {
  return quint64(header.width()) * quint64(header.height()) >=
             NvjpegBackend::leastPhoto &&
         JpegFile::fits(header);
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
        quint64(w) * h > JpegFile::mostPixels ||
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
      JpegFile::copyProfile(header, image);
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
    loader().say(QString::fromUtf8(e.what()));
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
      quint64(header.width()) * quint64(header.height()) > JpegFile::mostPixels ||
      (!always && !worthwhile(header)))
    return {};
  auto &module = loader();
  if (always)
    module.init(); // waits
  if (const auto state = module.state(); state != Loader::State::Ready)
    return {{}, {}, state == Loader::State::Starting};
  try {
    const auto encoded = readJpeg(path, token, 4, JpegFile::longest(header));
    JpegFile::Pixels full({header.width(), header.height()});
    std::optional<JpegFile::Pixels> less;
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
      module.say(QString::fromUtf8(e.what()));
    vips_error_clear();
    return {};
  }
}
QString NvjpegBackend::diagnostic() {
  auto &m = loader();
  return m.known == Loader::State::Starting
             ? QString("nvJPEG: initialization in background")
             : m.said();
}
quint64 NvjpegBackend::decoded() { return successes.load(); }
quint64 NvjpegBackend::fallbacks() { return misses.load(); }
quint64 NvjpegBackend::photos() { return whole.load(); }
bool NvjpegBackend::available() { return loader().init(); }
quint64 NvjpegBackend::trim() { return loader().trim(); }
void NvjpegBackend::shutdown() { loader().shutdown(); }

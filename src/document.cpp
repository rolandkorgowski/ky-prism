#include "document.h"
#include "exif_orientation.h"
#include "jpeg_parallel.h"
#include "nvjpeg_backend.h"
#include "photo_turn.h"
#include "raster_source.h"
#include "tiff_rows.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>
#include <QStorageInfo>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <libraw/libraw.h>
#include <optional>
#include <stdexcept>
#include <unistd.h>
using vips::VImage;
namespace {
struct SharedPreviews {
  QMutex mutex;
  QCache<QString, PreviewCache> cache;
  SharedPreviews() {
    auto pages = sysconf(_SC_PHYS_PAGES), pageSize = sysconf(_SC_PAGESIZE);
    quint64 memory = pages > 0 && pageSize > 0
                         ? quint64(pages) * quint64(pageSize)
                         : 8ULL * 1024 * 1024 * 1024;
    auto budget =
        int(std::clamp<quint64>(memory / 32 / 1024, 128 * 1024, 1024 * 1024));
    bool ok = false;
    int requested =
        qEnvironmentVariableIntValue("PRISM_PREVIEW_CACHE_MIB", &ok);
    if (ok && requested >= 64 && requested <= 1024)
      budget = std::min(budget, requested * 1024);
    cache.setMaxCost(budget);
  }
};
SharedPreviews &shared() {
  static SharedPreviews value;
  return value;
}
std::optional<PreviewCache> cachedPreview(const QString &key) {
  auto &s = shared();
  QMutexLocker guard(&s.mutex);
  if (auto entry = s.cache.object(key))
    return *entry;
  return {};
}
void putPreview(const QString &key, PreviewCache value, int cost) {
  auto &s = shared();
  QMutexLocker guard(&s.mutex);
  s.cache.insert(key, new PreviewCache(std::move(value)), cost);
}
} // namespace
int Document::previewBucket(int edge) {
  return edge <= 1024 ? 1024 : edge <= 2048 ? 2048 : 4096;
}
int Document::sharedPreviewKiB() {
  auto &s = shared();
  QMutexLocker guard(&s.mutex);
  return s.cache.totalCost();
}
void Document::clearSharedPreviews() {
  auto &s = shared();
  QMutexLocker guard(&s.mutex);
  s.cache.clear();
}
static void fail(const QString &s) {
  throw std::runtime_error(s.toStdString());
}
// Turning a photo upright (EXIF orientation 2–8) reads its rows out of order,
// which a sequential JPEG load refuses ("out of order read"). Such a preview
// is decoded into memory first; an upright photo keeps streaming.
static VImage uprightFromSequential(VImage image) {
  image = withExifOrientation(image);
  if (exifOrientation(image) > 1)
    image = image.copy_memory();
  return image.autorot();
}
static VImage displayImage(VImage source, const QString &profile,
                           QString &note) {
  if (source.format() == VIPS_FORMAT_FLOAT ||
      source.format() == VIPS_FORMAT_DOUBLE ||
      source.interpretation() == VIPS_INTERPRETATION_scRGB)
    fail("Obrazy HDR/zmiennoprzecinkowe wymagają osobnego toru HDR; nie są "
         "konwertowane po cichu.");
  const bool embedded = source.get_typeof(VIPS_META_ICC_NAME) != 0;
  // libvips without lcms2 (e.g. the OpenBSD package) has no icc_transform:
  // photos are then shown as sRGB and the panel says so.
  const bool icc = vips_icc_present();
  QString target = profile.isEmpty() ? "srgb" : profile;
  if (embedded && icc) {
    source = source.icc_transform(target.toUtf8().constData(),
                                  VImage::option()
                                      ->set("embedded", true)
                                      ->set("depth", 16)
                                      ->set("intent", VIPS_INTENT_RELATIVE));
    note.prepend("ICC: profil osadzony → " + target +
                 " (relative colorimetric, 16 bit).\n");
  } else {
    if (source.interpretation() == VIPS_INTERPRETATION_CMYK)
      fail(icc ? "CMYK bez profilu ICC: nie można zagwarantować poprawnych kolorów."
               : "CMYK wymaga zarządzania kolorem ICC, którego libvips na tym "
                 "systemie nie ma (bez lcms2).");
    if (source.format() == VIPS_FORMAT_UCHAR) {
      source = (source.colourspace(VIPS_INTERPRETATION_sRGB)
                    .cast(VIPS_FORMAT_USHORT) *
                257.0)
                   .cast(VIPS_FORMAT_USHORT)
                   .copy(VImage::option()->set("interpretation",
                                               VIPS_INTERPRETATION_RGB16));
    } else
      source = source.colourspace(VIPS_INTERPRETATION_RGB16);
    if (!profile.isEmpty() && icc)
      source = source.icc_transform(profile.toUtf8().constData(),
                                    VImage::option()
                                        ->set("input_profile", "srgb")
                                        ->set("depth", 16)
                                        ->set("intent", VIPS_INTENT_RELATIVE));
    note.prepend(embedded ? QString("ICC: libvips na tym systemie nie obsługuje "
                                    "profili (bez lcms2) — profil osadzony "
                                    "pominięto, przyjęto sRGB.\n")
                          : QString("Brak osadzonego ICC: przyjęto sRGB.\n"));
  }
  source = source.cast(VIPS_FORMAT_USHORT);
  if (source.bands() == 3)
    source = source.bandjoin(65535.0);
  if (source.bands() != 4)
    fail("Nieobsługiwana liczba kanałów po konwersji ICC.");
  return source;
}
// Stop a libvips evaluation of `image` as soon as `token` is set.
static void killOnCancel(VImage &image,
                         const std::shared_ptr<std::atomic_bool> &token) {
  if (token) {
    vips_image_set_progress(image.get_image(), true);
    auto owner = new std::shared_ptr<std::atomic_bool>(token);
    g_signal_connect_data(
        image.get_image(), "eval",
        G_CALLBACK(+[](VipsImage *im, VipsProgress *, void *p) {
          if ((*static_cast<std::shared_ptr<std::atomic_bool> *>(p))->load())
            vips_image_set_kill(im, true);
        }),
        owner,
        +[](void *p, GClosure *) {
          delete static_cast<std::shared_ptr<std::atomic_bool> *>(p);
        },
        GConnectFlags(0));
  }
}
// threads: 0 for libvips' own number (main() sets 4).
static QImage pixels(VImage image,
                     const std::shared_ptr<std::atomic_bool> &token = {},
                     int threads = 0) {
#ifdef VIPS_META_CONCURRENCY
  if (threads > 0) {
    image = image.copy(); // the setting belongs to this evaluation only
    vips_image_set_int(image.get_image(), VIPS_META_CONCURRENCY, threads);
  }
#endif
  killOnCancel(image, token);
  size_t bytes = 0;
  void *data = image.write_to_memory(&bytes);
  // Transfer the allocation to Qt instead of copying every decoded image again.
  return QImage(
      static_cast<uchar *>(data), image.width(), image.height(),
      image.width() * 8, QImage::Format_RGBA64,
      [](void *buffer) { g_free(buffer); }, data);
}
static VImage imageFromPixels(const QImage &pixels);
// RGB and grey pixels in 16 bit, the embedded profile kept; other pictures
// (CMYK, Lab) as they are. Reducing them first and converting the colours of
// the small result afterwards does not lose precision then.
static VImage deepened(const VImage &source) {
  if (source.format() != VIPS_FORMAT_UCHAR)
    return source;
  const bool grey = source.interpretation() == VIPS_INTERPRETATION_B_W;
  if (!grey && source.interpretation() != VIPS_INTERPRETATION_sRGB)
    return source;
  return (source.cast(VIPS_FORMAT_USHORT) * 257.0)
      .cast(VIPS_FORMAT_USHORT)
      .copy(VImage::option()->set("interpretation",
                                  grey ? VIPS_INTERPRETATION_GREY16
                                       : VIPS_INTERPRETATION_RGB16));
}
// Turns a finished preview upright (EXIF orientation 2–8). The JPEG preview is
// read sequentially, and turning it earlier would read rows out of order,
// which libvips refuses ("out of order read"). Turning the reduced result in
// memory also keeps the decode streaming into the colour transform.
static QImage turnedPixels(const QImage &image, int orientation,
                           const std::shared_ptr<std::atomic_bool> &token) {
  if (orientation <= 1 || image.isNull())
    return image;
  auto source = imageFromPixels(image).copy();
  source.set(VIPS_META_ORIENTATION, orientation);
  return pixels(source.autorot(), token);
}
static VImage imageFromPixels(const QImage &pixels) {
  auto owner = std::make_unique<QImage>(pixels);
  auto image = vips_image_new_from_memory(
      owner->constBits(), size_t(owner->sizeInBytes()), owner->width(),
      owner->height(), 4, VIPS_FORMAT_USHORT);
  if (!image)
    throw vips::VError();
  g_object_set_data_full(
      G_OBJECT(image), "prism-pixel-owner", owner.release(),
      +[](void *p) { delete static_cast<QImage *>(p); });
  return VImage(image).copy(
      VImage::option()->set("interpretation", VIPS_INTERPRETATION_RGB16));
}
QSize Document::size() const {
  return original.get_image() ? QSize(original.width(), original.height())
                              : QSize();
}
VImage Document::photograph() const {
  if (!original.get_image())
    fail("Brak otwartego zdjęcia.");
  return alpha ? original
               : original.extract_band(0, VImage::option()->set("n", 3));
}
QImage Document::renderForPrint(QSize pixels, bool grayscale) {
  if (!original.get_image())
    fail("Brak otwartego zdjęcia.");
  VImage image = original;
  if (!pixels.isEmpty() &&
      (pixels.width() < image.width() || pixels.height() < image.height())) {
    const double scale = std::min(double(pixels.width()) / image.width(),
                                  double(pixels.height()) / image.height());
    image = image.resize(scale,
                         VImage::option()->set("kernel", VIPS_KERNEL_LANCZOS3));
  }
  image = (image / 257.0).rint().cast(VIPS_FORMAT_UCHAR);
  image = image.copy(
      VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
  // Paper is white: transparent areas print as paper.
  image = alpha ? image.flatten(VImage::option()->set(
                      "background", std::vector<double>{255, 255, 255}))
                : image.extract_band(0, VImage::option()->set("n", 3));
  if (grayscale)
    image = image.colourspace(VIPS_INTERPRETATION_B_W);
  image = image.cast(VIPS_FORMAT_UCHAR);
  killOnCancel(image, cancellation);
  size_t bytes = 0;
  void *data = image.write_to_memory(&bytes);
  if (cancellation && cancellation->load()) {
    g_free(data);
    fail("Anulowano");
  }
  const bool grey = image.bands() == 1;
  QImage result(static_cast<const uchar *>(data), image.width(), image.height(),
                image.width() * image.bands(),
                grey ? QImage::Format_Grayscale8 : QImage::Format_RGB888);
  QImage owned = result.convertToFormat(QImage::Format_RGB32);
  g_free(data);
  return owned;
}
QByteArray Document::encodePng(qint64 maxPixels, QSize *encoded) {
  if (!original.get_image())
    fail("Brak otwartego zdjęcia.");
  VImage image = original;
  const double count = double(image.width()) * double(image.height());
  if (maxPixels > 0 && count > double(maxPixels))
    image = image.resize(std::sqrt(double(maxPixels) / count),
                         VImage::option()->set("kernel", VIPS_KERNEL_LANCZOS3));
  // The canvas works in 16 bit; the clipboard's PNG is the common 8-bit sRGB.
  image = (image / 257.0).rint().cast(VIPS_FORMAT_UCHAR);
  if (!alpha)
    image = image.extract_band(0, VImage::option()->set("n", 3));
  image = image.copy(
      VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
  killOnCancel(image, cancellation);
  void *data = nullptr;
  size_t length = 0;
  image.write_to_buffer(".png", &data, &length,
                        VImage::option()
                            ->set("compression", 1)
                            ->set("keep", VIPS_FOREIGN_KEEP_NONE));
  if (cancellation && cancellation->load()) {
    g_free(data);
    fail("Anulowano");
  }
  QByteArray result(static_cast<const char *>(data), qsizetype(length));
  g_free(data);
  if (encoded)
    *encoded = {image.width(), image.height()};
  return result;
}
void Document::clear() {

  cache.clear();
  levels.clear();
  unread.reset();
  materializedBytes = 0;
  original = VImage();
}
void Document::turn(int quarters) {
  static constexpr VipsAngle angles[] = {VIPS_ANGLE_D0, VIPS_ANGLE_D90,
                                         VIPS_ANGLE_D180, VIPS_ANGLE_D270};
  quarters = PhotoTurn::normal(quarters);
  if (!quarters)
    return;
  if (!original.get_image())
    fail("Brak otwartego zdjęcia.");
  const VImage turned = original.rot(angles[quarters]);
  // Whatever was prepared shows the photo as it was read.
  clear();
  identity += "/" + QString::number(quarters);
  original = turned;
  levels.emplace(0, original);
}
// The whole photograph is in memory, as the file stores it: parts of it are
// turned upright and converted when they are needed.
void Document::replaceOriginal(VImage pixels, int orientation,
                               const QString &profile) {
  pixels = pixels.copy(); // the caller may use them for the preview as well
  pixels.set(VIPS_META_ORIENTATION, orientation);
  QString ignored;
  original = displayImage(pixels.autorot(), profile, ignored);
  levels[0] = original;
}
Info Document::open(const QString &path, const QString &profile,
                    const std::shared_ptr<std::atomic_bool> &cancel,
                    const std::function<void(const Info &)> &earlyPreview,
                    int previewEdge, QSize viewportPixels) {
  previewEdge = previewBucket(previewEdge);
  if (path.isEmpty() || path.size() > 8192 || path.contains(QChar::Null) ||
      QFile::decodeName(QFile::encodeName(path)) != path)
    fail("Nieprawidłowa ścieżka pliku.");
  if (!cancel || cancel->load())
    fail("Anulowano");
  if (profile.size() > 8192 || profile.contains(QChar::Null))
    fail("Nieprawidłowa ścieżka profilu ICC.");
  QFileInfo fi(path);
  const auto opening = QString::fromLatin1(
      QCryptographicHash::hash(
          (path + QString::number(fi.size()) +
           QString::number(fi.lastModified().toMSecsSinceEpoch()) + profile)
              .toUtf8(),
          QCryptographicHash::Sha256)
          .toHex());
  if (!fi.isFile() || !fi.isReadable()) {
    clear(); // as after every other failure: no photo is open
    fail("Nie można odczytać pliku.");
  }
  const auto previewKey = opening + "/" + QString::number(previewEdge);
  auto neededEdge = [&](QSize source) {
    if (viewportPixels.isEmpty() || source.isEmpty())
      return previewEdge;
    double scale =
        std::min({1.0, double(viewportPixels.width()) / source.width(),
                  double(viewportPixels.height()) / source.height()});
    return std::max(
        1, std::min(previewEdge,
                    int(std::ceil(std::max(source.width(), source.height()) *
                                  scale))));
  };
  auto sufficient = [&](const PreviewCache &hit) {
    return std::max(hit.display.width(), hit.display.height()) >=
           std::min(neededEdge(hit.info.size),
                    std::max(hit.info.size.width(), hit.info.size.height()));
  };
  if (earlyPreview)
    if (auto hit = cachedPreview(previewKey);
        hit && !hit->info.size.isEmpty() && sufficient(*hit) &&
        !cancel->load()) {
      auto info = hit->info;
      info.text = "Podgląd z RAM • trwa przygotowanie pełnej rozdzielczości";
      earlyPreview(info);
    }
  // Deliver the sharp cached image before releasing a large previous TIFF/RAW.
  levels.clear();
  unread.reset();
  materializedBytes = 0;
  original = VImage();
  // Only now, with nothing left of the photo before, the new one's name.
  identity = opening;
  cancellation = cancel;
  jpeg = fi.suffix().compare("jpg", Qt::CaseInsensitive) == 0 ||
         fi.suffix().compare("jpeg", Qt::CaseInsensitive) == 0;
  const QSet<QString> rawExt = {"raw", "cr2", "cr3", "nef", "nrw", "arw",
                                "dng", "raf", "rw2", "orf", "pef", "srw",
                                "3fr", "fff", "iiq", "kdc", "mos"};
  bool raw = rawExt.contains(fi.suffix().toLower());
  std::unique_ptr<LibRaw> rawDecoder;
  std::unique_ptr<RasterSource> raster;
  if (raw) {
    rawDecoder = std::make_unique<LibRaw>();
    []<typename D>(D &d) {
      if constexpr (requires { d.imgdata.rawparams.max_raw_memory_mb; })
        d.imgdata.rawparams.max_raw_memory_mb = 2048;
    }(*rawDecoder);
    rawDecoder->set_progress_handler(
        [](void *p, enum LibRaw_progress, int, int) {
          return static_cast<std::atomic_bool *>(p)->load() ? 1 : 0;
        },
        cancel.get());
    auto rc = rawDecoder->open_file(QFile::encodeName(path).constData());
    if (rc == LIBRAW_FILE_UNSUPPORTED) {
      raster = std::make_unique<RasterSource>(path, cancel);
      if (raster->renderedTiff) {
        raw = false;
        rawDecoder.reset();
      } else if (raster->rgbPreview)
        fail("LibRaw nie obsługuje tego wariantu RAW. Plik zawiera "
             "pomniejszony podgląd, który nie jest oryginałem. Wyeksportuj "
             "pełne zdjęcie do TIFF, np. w Hasselblad Phocus.");
      else
        fail(QString::fromUtf8(libraw_strerror(rc)));
    } else if (rc != LIBRAW_SUCCESS)
      fail(QString::fromUtf8(libraw_strerror(rc)));
  }
  VImage source, header;
  QString note;
  int orientation = 1;
  if (raw) {
    auto &decoder = *rawDecoder;
    []<typename Decoder>(Decoder &d) {
      if constexpr (requires { d.imgdata.rawparams.max_raw_memory_mb; })
        d.imgdata.rawparams.max_raw_memory_mb = 2048;
    }(decoder);
    decoder.set_progress_handler(
        [](void *p, enum LibRaw_progress, int, int) {
          return static_cast<std::atomic_bool *>(p)->load() ? 1 : 0;
        },
        cancel.get());
    auto check = [](int rc) {
      if (rc != LIBRAW_SUCCESS)
        fail(QString::fromUtf8(libraw_strerror(rc)));
    };

    if (quint64(decoder.imgdata.sizes.raw_width) *
            decoder.imgdata.sizes.raw_height >
        160000000ULL)
      fail("RAW przekracza limit 160 megapikseli.");
    decoder.imgdata.params.output_bps = 16;
    decoder.imgdata.params.output_color = 1; // sRGB primaries
    decoder.imgdata.params.gamm[0] = 1.0 / 2.4;
    decoder.imgdata.params.gamm[1] = 12.92;
    decoder.imgdata.params.use_camera_wb = 1;
    decoder.imgdata.params.no_auto_bright = 1;
    decoder.imgdata.params.user_qual = 3;
    check(decoder.unpack());
    check(decoder.dcraw_process());
    int rc = 0;
    std::unique_ptr<libraw_processed_image_t,
                    decltype(&LibRaw::dcraw_clear_mem)>
        mem(decoder.dcraw_make_mem_image(&rc), &LibRaw::dcraw_clear_mem);
    check(rc);
    if (!mem || mem->type != LIBRAW_IMAGE_BITMAP || mem->bits != 16 ||
        mem->colors != 3)
      fail("Nieobsługiwany wynik dekodera RAW.");
    VipsImage *image =
        vips_image_new_from_memory_copy(mem->data, mem->data_size, mem->width,
                                        mem->height, 3, VIPS_FORMAT_USHORT);
    if (!image)
      throw vips::VError();
    source = VImage(image).copy(
        VImage::option()->set("interpretation", VIPS_INTERPRETATION_RGB16));
    note = "RAW: wywołanie 16-bit sRGB, balans aparatu, AHD; bez "
           "automatycznego rozjaśniania.\n";
    note += QString("Aparat: %1 %2\nISO: %3  Czas: %4 s  f/%5  %6 mm\n")
                .arg(decoder.imgdata.idata.make, decoder.imgdata.idata.model)
                .arg(decoder.imgdata.other.iso_speed)
                .arg(decoder.imgdata.other.shutter)
                .arg(decoder.imgdata.other.aperture)
                .arg(decoder.imgdata.other.focal_len);
    // The pixels were copied: up to 2 GiB of the decoder's own buffers must
    // not stay through the preview and tile passes below.
    mem.reset();
    rawDecoder.reset();
  } else {
    if (!raster)
      raster = std::make_unique<RasterSource>(path, cancel);
    const char *loader = vips_foreign_find_load_source(raster->get());
    if (!supportedLoader(loader))
      fail(unsupportedFormat(fi.suffix(), loader));
    jpeg = strstr(loader, "LoadJpeg") != nullptr;
    const bool heif = heifLoader(loader);
    VipsImage *p = nullptr;
    // Calling loader directly avoids interpreting square brackets in filenames
    // as options.
    if (vips_call(loader, raster->get(), &p, "access", VIPS_ACCESS_RANDOM,
                  "fail_on", VIPS_FAIL_ON_ERROR, nullptr))
      throw vips::VError();
    source = VImage(p);
    if (raster->skippedLayers)
      note += "TIFF: pominięto prywatne dane warstw Photoshop; obraz złożony i "
              "profil ICC zachowane.\n";
    const quint64 pixels = quint64(source.width()) * source.height();
    if (pixels > 2500000000ULL || source.width() > 1000000 ||
        source.height() > 1000000 || source.bands() > 5)
      fail("Obraz przekracza limit geometrii (2,5 Gpx / 5 kanałów).");
    QStorageInfo storage(QDir::tempPath());
    quint64 scratch =
        pixels * quint64(source.bands()) * vips_format_sizeof(source.format());
    if (storage.isValid() &&
        quint64(storage.bytesAvailable()) < scratch + 512ULL * 1024 * 1024)
      fail("Za mało miejsca na dysku tymczasowym do bezpiecznego dekodowania.");
    if (heif) {
      // libheif decodes the whole picture on the first pixel read; doing it
      // here turns a missing codec plugin into a message instead of failed
      // tiles. The decoded picture stays with the loader for later reads.
      if (cancel->load())
        fail("Anulowano");
      try {
        (void)source.extract_area(0, 0, 1, 1).avg();
      } catch (const vips::VError &e) {
        if (heifDecoderMissing(e.what())) {
          vips_error_clear();
          fail(heifDecoderMissingText());
        }
        throw;
      }
    }
    char **fields = vips_image_get_fields(source.get_image());
    for (char **f = fields; f && *f; ++f) {
      if (note.size() > 24000)
        break;
      if (!strncmp(*f, "exif-", 5) || !strcmp(*f, "n-pages")) {
        char *value = nullptr;
        if (!vips_image_get_as_string(source.get_image(), *f, &value)) {
          note += QString::fromUtf8(*f) + ": " +
                  QString::fromUtf8(value).left(512) + "\n";
          g_free(value);
        }
      }
    }
    g_strfreev(fields);
    // HEIC/AVIF arrive upright; their EXIF block still names the camera's
    // orientation, which would turn the photo a second time.
    if (!heif)
      source = withExifOrientation(source);
    if (source.get_typeof(VIPS_META_ORIENTATION))
      orientation = source.get_int(VIPS_META_ORIENTATION);
    header = source;
    source = source.autorot();
  }
  if (cancel->load())
    fail("Anulowano");
  alpha = source.has_alpha();
  // libvips stores resolution in pixels per millimetre.
  dpi = source.xres() > 0 ? source.xres() * 25.4 : 0;
  const VImage stored = source;
  source = displayImage(source, profile, note);
  original = source;
  // The photo someone waits for gets every core; a neighbour prepared in the
  // background (no early preview) does not.
  const int threads = earlyPreview ? QThread::idealThreadCount() : 0;
  levels.emplace(0, original);
  note.prepend(QString("%1\n%2 × %3 px • %4 MiB\n")
                   .arg(fi.fileName())
                   .arg(original.width())
                   .arg(original.height())
                   .arg(fi.size() / 1048576.0, 0, 'f', 1));
  note +=
      "\nTIFF wielostronicowy: wyświetlana jest pierwsza strona.\nWyjście SDR; "
      "bez kalibracji monitora nie gwarantuje zgodności fizycznych barw.\n";
  if (auto cached = cachedPreview(previewKey); cached && sufficient(*cached)) {
    if (cached->level >= 0) {
      levels[cached->level] = imageFromPixels(cached->levelImage);
      materializedBytes = quint64(cached->levelImage.sizeInBytes());
    }
    if (jpeg && !raw && earlyPreview && cached->level != 0)
      unread = {path, profile, header, orientation};
    return {{original.width(), original.height()}, note, cached->display};
  }
  previewEdge = neededEdge({original.width(), original.height()});
  // Embedded EXIF preview is explicitly provisional. No native GTK/Glycin path.
  // Decode only a bounded JPEG blob; malformed thumbnails fall back to the
  // source.
  if (jpeg && earlyPreview && original.get_typeof("jpeg-thumbnail-data") &&
      !cancel->load()) {
    try {
      const void *data = nullptr;
      size_t length = 0;
      if (!vips_image_get_blob(original.get_image(), "jpeg-thumbnail-data",
                               &data, &length) &&
          length > 0 && length <= 2 * 1024 * 1024) {
        VipsImage *image = nullptr;
        if (vips_jpegload_buffer(const_cast<void *>(data), length, &image,
                                 "access", VIPS_ACCESS_SEQUENTIAL, "fail_on",
                                 VIPS_FAIL_ON_ERROR, nullptr))
          throw vips::VError();
        VImage thumb(image);
        if (thumb.width() <= 4096 && thumb.height() <= 4096 &&
            std::max(thumb.width(), thumb.height()) >=
                std::min(previewEdge,
                         std::max(original.width(), original.height()))) {
          thumb = thumb.copy();
          thumb.set(VIPS_META_ORIENTATION, orientation);
          thumb = uprightFromSequential(thumb);
          QString ignored;
          thumb = displayImage(thumb, profile, ignored);
          auto preview = pixels(thumb, cancel);
          if (!cancel->load())
            earlyPreview({{original.width(), original.height()},
                          "Podgląd EXIF • trwa odczyt pełnego zdjęcia",
                          preview});
        }
      }
    } catch (const vips::VError &) {
      vips_error_clear();
    } catch (const std::runtime_error &) {
      vips_error_clear();
    }
  }
  VImage preview;
  PreviewCache entry;
  int turn = 1; // EXIF orientation still to apply to the JPEG preview

  if (!raw && jpeg) {
    int shrink = 1;
    while (shrink < 8 &&
           std::max(original.width(), original.height()) / (shrink * 2) >=
               previewEdge)
      shrink *= 2;
    int previewLevel = int(std::log2(shrink));
    while (std::max(original.width(), original.height()) /
               std::ldexp(1.0, previewLevel) >
           previewEdge * 2.0)
      ++previewLevel;
    const double divisor = std::ldexp(1.0, previewLevel);
    int w = std::max(1, int(std::round(original.width() / divisor)));
    int h = std::max(1, int(std::round(original.height() / divisor)));
    if (orientation >= 5) // `original` is upright; the preview is not yet
      std::swap(w, h);
    // The photo someone waits for: a large one is decoded whole, by the NVIDIA
    // card, else by all cores of the processor. Either takes less time than
    // its preview alone takes one core.
    NvjpegBackend::Photo card;
    VImage whole, reduced;
    if (earlyPreview) {
      card = NvjpegBackend::photo(path, header,
                                  previewLevel ? QSize(w, h) : QSize(), cancel);
      whole = card.full;
      reduced = card.reduced;
      if (!whole.get_image() && !cancel->load()) {
        const auto cores = JpegParallel::photo(path, header, shrink, cancel);
        whole = cores.full;
        reduced = cores.reduced;
      }
    }
    if (cancel->load())
      fail("Anulowano");
    QString ignored;
    if (whole.get_image()) {
      replaceOriginal(whole, orientation, profile);
      preview = reduced.get_image() ? reduced : whole;
      turn = orientation;
    } else {
      preview = withExifOrientation(
          VImage::jpegload(QFile::encodeName(path).constData(),
                           VImage::option()
                               ->set("shrink", shrink)
                               ->set("access", VIPS_ACCESS_SEQUENTIAL)
                               ->set("fail_on", VIPS_FAIL_ON_ERROR)));
      // Stays in the stored orientation until it is in memory (turnedPixels).
      turn = exifOrientation(preview);
    }
    preview = displayImage(preview, profile, ignored);
    if (preview.width() != w || preview.height() != h)
      preview = preview.resize(
          double(w) / preview.width(),
          VImage::option()->set("vscale", double(h) / preview.height()));
    if (quint64(preview.width()) * preview.height() * 8 <=
        256ULL * 1024 * 1024) {
      entry.levelImage =
          turnedPixels(pixels(preview, cancel, threads), turn, cancel);
      turn = 1;
      entry.level = previewLevel;
      preview = imageFromPixels(entry.levelImage);
      levels[previewLevel] = preview;
      materializedBytes += quint64(entry.levelImage.sizeInBytes());
    }
    // By the time someone zooms in, CUDA will have started.
    if (card.starting && !whole.get_image() && entry.level != 0)
      unread = {path, profile, header, orientation};
  } else {
    int level = 0;
    while (std::max(original.width(), original.height()) /
               std::ldexp(1.0, level + 1) >=
           previewEdge)
      ++level;
    // Reduced first, then converted, as a JPEG is: the colours of 100 Mpx took
    // longer than everything else together.
    const auto sharp = [] {
      return VImage::option()->set("kernel", VIPS_KERNEL_LANCZOS3);
    };
    QString ignored;
    VImage quick;
    // As libvips reduces too: means first, and the last two times with
    // Lanczos3. A RAW photo has no `header`: LibRaw developed it.
    if (level > 1 && !raw && earlyPreview) {
      const double divisor = std::ldexp(1.0, level);
      const QSize aim(std::max(1, int(std::round(header.width() / divisor))),
                      std::max(1, int(std::round(header.height() / divisor))));
      quick = TiffRows::reduced(path, header, aim * 2, cancel);
    }
    if (cancel->load())
      fail("Anulowano");
    if (quick.get_image()) {
      quick = quick.resize(0.5, sharp());
      preview = displayImage(quick, profile, ignored);
      entry.levelImage =
          turnedPixels(pixels(preview, cancel, threads), orientation, cancel);
    } else {
      preview = level ? displayImage(deepened(stored).resize(
                                         std::ldexp(1.0, -level), sharp()),
                                     profile, ignored)
                      : original;
      entry.levelImage = pixels(preview, cancel, threads);
    }
    entry.level = level;
    preview = imageFromPixels(entry.levelImage);
    levels[level] = preview;
    materializedBytes += quint64(entry.levelImage.sizeInBytes());
  }
  double ratio =
      entry.level >= 0
          ? 1.0
          : std::min(1.0, double(previewEdge) /
                              std::max(preview.width(), preview.height()));
  if (ratio < 1.0)
    preview = preview.resize(
        ratio, VImage::option()->set("kernel", VIPS_KERNEL_LANCZOS3));
  if (cancel->load())
    fail("Anulowano");
  auto result = entry.level >= 0
                    ? entry.levelImage
                    : turnedPixels(pixels(preview, cancel), turn, cancel);
  entry.display = result;
  entry.info = {{original.width(), original.height()}, note, result};
  // Display and reduced pyramid share the same allocation through QImage.
  quint64 ownedBytes =
      quint64(result.sizeInBytes()) + quint64(entry.info.text.size()) * 4 +
      quint64(previewKey.size()) * 2 + sizeof(PreviewCache) + 512;
  int cost = int(ownedBytes / 1024 + 1);
  putPreview(previewKey, std::move(entry), cost);
  return {{original.width(), original.height()}, note, result};
}
Tile Document::tile(int level, int x, int y) {
  if (!original.get_image() || level < 0 || level > 24 || x < 0 || y < 0)
    fail("Nieprawidłowy kafelek.");
  Tile out{level, x, y, {}};
  if (auto cached = cache.object(identity + out.key())) {
    out.image = *cached;
    return out;
  }
  // Finer than the ready preview (the first level after the photo itself):
  // now the whole photo is needed. One try; else the processor reads it.
  if (unread)
    if (const auto ready = levels.upper_bound(0);
        ready == levels.end() || level < ready->first) {
      const auto [path, profile, header, orientation] = *unread;
      unread.reset();
      auto whole = NvjpegBackend::photo(path, header, {}, cancellation).full;
      if (!whole.get_image() && !cancellation->load())
        whole = JpegParallel::photo(path, header, 1, cancellation).full;
      if (whole.get_image())
        replaceOriginal(whole, orientation, profile);
    }
  if (!levels.contains(level)) {
    VImage image;
    auto nearest = levels.upper_bound(level);
    --nearest;
    // Reuse prepared dyadic levels for fit/overview. For finer detail use
    // the original loader once: decoding the same JPEG separately at 1/4,
    // 1/2 and 1/1 was slower on the real corpus (entropy decode dominates).
    int targetWidth =
        std::max(1, int(std::round(original.width() / std::ldexp(1.0, level))));
    int targetHeight = std::max(
        1, int(std::round(original.height() / std::ldexp(1.0, level))));
    // Anchor every mip size to the original: rounding a rounded parent can
    // otherwise grow odd-sized photographs by a pixel and misalign tiles.
    image = nearest->second.resize(
        double(targetWidth) / nearest->second.width(),
        VImage::option()
            ->set("vscale", double(targetHeight) / nearest->second.height())
            ->set("kernel", VIPS_KERNEL_LANCZOS3));
    quint64 bytes = quint64(image.width()) * image.height() * 8;
    if (level >= 3 && bytes <= 32ULL * 1024 * 1024 &&
        materializedBytes + bytes <= 384ULL * 1024 * 1024) {
      image = image.copy_memory();
      materializedBytes += bytes;
    }
    levels.emplace(level, image);
  }
  auto image = levels.at(level);
  int left = x * 512, top = y * 512;
  int w = std::min(512, image.width() - left),
      h = std::min(512, image.height() - top);
  if (w <= 0 || h <= 0)
    fail("Kafelek poza obrazem.");
  // 1-pixel gutters prevent seams under GPU bilinear filtering.
  int l = std::max(0, left - 1), t = std::max(0, top - 1);
  int r = std::min(image.width(), left + w + 1),
      b = std::min(image.height(), top + h + 1);
  auto crop = image.crop(l, t, r - l, b - t);
  vips_image_set_progress(crop.get_image(), true);
  g_signal_connect(crop.get_image(), "eval",
                   G_CALLBACK(+[](VipsImage *im, VipsProgress *, void *data) {
                     if (static_cast<std::atomic_bool *>(data)->load())
                       vips_image_set_kill(im, true);
                   }),
                   cancellation.get());
  size_t bytes = 0;
  std::unique_ptr<void, decltype(&g_free)> data(crop.write_to_memory(&bytes),
                                                &g_free);
  QImage q(static_cast<const uchar *>(data.get()), r - l, b - t, (r - l) * 8,
           QImage::Format_RGBA64);
  out.image = q.copy();
  cache.insert(identity + out.key(), new QImage(out.image),
               int(out.image.sizeInBytes() / 1024 + 1));
  return out;
}

// WebP, AVIF, HEIC and camera RAW through the engine: the photo opens, turns
// upright exactly once, keeps transparency and high bit depth, and gives a
// thumbnail.
// Fixtures are written at run time; a format whose encoder this libvips or
// libheif lacks is reported as skipped.
#include "dng_fixture.h"
#include "document.h"
#include "exif_orientation.h"
#include "raster_source.h"
#include "thumbnail_cache.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QTemporaryDir>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <vector>

using vips::VImage;

namespace {
int failures = 0;
void check(bool ok, const QString &what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.toUtf8().constData());
    ++failures;
  }
}
bool near(QColor c, int r, int g, int b) {
  return std::abs(c.red() - r) <= 40 && std::abs(c.green() - g) <= 40 &&
         std::abs(c.blue() - b) <= 40;
}
bool hasOperation(const char *name) {
  return vips_type_find("VipsOperation", name) != 0;
}
// 64×32, red left half and blue right half: a turn shows in the pixels.
VImage landscape() {
  auto rgb = [](double r, double g, double b) {
    return VImage::black(32, 32, VImage::option()->set("bands", 3))
        .new_from_image({r, g, b});
  };
  return rgb(220, 30, 30)
      .join(rgb(30, 30, 220), VIPS_DIRECTION_HORIZONTAL)
      .cast(VIPS_FORMAT_UCHAR)
      .copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
}
// Writes `image` with libvips; false when this build cannot (no encoder).
bool save(const VImage &image, const QString &path, vips::VOption *options) {
  try {
    image.write_to_file(path.toUtf8().constData(), options);
    return QFile::exists(path);
  } catch (const vips::VError &) {
    vips_error_clear();
    return false;
  }
}
// Cancels the thumbnail and the opening of `path` at every single read and
// seek of its source in turn; with `unplug`, the file loses its contents
// there instead, as on a disk pulled out. libheif asserts that some reads and
// seeks succeed: when one failed, the whole program was aborted (scrolling
// past a HEIC photo at the wrong moment). Reaching the end is the test.
int cancelAnywhere(const QString &path, bool unplug) {
  struct Stop {
    std::atomic_int calls{0}; // libvips reads on several threads
    int at = 0;
    QByteArray victim;
    std::shared_ptr<std::atomic_bool> token;
  } stop;
  const QString copy = path + (unplug ? ".unplug" : ".cancel");
  QFile whole(path);
  if (!whole.open(QIODevice::ReadOnly))
    return 0;
  const QByteArray bytes = whole.readAll();
  if (unplug)
    stop.victim = QFile::encodeName(copy);
  g_object_unref(vips_source_custom_new()); // registers the signals
  const guint signals[] = {
      g_signal_lookup("read", VIPS_TYPE_SOURCE_CUSTOM),
      g_signal_lookup("seek", VIPS_TYPE_SOURCE_CUSTOM)};
  gulong hooks[2];
  for (int i = 0; i < 2; ++i)
    hooks[i] = g_signal_add_emission_hook(
        signals[i], 0,
        +[](GSignalInvocationHint *, guint, const GValue *, gpointer data) {
          auto *s = static_cast<Stop *>(data);
          if (++s->calls == s->at) {
            if (s->victim.isEmpty())
              s->token->store(true);
            else if (::truncate(s->victim.constData(), 0))
              std::perror("truncate");
          }
          return gboolean(TRUE);
        },
        &stop, nullptr);
  int cancelled = 0;
  for (bool whole : {false, true})
    for (stop.at = 1; stop.at < 5000; ++stop.at) {
      stop.calls = 0;
      if (stop.at == 1 || unplug) {
        QFile fresh(copy);
        if (!fresh.open(QIODevice::WriteOnly) ||
            fresh.write(bytes) != bytes.size())
          return 0;
      }
      stop.token = std::make_shared<std::atomic_bool>(false);
      try {
        if (whole)
          Document().open(copy, {}, stop.token, {}, 256);
        else
          decodeThumbnail(copy, 64, stop.token);
      } catch (const std::exception &) {
        vips_error_clear();
      }
      if (stop.calls < stop.at)
        break; // finished before the cancellation: every point is covered
      ++cancelled;
    }
  for (int i = 0; i < 2; ++i)
    g_signal_remove_emission_hook(signals[i], hooks[i]);
  QFile::remove(copy);
  return cancelled;
}
// The same picture with a "uuid" box, as cameras add for their own data:
// libheif also asserts that reading that box's type succeeds.
void neverAborts(const QString &name, const QString &path) {
  QFile in(path);
  const QString extended = path + ".uuid.heic";
  QFile out(extended);
  const QByteArray box = QByteArray("\0\0\0\x28" "uuid", 8) +
                         QByteArray(32, 'k');
  check(in.open(QIODevice::ReadOnly) && out.open(QIODevice::WriteOnly) &&
            out.write(in.readAll() + box) > box.size(),
        name + " with a uuid box written");
  out.close();
  for (bool unplug : {false, true})
    check(cancelAnywhere(extended, unplug) > 20,
          name + (unplug ? " unplugged" : " cancelled") +
              " at every read and seek");
}
QImage photo(Document &doc) {
  return QImage::fromData(doc.encodePng(1 << 20));
}
QImage thumb(const QString &path, int edge = 64) {
  auto token = std::make_shared<std::atomic_bool>(false);
  return decodeThumbnail(path, edge, token);
}
// Portrait photo stored as landscape pixels with EXIF orientation 6: upright
// it is 32×64 with red on top. A second turn would make it 64×32 again.
void upright(const QString &name, const QString &path) {
  auto token = std::make_shared<std::atomic_bool>(false);
  Document doc;
  try {
    const auto info = doc.open(path, {}, token);
    check(info.size == QSize(32, 64), name + ": upright once (size " +
                                          QString::number(info.size.width()) +
                                          "×" +
                                          QString::number(info.size.height()) +
                                          ")");
    const auto image = photo(doc);
    check(image.size() == QSize(32, 64), name + ": rendered upright");
    if (image.size() == QSize(32, 64)) {
      check(near(image.pixelColor(16, 8), 220, 30, 30), name + ": red on top");
      check(near(image.pixelColor(16, 56), 30, 30, 220),
            name + ": blue at the bottom");
    }
  } catch (const std::exception &e) {
    check(false, name + ": open: " + QString::fromUtf8(e.what()));
  }
  try {
    const auto small = thumb(path);
    check(small.size() == QSize(32, 64),
          name + ": thumbnail upright once (size " +
              QString::number(small.width()) + "×" +
              QString::number(small.height()) + ")");
    if (small.size() == QSize(32, 64))
      check(near(small.pixelColor(16, 8), 220, 30, 30),
            name + ": thumbnail red on top");
  } catch (const std::exception &e) {
    check(false, name + ": thumbnail: " + QString::fromUtf8(e.what()));
  }
}
void transparent(const QString &name, const QString &path) {
  auto token = std::make_shared<std::atomic_bool>(false);
  Document doc;
  try {
    check(doc.open(path, {}, token).size == QSize(64, 32), name + ": size");
    const auto image = photo(doc);
    check(image.hasAlphaChannel(), name + ": alpha kept");
    if (!image.isNull())
      check(image.pixelColor(8, 8).alpha() < 30 &&
                image.pixelColor(56, 8).alpha() > 220,
            name + ": alpha values");
  } catch (const std::exception &e) {
    check(false, name + ": open: " + QString::fromUtf8(e.what()));
  }
}
// Runs `upright` when the fixture really carries the turn; a libvips without
// libexif (OpenBSD) or a libheif that does not store it is noted as skipped.
void turned(const QString &name, const QString &path, bool heif,
            QStringList &skipped) {
  try {
    const auto loaded = VImage::new_from_file(path.toUtf8().constData());
    // HEIF: libheif turns the pixels and libvips drops the orientation.
    const bool carried =
        heif ? loaded.width() == 32 && loaded.height() == 64 &&
                   !loaded.get_typeof(VIPS_META_ORIENTATION)
             : loaded.width() == 64 && exifOrientation(loaded) == 6;
    if (carried)
      upright(name, path);
    else
      skipped << name + " (plik bez zapisanego obrotu)";
  } catch (const vips::VError &e) {
    check(false, name + ": fixture: " + QString::fromUtf8(e.what()));
  }
}
// The decoder message when libheif has no codec (child process, see main).
int decoderMissing(const QString &path) {
  auto token = std::make_shared<std::atomic_bool>(false);
  Document doc;
  try {
    doc.open(path, {}, token);
    std::puts("formats: libheif decoders are built in; missing codec skipped");
    return 0;
  } catch (const std::exception &e) {
    const QString text = QString::fromUtf8(e.what());
    if (text == heifDecoderMissingText())
      std::puts("formats: missing codec message ok");
    else
      std::fprintf(stderr, "FAIL: missing codec message: %s\n", e.what());
    try {
      thumb(path);
      std::fputs("FAIL: thumbnail without a codec\n", stderr);
      return 1;
    } catch (const std::exception &t) {
      if (QString::fromUtf8(t.what()) != heifDecoderMissingText()) {
        std::fprintf(stderr, "FAIL: thumbnail message: %s\n", t.what());
        return 1;
      }
    }
    return text == heifDecoderMissingText() ? 0 : 1;
  }
}
} // namespace

// A photo without a profile is taken as sRGB as it is. The thumbnail must look
// like that of the same photo with an sRGB profile, and grey must stay grey.
void untagged(const QString &dir) {
  using vips::VImage;
  const auto option = [] { return VImage::option(); };
  auto noise = VImage::gaussnoise(60, 40, option()->set("mean", 128)
                                              ->set("sigma", 60)
                                              ->set("seed", 5))
                   .resize(20);
  auto rgb = noise.bandjoin(noise.rot180() * 0.9 + 10)
                 .bandjoin(noise.fliphor() * 0.8 + 40)
                 .cast(VIPS_FORMAT_UCHAR)
                 .copy(option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
  auto tagged = rgb.copy();
  VipsBlob *profile = nullptr;
  if (!vips_icc_present() || vips_profile_load("srgb", &profile, nullptr))
    return vips_error_clear();
  size_t length = 0;
  const void *data = vips_blob_get(profile, &length);
  vips_image_set_blob_copy(tagged.get_image(), VIPS_META_ICC_NAME, data, length);
  vips_area_unref(VIPS_AREA(profile));
  rgb.write_to_file((dir + "/untagged.png").toUtf8().constData());
  tagged.write_to_file((dir + "/tagged.png").toUtf8().constData());
  rgb.extract_band(1)
      .copy(option()->set("interpretation", VIPS_INTERPRETATION_B_W))
      .write_to_file((dir + "/grey.png").toUtf8().constData());
  const auto a = thumb(dir + "/untagged.png", 256),
             b = thumb(dir + "/tagged.png", 256),
             grey = thumb(dir + "/grey.png", 256);
  int worst = a.size() == b.size() && !a.isNull() ? 0 : 255, tint = 0;
  for (int y = 0; !worst && y < a.height(); ++y)
    for (int x = 0; x < a.width() * 4; ++x)
      worst = std::max(worst, std::abs(a.constScanLine(y)[x] - b.constScanLine(y)[x]));
  for (int y = 0; y < grey.height(); ++y)
    for (int x = 0; x < grey.width(); ++x) {
      const auto pixel = grey.pixelColor(x, y);
      tint = std::max({tint, std::abs(pixel.red() - pixel.green()),
                       std::abs(pixel.red() - pixel.blue())});
    }
  check(worst <= 1, "a photo without a profile is shown as sRGB");
  check(!grey.isNull() && tint <= 1, "a grey photo stays grey");
}

// The preview of a large photo is reduced before its colours are converted.
// It must look like the full-resolution picture (tiles) reduced afterwards.
void reduced(const QString &dir) {
  using vips::VImage;
  const auto option = [] { return VImage::option(); };
  auto noise = VImage::gaussnoise(70, 50, option()->set("mean", 128)
                                              ->set("sigma", 30)
                                              ->set("seed", 9))
                   .resize(60);
  const auto rgb =
      noise.bandjoin(noise.rot180() * 0.9 + 10)
          .bandjoin(noise.fliphor() * 0.8 + 30)
          .cast(VIPS_FORMAT_UCHAR)
          .copy(option()->set("interpretation", VIPS_INTERPRETATION_sRGB));
  auto deep = rgb.colourspace(VIPS_INTERPRETATION_RGB16).copy();
  VipsBlob *profile = nullptr;
  if (vips_icc_present() && !vips_profile_load("p3", &profile, nullptr)) {
    size_t length = 0;
    const void *data = vips_blob_get(profile, &length);
    vips_image_set_blob_copy(deep.get_image(), VIPS_META_ICC_NAME, data, length);
    vips_area_unref(VIPS_AREA(profile));
  }
  vips_error_clear();
  rgb.write_to_file((dir + "/eight.tif").toUtf8().constData());
  deep.write_to_file((dir + "/sixteen.tif").toUtf8().constData());
  rgb.extract_band(1)
      .copy(option()->set("interpretation", VIPS_INTERPRETATION_B_W))
      .write_to_file((dir + "/grey.tif").toUtf8().constData());
  for (const QString name : {"eight", "sixteen", "grey"}) {
    Document doc;
    const auto info = doc.open(dir + "/" + name + ".tif", {},
                               std::make_shared<std::atomic_bool>(false), {},
                               1024, {800, 600});
    const auto preview = info.preview;
    check(preview.width() < info.size.width() / 2, name + ": reduced preview");
    // One full-resolution tile against the same place in the preview.
    const auto tile = doc.tile(0, 2, 2).image; // starts at 1023 (gutter)
    const double scale = double(preview.width()) / info.size.width();
    double sum = 0;
    int count = 0;
    for (int y = 64; y < 448; y += 64)
      for (int x = 64; x < 448; x += 64) {
        double r = 0, g = 0, b = 0;
        const int half = int(1 / scale / 2);
        for (int dy = -half; dy < half; ++dy)
          for (int dx = -half; dx < half; ++dx) {
            const auto p = tile.pixelColor(x + dx, y + dy);
            r += p.red(), g += p.green(), b += p.blue();
          }
        const double n = 4.0 * half * half;
        const auto q = preview.pixelColor(int((1023 + x) * scale),
                                          int((1023 + y) * scale));
        sum += std::abs(q.red() - r / n) + std::abs(q.green() - g / n) +
               std::abs(q.blue() - b / n);
        count += 3;
      }
    check(sum / count < 3, name + ": the preview has the photo's colours (" +
                               QString::number(sum / count) + ")");
  }
}

// A camera's RAW photo opens like any other: for the screen and for the
// clipboard, small and so wide that its preview is reduced.
void raw(const QString &dir) {
  for (const QSize size : {QSize(96, 64), QSize(4200, 260)})
    for (const bool early : {true, false}) {
      const auto name = QString("RAW %1×%2%3: ")
                            .arg(size.width())
                            .arg(size.height())
                            .arg(early ? " for the screen" : "");
      const QString path = dir + QString("/aparat-%1.dng").arg(size.width());
      QFile file(path);
      const auto bytes = smallDng(size.width(), size.height());
      check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(),
            name + "fixture");
      file.close();
      try {
        Document document;
        const auto cancel = std::make_shared<std::atomic_bool>(false);
        const Info info = document.open(
            path, {}, cancel,
            early ? std::function<void(const Info &)>([](const Info &) {})
                  : std::function<void(const Info &)>(),
            1024, {800, 600});
        check(info.size.height() > info.size.width() &&
                  std::abs(info.size.height() - size.width()) <= 8 &&
                  std::abs(info.size.width() - size.height()) <= 8,
              name + "upright size");
        check(!info.preview.isNull() && info.text.contains("Prism"),
              name + "preview and the camera's name");
        const QImage tile = document.tile(0, 0, 0).image;
        check(!tile.isNull() &&
                  tile.pixelColor(20, tile.height() - 20).lightness() >
                      tile.pixelColor(20, 20).lightness(),
              name + "brighter downwards");
      } catch (const std::exception &e) {
        check(false, name + e.what());
      }
    }
}

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (VIPS_INIT(argv[0]))
    return 2;
  vips_cache_set_max(0);
  if (argc == 3 && QByteArray(argv[1]) == "--decoder-missing")
    return decoderMissing(QString::fromLocal8Bit(argv[2]));
  QTemporaryDir tmp;
  const QString dir = tmp.path();
  QStringList skipped;

  // The listed extensions all reach a loader the engine accepts.
  for (const char *loader :
       {"VipsForeignLoadHeifSource", "VipsForeignLoadWebpSource",
        "VipsForeignLoadJpegSource", "VipsForeignLoadTiffSource",
        "VipsForeignLoadPngSource"})
    check(supportedLoader(loader), QString("accepted: ") + loader);
  check(!supportedLoader("VipsForeignLoadSvgSource") && !supportedLoader(nullptr),
        "other loaders refused");
  check(heifLoader("VipsForeignLoadHeifSource") &&
            !heifLoader("VipsForeignLoadWebpSource"),
        "HEIF loader recognised");
  // A missing library is named only when libvips really lacks it; otherwise
  // the file itself is not a photo libvips recognises.
  check(unsupportedFormat("HEIC", nullptr).contains("libheif") ==
                !hasOperation("heifload") &&
            unsupportedFormat("avif", nullptr).contains("libheif") ==
                !hasOperation("heifload") &&
            unsupportedFormat("webp", nullptr).contains("libwebp") ==
                !hasOperation("webpload") &&
            unsupportedFormat("heic", "VipsForeignLoadSvgSource")
                .startsWith("Obsługiwane:") &&
            unsupportedFormat("jpg", nullptr).startsWith("Obsługiwane:"),
        "unsupported format messages");

  untagged(dir);
  reduced(dir);
  raw(dir);

  // Orientation 6 as libvips metadata and as a raw EXIF block, so the files
  // carry it also where libvips has no libexif.
  static const unsigned char exif[] = {
      'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0,
      0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0};
  auto rotated = landscape().copy();
  vips_image_set_blob_copy(rotated.get_image(), VIPS_META_EXIF_NAME, exif,
                           sizeof exif);
  rotated.set(VIPS_META_ORIENTATION, 6);
  // Reference: the same picture as JPEG turns the same way.
  const QString jpeg = dir + "/rotated.jpg";
  check(save(rotated, jpeg, VImage::option()->set("Q", 95)), "JPEG saved");
  turned("JPEG", jpeg, false, skipped);

  // A phone-sized JPEG turned by EXIF (iPhone portrait: 6, upside down: 3).
  // Its preview is decoded with little or no shrink, so turning it must not
  // read a sequential JPEG out of order (a black window in 0.16). 8000×4200
  // at 4096 is too large to keep as a pyramid level, so the preview is
  // reduced and turned afterwards; the other sizes turn the kept level.
  for (const int orientation : {6, 3, 8}) {
    const QSize stored =
        orientation == 6 ? QSize(8000, 4200) : QSize(4000, 2000);
    const QString name = QString("JPEG %1×%2, orientation %3")
                             .arg(stored.width())
                             .arg(stored.height())
                             .arg(orientation);
    auto big = landscape().resize(
        stored.width() / 64.0, VImage::option()
                                   ->set("vscale", stored.height() / 32.0)
                                   ->set("kernel", VIPS_KERNEL_NEAREST));
    auto block = std::vector<unsigned char>(exif, exif + sizeof exif);
    block[24] = static_cast<unsigned char>(orientation);
    big = big.copy();
    vips_image_set_blob_copy(big.get_image(), VIPS_META_EXIF_NAME,
                             block.data(), block.size());
    big.set(VIPS_META_ORIENTATION, orientation);
    const QString path = dir + QString("/IMG_%1.JPG").arg(orientation);
    check(save(big, path, VImage::option()->set("Q", 90)), name + ": saved");
    const bool portrait = orientation >= 5;
    const QSize upright = portrait ? stored.transposed() : stored;
    for (const int edge : {4096, 2048, 1024}) {
      auto token = std::make_shared<std::atomic_bool>(false);
      Document doc;
      try {
        const auto info = doc.open(path, {}, token, {}, edge);
        const auto &p = info.preview;
        check(info.size == upright, name + ": size");
        check(!p.isNull() && (p.height() > p.width()) == portrait,
              name + QString(": preview %1 upright").arg(edge));
        if (p.isNull())
          continue;
        // 6: red on top; 8: blue on top; 3: blue left, red right.
        const QColor first = portrait ? p.pixelColor(p.width() / 2, p.height() / 8)
                                      : p.pixelColor(p.width() / 8, p.height() / 2);
        const bool redFirst = orientation == 6;
        check(redFirst ? near(first, 220, 30, 30) : near(first, 30, 30, 220),
              name + QString(": preview %1 colours").arg(edge));
      } catch (const std::exception &e) {
        check(false, name + QString(": preview %1: ").arg(edge) + e.what());
      }
    }
  }

  QString avif;
  if (hasOperation("webpsave")) {
    const QString webp = dir + "/rotated.WEBP";
    if (save(rotated, webp, VImage::option()->set("Q", 95))) {
      turned("WebP", webp, false, skipped);
      const QString alpha = dir + "/alpha.webp";
      auto rgba = landscape().bandjoin(
          VImage::black(32, 32).join(VImage::black(32, 32) + 255,
                                     VIPS_DIRECTION_HORIZONTAL)
              .cast(VIPS_FORMAT_UCHAR));
      check(save(rgba, alpha, VImage::option()->set("lossless", true)),
            "WebP with alpha saved");
      transparent("WebP alpha", alpha);
    } else
      skipped << "WebP (zapis)";
  } else
    skipped << "WebP";

  if (hasOperation("heifsave")) {
    avif = dir + "/rotated.avif";
    if (save(rotated, avif,
             VImage::option()->set("compression", VIPS_FOREIGN_HEIF_COMPRESSION_AV1)
                 ->set("Q", 90))) {
      // Upright pixels with a stale EXIF orientation, as an iPhone HEIC has.
      turned("AVIF", avif, true, skipped);
      neverAborts("AVIF", avif);
      const QString alpha = dir + "/alpha.avif";
      auto rgba = landscape().bandjoin(
          VImage::black(32, 32).join(VImage::black(32, 32) + 255,
                                     VIPS_DIRECTION_HORIZONTAL)
              .cast(VIPS_FORMAT_UCHAR));
      if (save(rgba, alpha,
               VImage::option()->set("compression", VIPS_FOREIGN_HEIF_COMPRESSION_AV1)
                   ->set("lossless", true)))
        transparent("AVIF alpha", alpha);
      else
        skipped << "AVIF z przezroczystością";
      // 12-bit AVIF arrives as 16-bit RGB.
      const QString deep = dir + "/deep.avif";
      auto wide = landscape()
                      .cast(VIPS_FORMAT_USHORT)
                      .linear(257.0, 0.0)
                      .cast(VIPS_FORMAT_USHORT)
                      .copy(VImage::option()->set("interpretation",
                                                  VIPS_INTERPRETATION_RGB16));
      if (save(wide, deep,
               VImage::option()->set("compression", VIPS_FOREIGN_HEIF_COMPRESSION_AV1)
                   ->set("bitdepth", 12)
                   ->set("Q", 90))) {
        auto token = std::make_shared<std::atomic_bool>(false);
        Document doc;
        try {
          check(doc.open(deep, {}, token).size == QSize(64, 32), "AVIF 12-bit size");
          const auto image = photo(doc);
          check(!image.isNull() && near(image.pixelColor(8, 16), 220, 30, 30) &&
                    near(image.pixelColor(56, 16), 30, 30, 220),
                "AVIF 12-bit colours");
          check(!thumb(deep).isNull(), "AVIF 12-bit thumbnail");
        } catch (const std::exception &e) {
          check(false, QString("AVIF 12-bit: ") + e.what());
        }
      } else
        skipped << "AVIF 12-bit";
    } else {
      avif.clear();
      skipped << "AVIF (brak kodera AV1)";
    }
    const QString heic = dir + "/IMG_0001.HEIC";
    if (save(rotated, heic,
             VImage::option()->set("compression", VIPS_FOREIGN_HEIF_COMPRESSION_HEVC)
                 ->set("Q", 90))) {
      turned("HEIC", heic, true, skipped);
      neverAborts("HEIC", heic);
    } else
      skipped << "HEIC (brak kodera HEVC, np. x265)";
  } else
    skipped << "HEIC/AVIF (libvips bez libheif)";

  // Without codec plugins libheif still reads the header; the photo and its
  // thumbnail then fail with a message that names the missing plugin.
  if (!avif.isEmpty()) {
    QDir(dir).mkdir("no-plugins");
    QProcess child;
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("LIBHEIF_PLUGIN_PATH", dir + "/no-plugins");
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    child.start(QCoreApplication::applicationFilePath(),
                {"--decoder-missing", avif});
    check(child.waitForFinished(60000) && child.exitStatus() == QProcess::NormalExit &&
              child.exitCode() == 0,
          "missing codec run");
  }

  vips_shutdown();
  if (!skipped.isEmpty())
    std::printf("formats: skipped: %s\n", skipped.join(", ").toUtf8().constData());
  if (failures)
    return 1;
  std::puts("formats: ok");
  return 0;
}

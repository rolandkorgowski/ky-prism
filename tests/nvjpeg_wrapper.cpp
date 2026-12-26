#include "document.h"
#include "exif_orientation.h"
#include "nvjpeg_backend.h"
#include "system_memory.h"
#include "thumbnail_cache.h"
#include <QColorSpace>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <chrono>
#include <iostream>
#include <thread>
static void check(bool ok, const char *text) {
  if (!ok)
    throw std::runtime_error(text);
}
using Token = std::shared_ptr<std::atomic_bool>;
// The JPEG with other marks of what its three components are: a JFIF segment,
// Adobe's marker for RGB, or the names R, G and B.
static QByteArray remarked(QByteArray jpeg, bool jfif, bool adobe, bool named) {
  const auto at = [&](qsizetype i) { return uchar(jpeg.at(i)); };
  while (at(2) == 0xff && (at(3) & 0xf0) == 0xe0)
    jpeg.remove(2, 2 + (at(4) << 8 | at(5)));
  if (adobe)
    jpeg.insert(2, QByteArray::fromHex("ffee000e41646f626500640000000000"));
  if (jfif)
    jpeg.insert(2, QByteArray::fromHex("ffe000104a46494600010100000100010000"));
  if (!named)
    return jpeg;
  for (qsizetype i = 2; i + 4 < jpeg.size();) {
    const int marker = at(i + 1);
    const qsizetype length = at(i + 2) << 8 | at(i + 3);
    const bool frame = marker == 0xc0, scan = marker == 0xda;
    if (frame || scan)
      for (int c = 0; c < 3; ++c)
        jpeg[i + (frame ? 10 + 3 * c : 5 + 2 * c)] = "RGB"[c];
    if (scan)
      break;
    i += 2 + length;
  }
  return jpeg;
}
static QString store(const QString &path, const QByteArray &bytes) {
  QFile file(path);
  check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(),
        "fixture written");
  return path;
}
static void rgbFiles(const QString &directory, const QByteArray &jpeg) {
  const auto token = std::make_shared<std::atomic_bool>(false);
  int number = 0;
  for (const bool named : {false, true}) {
    const auto path = store(directory + QString("/rgb%1.jpg").arg(++number),
                            remarked(jpeg, false, !named, named));
    qputenv("PRISM_JPEG_BACKEND", "cpu");
    const auto expected = decodeThumbnail(path, 512, token);
    const auto color = expected.pixelColor(30, 30);
    check(std::abs(color.red() - 200) > 20, "fixture is not read as RGB");
    qputenv("PRISM_JPEG_BACKEND", "auto");
    const auto decoded = NvjpegBackend::decoded();
    check(decodeThumbnail(path, 512, token) == expected &&
              NvjpegBackend::decoded() == decoded,
          "RGB JPEG went to the card");
  }
  // JFIF means YCbCr, whatever Adobe's marker says.
  const auto path =
      store(directory + "/jfif.jpg", remarked(jpeg, true, true, true));
  const auto decoded = NvjpegBackend::decoded();
  decodeThumbnail(path, 512, token);
  check(NvjpegBackend::decoded() == decoded + 1, "JFIF JPEG kept from the card");
}
// Whole photographs in the window: the first one does not wait for CUDA.
static void photographs(const QString &directory) {
  const auto meminfo = store(directory + "/meminfo",
                             "MemTotal: 32000000 kB\nMemAvailable: 20000000 kB\n");
  qputenv("PRISM_MEMINFO", meminfo.toUtf8());
  if (SystemMemory::now().availableKiB < 0)
    return; // not Linux: the free memory is unknown, the card is never asked
  qputenv("PRISM_JPEG_BACKEND", "auto");
  const auto path = directory + "/large.jpg";
  (vips::VImage::black(5200, 4000, vips::VImage::option()->set("bands", 3)) +
   std::vector<double>{200, 70, 25})
      .jpegsave(path.toUtf8().constData());
  const auto token = std::make_shared<std::atomic_bool>(false);
  auto open = [&](Document &document) {
    Document::clearSharedPreviews();
    return document
        .open(path, {}, token, [](const Info &) {}, 1024, {640, 480})
        .preview;
  };
  Document document;
  const auto first = open(document); // CUDA is starting meanwhile
  check(NvjpegBackend::photos() == 0 && !first.isNull(),
        "first photo waited for the card");
  check(NvjpegBackend::available(), "card not started in the background");
  document.tile(0, 1, 1);
  check(NvjpegBackend::photos() == 1, "card not used once it is ready");
  Document second;
  check(open(second).size() == first.size() && NvjpegBackend::photos() == 2,
        "photo not taken from the card");
  qputenv("PRISM_FAKE_NVJPEG_FAIL", "1");
  Document third;
  check(open(third) == first && NvjpegBackend::photos() == 2 &&
            !third.tile(0, 1, 1).image.isNull(),
        "failed card did not leave the photo to the processor");
  qunsetenv("PRISM_FAKE_NVJPEG_FAIL");
  // Giving memory back takes a while; the card stays ready meanwhile.
  qputenv("PRISM_FAKE_NVJPEG_SLOW_TRIM", "1");
  std::thread trimming([] { NvjpegBackend::trim(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  Document fourth;
  const bool shown = open(fourth).size() == first.size();
  const auto photos = NvjpegBackend::photos();
  const auto text = NvjpegBackend::diagnostic();
  trimming.join();
  qunsetenv("PRISM_FAKE_NVJPEG_SLOW_TRIM");
  check(shown && photos == 3, "a busy card was taken for one not started");
  check(!text.contains("initialization"), "diagnostics of a busy card");
  qunsetenv("PRISM_MEMINFO");
}
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (VIPS_INIT(argv[0]))
    return 2;
  vips_cache_set_max(0);
  vips_concurrency_set(2);
  int result = 0;
  try {
    QTemporaryDir dir;
    const auto path = dir.path() + "/Zażółć [#] GPU.jpg";
    auto im =
        vips::VImage::black(1027, 683, vips::VImage::option()->set("bands", 3))
            .new_from_image({200, 70, 25});
    const auto icc = QColorSpace(QColorSpace::AdobeRgb).iccProfile();
    vips_image_set_blob_copy(im.get_image(), VIPS_META_ICC_NAME,
                             icc.constData(), icc.size());
    im.set(VIPS_META_ORIENTATION, 6);
    im.jpegsave(path.toUtf8().constData());
    // libvips without libexif (OpenBSD package) cannot write the orientation
    // tag: then the fixture is upright and so is its thumbnail.
    QFile saved(path);
    check(saved.open(QIODevice::ReadOnly), "fixture readable");
    const auto bytes = saved.readAll();
    const int stored = exifOrientation(
        vips::VImage::new_from_buffer(bytes.constData(), size_t(bytes.size()), ""));
    auto token = std::make_shared<std::atomic_bool>(false);
    qputenv("PRISM_JPEG_BACKEND", "cpu");
    const auto cpu = decodeThumbnail(path, 512, token);
    const bool badAbi = qEnvironmentVariableIsSet("PRISM_FAKE_NVJPEG_BAD_ABI");
    const bool slow = qEnvironmentVariableIsSet("PRISM_FAKE_NVJPEG_SLOW_INIT");
    if (!slow && !badAbi)
      photographs(dir.path());
    if (slow) {
      std::thread init([] { NvjpegBackend::available(); });
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      QElapsedTimer timer;
      timer.start();
      NvjpegBackend::diagnostic();
      NvjpegBackend::trim();
      const auto elapsed = timer.elapsed();
      init.join();
      check(elapsed < 100,
            "diagnostics blocked GUI during CUDA initialization");
    }
    qputenv("PRISM_JPEG_BACKEND", "nvjpeg");
    if (badAbi) {
      bool rejected = false;
      try {
        decodeThumbnail(path, 512, token);
      } catch (const std::exception &) {
        rejected = true;
      }
      check(rejected && NvjpegBackend::decoded() == 0,
            "invalid module ABI accepted");
    } else {
      const auto decoded = decodeThumbnail(path, 512, token);
      check(decoded.size() == cpu.size() &&
                (stored < 5 || decoded.height() == 512),
            "EXIF orientation lost");
      const auto a = cpu.pixelColor(30, 30), b = decoded.pixelColor(30, 30);
      check(std::abs(a.red() - b.red()) <= 3 &&
                std::abs(a.green() - b.green()) <= 3 &&
                std::abs(a.blue() - b.blue()) <= 3,
            "ICC profile or RGBA conversion lost");
      check(NvjpegBackend::decoded() == 1, "successful module not counted");
      const auto plain = dir.path() + "/plain.jpg";
      (vips::VImage::black(800, 600, vips::VImage::option()->set("bands", 3)) +
       std::vector<double>{200, 70, 25})
          .jpegsave(plain.toUtf8().constData());
      QFile file(plain);
      check(file.open(QIODevice::ReadOnly), "fixture readable");
      const auto jpeg = file.readAll();
      rgbFiles(dir.path(), jpeg);
    }
    const auto before = NvjpegBackend::fallbacks();
    qputenv("PRISM_FAKE_NVJPEG_FAIL", "1");
    qputenv("PRISM_JPEG_BACKEND", "auto");
    const auto fallback = decodeThumbnail(path, 512, token);
    check(fallback == cpu && NvjpegBackend::fallbacks() == before + 1,
          "failed module did not fall back safely");
    qputenv("PRISM_JPEG_BACKEND", "nvjpeg");
    bool failed = false;
    try {
      decodeThumbnail(path, 512, token);
    } catch (const std::exception &) {
      failed = true;
    }
    check(failed, "strict mode hid decode failure");
    token->store(true);
    failed = false;
    try {
      decodeThumbnail(path, 512, token);
    } catch (const std::exception &) {
      failed = true;
    }
    check(failed, "cancelled worker was not stopped");
    NvjpegBackend::shutdown();
    NvjpegBackend::shutdown();
    check(!NvjpegBackend::available(), "vendor context restarted after terminal cleanup");
    std::cout << "PASS: test-double ABI, ICC, EXIF, Unicode, strict error, "
                 "auto fallback, cancellation (NO GPU validation)\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    result = 1;
  }
  vips_shutdown();
  return result;
}

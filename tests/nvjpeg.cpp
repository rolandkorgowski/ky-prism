#include "document.h"
#include "jpeg_pieces.h"
#include "nvjpeg_backend.h"
#include "pixel_simd.h"
#include "thumbnail_cache.h"
#include <QColorSpace>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QtConcurrent>
#include <cmath>
#include <cstdio> // jpeglib.h needs it
#include <cstdlib>
#include <iostream>
#include <jpeglib.h>
#include <random>
static void check(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
using Token = std::shared_ptr<std::atomic_bool>;
// A photo opened as the window does it, and parts of it at every size.
struct Shown {
  QSize size;
  QList<QImage> parts;
};
static Shown show(const QString &path, const char *mode,
                  const Token &token = std::make_shared<std::atomic_bool>(),
                  int edge = 1024, QSize viewport = {640, 480}) {
  qputenv("PRISM_JPEG_BACKEND", mode);
  Document::clearSharedPreviews();
  Document document;
  const auto info = document.open(path, {}, token, [](const Info &) {}, edge,
                                  viewport);
  Shown result{info.size, {info.preview}};
  for (int level = 0; level < 3; ++level)
    for (int y = 0; y < 2; ++y)
      for (int x = 0; x < 2; ++x)
        if ((x << level) * 512 < info.size.width() &&
            (y << level) * 512 < info.size.height())
          result.parts.append(document.tile(level, x, y).image);
  return result;
}
// Average difference in steps of 8-bit colour; -1 when something else differs.
static double difference(const Shown &a, const Shown &b) {
  if (a.size != b.size || a.parts.size() != b.parts.size())
    return -1;
  double sum = 0, samples = 0;
  for (int i = 0; i < a.parts.size(); ++i) {
    const auto &p = a.parts.at(i), &q = b.parts.at(i);
    if (p.isNull() || p.size() != q.size() || p.format() != q.format() ||
        p.format() != QImage::Format_RGBA64)
      return -1;
    for (int y = 0; y < p.height(); ++y) {
      const auto s = reinterpret_cast<const quint16 *>(p.constScanLine(y)),
                 t = reinterpret_cast<const quint16 *>(q.constScanLine(y));
      for (int x = 0; x < p.width() * 4; ++x)
        sum += std::abs(int(s[x]) - int(t[x])) / 257.0;
    }
    samples += double(p.width()) * p.height() * 3;
  }
  return sum / samples;
}
// The largest average difference of one row of the previews. The card reduces
// a large photo in bands; a seam between them would be a single bad row.
static double worstRow(const Shown &a, const Shown &b) {
  const auto &p = a.parts.first(), &q = b.parts.first();
  check(p.size() == q.size(), "previews of different sizes");
  double worst = 0;
  for (int y = 0; y < p.height(); ++y)
    worst = std::max(worst, difference({{}, {p.copy(0, y, p.width(), 1)}},
                                       {{}, {q.copy(0, y, q.width(), 1)}}));
  return worst;
}
// The same picture with a restart marker after every row of blocks, as many
// cameras write it: not one coefficient changes.
static QByteArray withMarkers(const QByteArray &jpeg) {
  jpeg_decompress_struct in{};
  jpeg_compress_struct out{};
  jpeg_error_mgr errors{};
  in.err = out.err = jpeg_std_error(&errors);
  jpeg_create_decompress(&in);
  jpeg_create_compress(&out);
  jpeg_mem_src(&in, reinterpret_cast<const unsigned char *>(jpeg.constData()),
               static_cast<unsigned long>(jpeg.size()));
  jpeg_read_header(&in, TRUE);
  unsigned char *data = nullptr;
  unsigned long size = 0;
  jpeg_mem_dest(&out, &data, &size);
  auto *coefficients = jpeg_read_coefficients(&in);
  jpeg_copy_critical_parameters(&in, &out);
  out.restart_in_rows = 1;
  jpeg_write_coefficients(&out, coefficients);
  jpeg_finish_compress(&out);
  jpeg_finish_decompress(&in);
  jpeg_destroy_compress(&out);
  jpeg_destroy_decompress(&in);
  QByteArray result(reinterpret_cast<const char *>(data), qsizetype(size));
  std::free(data);
  return result;
}
// Whole photographs for the screen: the card against the processor.
static QJsonObject photographs(const QString &directory) {
  using vips::VImage;
  QJsonObject report;
  // Smooth waves: sharp coloured edges would measure how the two decoders
  // spread the halved colour resolution instead. Even sizes: at half size the
  // processor drops the last odd column and stretches the rest.
  auto waves = [](int width, int height) {
    auto xyz = VImage::xyz(width, height);
    auto wave = [&](double u, double v, double phase) {
      return ((xyz[0] * u + xyz[1] * v + phase).sin() * 100 + 128)
          .cast(VIPS_FORMAT_UCHAR);
    };
    return wave(1.1, .4, 0)
        .bandjoin(wave(-.3, 1.7, 40))
        .bandjoin(wave(.7, .9, 90))
        .copy(VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB))
        .copy_memory();
  };
  auto picture = waves(2032, 1336);
  auto save = [&](const char *name, VImage image, bool progressive = false) {
    const auto path = directory + "/" + name;
    image.jpegsave(path.toUtf8().constData(),
                   VImage::option()->set("Q", 95)->set("interlace", progressive));
    return path;
  };
  auto profiled = picture.copy();
  const auto adobe = QColorSpace(QColorSpace::AdobeRgb).iccProfile();
  vips_image_set_blob_copy(profiled.get_image(), VIPS_META_ICC_NAME,
                           adobe.constData(), size_t(adobe.size()));
  auto turned = profiled.copy();
  turned.set(VIPS_META_ORIENTATION, 6);
  const auto plain = save("photo.jpg", picture);
  auto whole = NvjpegBackend::photos();
  for (const auto &path :
       {plain, save("photo-icc.jpg", profiled), save("photo-turned.jpg", turned),
        save("photo-progressive.jpg", picture, true)}) {
    const auto expected = show(path, "cpu"), card = show(path, "nvjpeg");
    check(NvjpegBackend::photos() == ++whole, "photo silently used the CPU");
    const double off = difference(expected, card);
    report[QFileInfo(path).fileName()] = off;
    check(off >= 0 && off < 1, "photo from the card differs");
  }
  // A ready preview is shown at once; the card starts with the first finer
  // part, and only once.
  {
    qputenv("PRISM_JPEG_BACKEND", "nvjpeg");
    Document document;
    int early = 0;
    const auto token = std::make_shared<std::atomic_bool>(false);
    const auto path = directory + "/photo-progressive.jpg"; // opened last
    document.open(path, {}, token, [&](const Info &) { ++early; }, 1024,
                  {640, 480});
    document.tile(2, 0, 0);
    document.tile(1, 0, 0);
    check(early == 1 && NvjpegBackend::photos() == whole,
          "ready preview waited for the card");
    const auto part = document.tile(0, 1, 1).image;
    document.tile(0, 0, 1);
    check(NvjpegBackend::photos() == ++whole, "card not used for a finer part");
    check(part == show(path, "nvjpeg").parts.at(4),
          "photo differs when decoded later");
    ++whole;
  }
  // Cut at its restart markers and decoded by several threads, a photo has
  // exactly the pixels it has when the card takes it in one go.
  for (const int quality : {95, 80}) { // full and halved colour resolution
    const auto path = directory + "/whole.jpg", cut = directory + "/pieces.jpg";
    picture.crop(0, 0, 2027, 1331)
        .jpegsave(path.toUtf8().constData(),
                  VImage::option()->set("Q", quality));
    QFile in(path), out(cut);
    check(in.open(QIODevice::ReadOnly) && out.open(QIODevice::WriteOnly),
          "marked fixture");
    auto marked = withMarkers(in.readAll());
    check(!JpegPieces(reinterpret_cast<const uchar *>(marked.constData()),
                      size_t(marked.size()), 2027, 1331, 16)
               .empty(),
          "photo with markers cannot be cut");
    out.write(marked);
    out.close();
    check(show(path, "nvjpeg").parts == show(cut, "nvjpeg").parts,
          "photo differs when it is decoded in pieces");
    check(NvjpegBackend::photos() == (whole += 2),
          "photo in pieces silently used the CPU");
    // Damaged: whatever the card says, the photo ends as without a card.
    std::minstd_rand chance(9);
    for (int n = 0; n < 12; ++n) {
      auto bytes = marked;
      for (int k = 0; k < 3; ++k)
        bytes[qsizetype(chance() % unsigned(bytes.size() - 700)) + 700] =
            char(chance() & 0xff);
      if (n % 4 == 3)
        bytes.truncate(bytes.size() / 2);
      QFile file(cut);
      check(file.open(QIODevice::WriteOnly) && file.write(bytes) > 0,
            "damaged fixture");
      file.close();
      try {
        show(cut, "nvjpeg");
      } catch (const std::exception &) {
        vips_error_clear();
      }
    }
    whole = NvjpegBackend::photos();
    check(show(path, "nvjpeg").parts.size() > 4 &&
              NvjpegBackend::photos() == ++whole,
          "card gave up after damaged photos");
  }
  // Left to the processor: grey, and what the card has no room for.
  const auto grey = save("photo-grey.jpg", picture.extract_band(1));
  check(difference(show(grey, "cpu"), show(grey, "nvjpeg")) == 0 &&
            NvjpegBackend::photos() == whole,
        "grey photo not left to the processor");
  const auto large = save("photo-large.jpg", waves(5200, 4000));
  bool limited = false;
  const int budget = qEnvironmentVariableIntValue("PRISM_CUDA_MEMORY_MIB", &limited);
  const quint64 one = limited && budget < 300 ? 0 : 1;
  // The usual mode takes photos of 20 Mpx and more, when RAM is plentiful.
  auto memory = [&](const char *free) {
    const auto path = directory + "/meminfo";
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) &&
              file.write(QByteArray("MemTotal: 32000000 kB\nMemAvailable: ") +
                         free + " kB\n") > 0,
          "meminfo fixture");
    file.close();
    qputenv("PRISM_MEMINFO", path.toUtf8());
  };
  memory("20000000");
  const QSize screen(2600, 2000); // reduced to half, in two bands
  const auto expected = show(large, "cpu", std::make_shared<std::atomic_bool>(),
                             2048, screen),
             bands = show(large, "auto", std::make_shared<std::atomic_bool>(),
                          2048, screen);
  const double off = difference(expected, bands), row = worstRow(expected, bands);
  report["photo-large.jpg"] = off;
  report["worst_row"] = row;
  check(NvjpegBackend::photos() == (whole += one), "large photo: wrong decoder");
  check(off >= 0 && off < 1 && row < 1.5, "large photo from the card differs");
  show(plain, "auto");
  check(NvjpegBackend::photos() == whole, "small photo went to the card");
  memory("900000");
  check(difference(expected, show(large, "auto",
                                  std::make_shared<std::atomic_bool>(), 2048,
                                  screen)) == 0 &&
            NvjpegBackend::photos() == whole,
        "photo went to the card without free memory");
  qunsetenv("PRISM_MEMINFO");
  // A damaged file ends as it does without a card.
  QFile file(plain);
  check(file.open(QIODevice::ReadOnly), "photo fixture");
  const auto bytes = file.readAll();
  QFile cut(directory + "/cut.jpg");
  check(cut.open(QIODevice::WriteOnly) &&
            cut.write(bytes.constData(), bytes.size() / 2) > 0,
        "truncated fixture");
  cut.close();
  QStringList messages;
  for (const auto *mode : {"cpu", "nvjpeg"})
    try {
      show(cut.fileName(), mode);
      messages.append("");
    } catch (const std::exception &e) {
      messages.append(QString::fromUtf8(e.what()).left(20));
      vips_error_clear();
    }
  check(messages.at(0) == messages.at(1) && NvjpegBackend::photos() == whole,
        "truncated photo ends differently");
  // Cancelling at any moment leaves the next photo in order.
  qputenv("PRISM_JPEG_BACKEND", "nvjpeg");
  for (int delay = 0; delay < 40; delay += 4) {
    const auto token = std::make_shared<std::atomic_bool>(false);
    auto stopping = QtConcurrent::run([token, delay] {
      QThread::msleep(delay);
      token->store(true);
    });
    try {
      show(one ? large : plain, "nvjpeg", token);
    } catch (const std::exception &) {
      vips_error_clear();
    }
    stopping.waitForFinished();
  }
  whole = NvjpegBackend::photos();
  check(difference(show(plain, "cpu"), show(plain, "nvjpeg")) < 1 &&
            NvjpegBackend::photos() == whole + 1,
        "cancelled photos disturbed the next one");
  return report;
}
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  const auto args = app.arguments();
  const bool required = args.contains("--require-nvjpeg");
  const bool cpuOnly = args.contains("--cpu");
  const bool compare = cpuOnly || !args.contains("--no-reference") ||
                       args.contains("--reference");
  const bool synthetic = argc < 2 || args.at(1).startsWith("--");
  if (VIPS_INIT(argv[0]))
    return 2;
  vips_concurrency_set(2);
  vips_cache_set_max(0);
  int result = 0;
  QJsonObject report{{"cpu_simd", PixelSimd::backend()},
                     {"synthetic", synthetic},
                     {"thumbnail_disk_cache_used", false},
                     {"os_cache_dropped", false}};
  report["cpu_reference_before_gpu"] = compare && !cpuOnly;
  try {
    QTemporaryDir tmp;
    QString directory = synthetic ? tmp.path() : args.at(1);
    if (synthetic) {
      auto image = vips::VImage::black(2003, 1337,
                                       vips::VImage::option()->set("bands", 3))
                       .new_from_image({200, 70, 25});
      const auto profile = QColorSpace(QColorSpace::SRgb).iccProfile();
      vips_image_set_blob_copy(image.get_image(), VIPS_META_ICC_NAME,
                               profile.constData(), profile.size());
      image.jpegsave((directory + "/flat.jpg").toUtf8().constData());
      image = image.copy();
      image.set(VIPS_META_ORIENTATION, 6);
      image.jpegsave((directory + "/rotated.jpg").toUtf8().constData());
      auto xyz = vips::VImage::xyz(2053, 1379);
      auto r = xyz[0] % 256, g = xyz[1] % 256, b = (xyz[0] + xyz[1]) % 256;
      auto gradient = r.bandjoin(g)
                          .bandjoin(b)
                          .cast(VIPS_FORMAT_UCHAR)
                          .copy(vips::VImage::option()->set(
                              "interpretation", VIPS_INTERPRETATION_sRGB));
      gradient.jpegsave((directory + "/gradient.jpg").toUtf8().constData());
      gradient.jpegsave((directory + "/progressive.jpg").toUtf8().constData(),
                        vips::VImage::option()->set("interlace", true));
    }
    const auto files = QDir(directory).entryInfoList(
        {"*.jpg", "*.jpeg", "*.JPG", "*.JPEG"}, QDir::Files, QDir::Name);
    check(!files.isEmpty(), "No JPEG files in directory");
    QElapsedTimer initialization;
    initialization.start();
    if (!cpuOnly && !NvjpegBackend::available()) {
      report["initialization_ms"] = initialization.elapsed();
      report["diagnostic"] = NvjpegBackend::diagnostic();
      report["gpu_decodes"] = 0;
      report["success"] = false;
      report["skipped_gpu"] = !required;
      std::cout << QJsonDocument(report).toJson().constData();
      vips_shutdown();
      return required ? 1 : 77;
    }
    report["initialization_ms"] = initialization.elapsed();
    QJsonArray entries;
    auto token = std::make_shared<std::atomic_bool>(false);
    double cpuTotal = 0, gpuTotal = 0;
    int gpuCount = 0;
    for (const auto &file : files) {
      QJsonObject row{{"file", file.fileName()},
                      {"bytes", double(file.size())}};
      qputenv("PRISM_JPEG_BACKEND", "cpu");
      QElapsedTimer timer;
      timer.start();
      QImage reference;
      if (compare) {
        reference = decodeThumbnail(file.absoluteFilePath(), 512, token);
        const auto cpuMs = timer.elapsed();
        cpuTotal += cpuMs;
        row["cpu_ms"] = cpuMs;
      }
      if (!cpuOnly) {
        qputenv("PRISM_JPEG_BACKEND", "nvjpeg");
        const auto before = NvjpegBackend::decoded();
        timer.restart();
        try {
          auto gpu = decodeThumbnail(file.absoluteFilePath(), 512, token);
          const auto elapsed = timer.elapsed();
          check(NvjpegBackend::decoded() == before + 1,
                "GPU test silently used CPU");
          row["nvjpeg_ms"] = elapsed;
          if (compare) {
            check(gpu.size() == reference.size(),
                  "nvJPEG geometry/EXIF mismatch");
            double sum = 0, squared = 0;
            for (int y = 0; y < gpu.height(); ++y)
              for (int x = 0; x < gpu.width(); ++x) {
                const auto a = gpu.pixelColor(x, y),
                           b = reference.pixelColor(x, y);
                for (auto d : {a.red() - b.red(), a.green() - b.green(),
                               a.blue() - b.blue()}) {
                  sum += std::abs(d);
                  squared += d * d;
                }
              }
            const auto samples = double(gpu.width()) * gpu.height() * 3;
            const auto mae = sum / samples, rmse = std::sqrt(squared / samples);
            row["nvjpeg_ms"] = elapsed;
            row["mae"] = mae;
            row["rmse"] = rmse;
            if (synthetic && file.fileName().contains("flat"))
              check(mae < 3, "nvJPEG flat color mismatch");
            if (synthetic)
              check(mae < 5 && rmse < 12, "nvJPEG quality regression");
          }
          gpuTotal += elapsed;
          ++gpuCount;
        } catch (const std::exception &e) {
          row["nvjpeg_error"] = QString::fromUtf8(e.what());
          if (NvjpegBackend::decoded() != before)
            throw;
          if (synthetic &&
              (!file.fileName().contains("progressive") ||
               !QString::fromUtf8(e.what()).contains("not supported")))
            throw;
          if (synthetic) {
            qputenv("PRISM_JPEG_BACKEND", "auto");
            check(decodeThumbnail(file.absoluteFilePath(), 512, token).size() ==
                      reference.size(),
                  "unsupported progressive fallback failed");
            row["cpu_fallback_verified"] = true;
          }
          if (required && !synthetic)
            result = 1;
        }
      }
      entries.append(row);
    }
    report["entries"] = entries;
    report["jpeg_count"] = files.size();
    report["cpu_total_ms"] = cpuTotal;
    report["nvjpeg_total_ms"] = gpuTotal;
    report["gpu_decodes"] = gpuCount;
    report["diagnostic"] = NvjpegBackend::diagnostic();
    if (required && gpuCount == 0)
      result = 1;
    if (synthetic && !cpuOnly) {
      qputenv("PRISM_JPEG_BACKEND", "nvjpeg");
      QThreadPool pool;
      pool.setMaxThreadCount(4);
      const auto before = NvjpegBackend::decoded();
      for (int round = 0; round < 3; ++round) {
        QList<QFuture<QImage>> futures;
        for (int i = 0; i < 8; ++i) {
          const auto name = directory + (i % 2 ? "/gradient.jpg" : "/flat.jpg");
          futures.append(QtConcurrent::run(&pool, [name, token] {
            return decodeThumbnail(name, 512, token);
          }));
        }
        for (auto &future : futures)
          check(!future.result().isNull(), "parallel nvJPEG decode failed");
      }
      check(NvjpegBackend::decoded() == before + 24,
            "parallel GPU work silently used CPU");
      report["parallel_gpu_jobs"] = 24;
      // Cancellation must propagate before touching a GPU or source pixels.
      token->store(true);
      bool cancelled = false;
      try {
        decodeThumbnail(files.first().absoluteFilePath(), 512, token);
      } catch (const std::exception &) {
        cancelled = true;
      }
      check(cancelled, "nvJPEG cancellation ignored");
      token->store(false);
      // Idle decoders give the card's memory back and start again on demand.
      const auto held = NvjpegBackend::trim();
      report["vram_after_trim"] = double(held);
      check(held == 0, "idle nvJPEG decoders keep graphics memory");
      check(!decodeThumbnail(directory + "/flat.jpg", 512, token).isNull() &&
                NvjpegBackend::decoded() == before + 25,
            "nvJPEG does not start again after giving its memory back");
      // Giving memory back while others decode must not disturb them.
      std::atomic_bool decoding{true};
      auto trimming = QtConcurrent::run([&decoding] {
        while (decoding)
          NvjpegBackend::trim();
      });
      QList<QFuture<QImage>> disturbed;
      for (int i = 0; i < 16; ++i)
        disturbed.append(QtConcurrent::run(&pool, [&directory, token] {
          return decodeThumbnail(directory + "/gradient.jpg", 512, token);
        }));
      bool intact = true;
      const auto expected =
          decodeThumbnail(directory + "/gradient.jpg", 512, token);
      for (auto &future : disturbed)
        intact &= future.result() == expected;
      decoding = false;
      trimming.waitForFinished();
      check(intact && NvjpegBackend::decoded() == before + 42,
            "giving memory back disturbed other decodes");
      report["photos"] = photographs(directory);
    }
  } catch (const std::exception &e) {
    report["error"] = QString::fromUtf8(e.what());
    result = 1;
  }
  report["success"] = result == 0;
  std::cout
      << QJsonDocument(report).toJson(QJsonDocument::Indented).constData();
  vips_shutdown();
  return result;
}

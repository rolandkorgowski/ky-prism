#include "raster_source.h"
#include "document.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QTemporaryDir>
#include <QtEndian>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
static void check(bool b, const char *m) {
  if (!b)
    throw std::runtime_error(m);
}
// Little-endian value `at` bytes into a file read whole; the test fails if
// it would reach past the end. Read through the non-const data(): GCC 16 at
// -O2 follows constData()'s fallback for an empty array (a 1-byte static)
// and reports an out-of-bounds read even after the size check.
template <class T> static T little(QByteArray &bytes, quint64 at) {
  check(at <= quint64(bytes.size()) && sizeof(T) <= quint64(bytes.size()) - at,
        "TIFF field inside the file");
  return qFromLittleEndian<T>(bytes.data() + at);
}
static QByteArray digest(QFile &f) {
  check(f.seek(0), "hash seek");
  QCryptographicHash h(QCryptographicHash::Sha256);
  check(h.addData(&f), "hash read");
  return h.result();
}
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (VIPS_INIT(argv[0]))
    return 2;
  vips_cache_set_max(0);
  int result = 0;
  try {
    QTemporaryDir tmp;
    auto token = std::make_shared<std::atomic_bool>(false);
    {
      // A cancelled source stops reading but still seeks: libheif aborts the
      // program when a seek inside the file fails.
      const auto name = tmp.path() + "/plain.bin";
      QFile file(name);
      check(file.open(QIODevice::WriteOnly) &&
                file.write(QByteArray(4096, 'x')) == 4096,
            "plain fixture");
      file.close();
      auto stop = std::make_shared<std::atomic_bool>(false);
      RasterSource source(name, stop);
      char bytes[16];
      check(vips_source_read(source.get(), bytes, sizeof bytes) > 0,
            "source reads before a cancellation");
      stop->store(true);
      check(vips_source_seek(source.get(), 2000, SEEK_SET) == 2000,
            "a cancelled source still seeks");
      check(vips_source_seek(source.get(), 5000, SEEK_SET) < 0,
            "no seek past the end");
      check(vips_source_read(source.get(), bytes, sizeof bytes) < 0,
            "a cancelled source stops reading");
      vips_error_clear();
    }
    {
      // Cancelled before it starts: the disk is not asked at all. A FIFO
      // without a writer, as a disk that does not answer, would wait for ever.
      const auto name = tmp.path() + "/disk";
      check(::mkfifo(QFile::encodeName(name).constData(), 0600) == 0, "FIFO");
      bool stopped = false;
      try {
        RasterSource source(name, std::make_shared<std::atomic_bool>(true));
      } catch (const std::exception &) {
        stopped = true;
      }
      check(stopped, "a cancelled source opened its file");
    }
    {
      // HEIC/AVIF ("ftyp"): libheif aborts the program on some failed reads,
      // so once open the source never fails, whatever happens to the work
      // or to the file. Reading it in is where a failure shows.
      const auto name = tmp.path() + "/photo.heic";
      QByteArray bytes("\0\0\0\x18" "ftypheic", 12);
      for (int i = 0; bytes.size() < 3000000; ++i)
        bytes.append(char(i * 7));
      QFile file(name);
      check(file.open(QIODevice::WriteOnly) &&
                file.write(bytes) == bytes.size(),
            "ftyp fixture");
      file.close();
      auto stop = std::make_shared<std::atomic_bool>(false);
      RasterSource source(name, stop);
      stop->store(true);
      check(QFile::resize(name, 0), "file cut short after opening");
      QByteArray got(bytes.size(), 0);
      qint64 done = 0;
      while (done < got.size()) {
        const auto n = vips_source_read(source.get(), got.data() + done,
                                        size_t(got.size() - done));
        if (n <= 0)
          break;
        done += n;
      }
      check(done == bytes.size() && got == bytes,
            "a cancelled HEIC source still reads every byte");
      check(vips_source_seek(source.get(), 2999999, SEEK_SET) == 2999999,
            "a cancelled HEIC source still seeks");
      check(file.open(QIODevice::WriteOnly) &&
                file.write(bytes) == bytes.size(),
            "ftyp fixture again");
      file.close();
      bool refused = false;
      try {
        RasterSource cancelledSource(name, stop);
      } catch (const std::runtime_error &) {
        refused = true;
      }
      check(refused, "a cancelled HEIC is not read in");
    }
    for (bool wide : {false, true}) {
      auto name = tmp.path() + (wide ? "/big.tif" : "/classic.fff");
      auto image =
          vips::VImage::black(80, 40, vips::VImage::option()->set("bands", 3))
              .new_from_image({220, 80, 30})
              .copy(vips::VImage::option()->set("interpretation",
                                                VIPS_INTERPRETATION_sRGB));
      // 16-bit fixture; with lcms2 it also carries an embedded sRGB profile.
      auto sixteen =
          vips_icc_present()
              ? image.icc_transform("srgb", vips::VImage::option()
                                                ->set("input_profile", "srgb")
                                                ->set("depth", 16))
              : (image.cast(VIPS_FORMAT_USHORT) * 257.0)
                    .cast(VIPS_FORMAT_USHORT)
                    .copy(vips::VImage::option()->set(
                        "interpretation", VIPS_INTERPRETATION_RGB16));
      sixteen
          .tiffsave(name.toUtf8().constData(),
                    vips::VImage::option()->set("bigtiff", wide));
      QFile f(name);
      check(f.open(QIODevice::ReadWrite), "fixture open");
      auto bytes = f.readAll();
      check(bytes.startsWith("II"), "native TIFF endian");
      const quint64 ifd = wide ? little<quint64>(bytes, 8) : little<quint32>(bytes, 4);
      const quint64 count = wide ? little<quint64>(bytes, ifd) : little<quint16>(bytes, ifd);
      int countBytes = wide ? 8 : 2, entryBytes = wide ? 20 : 12,
          nextBytes = wide ? 8 : 4;
      check(count < 1000 && ifd + countBytes + count * entryBytes <= quint64(bytes.size()),
            "TIFF directory inside the file");
      auto newOffset = quint64(bytes.size());
      QByteArray table(countBytes + (count + 1) * entryBytes + nextBytes, 0);
      if (wide)
        qToLittleEndian<quint64>(count + 1, table.data());
      else
        qToLittleEndian<quint16>(quint16(count + 1), table.data());
      memcpy(table.data() + countBytes, bytes.constData() + ifd + countBytes,
             size_t(count * entryBytes));
      auto e = table.data() + countBytes + count * entryBytes;
      qToLittleEndian<quint16>(37724, e);
      qToLittleEndian<quint16>(7, e + 2);
      quint64 payloadOffset = newOffset + table.size(),
              payloadSize = 64 * 1024 * 1024;
      if (wide) {
        qToLittleEndian<quint64>(payloadSize, e + 4);
        qToLittleEndian<quint64>(payloadOffset, e + 12);
        qToLittleEndian<quint64>(newOffset, bytes.data() + 8);
      } else {
        qToLittleEndian<quint32>(payloadSize, e + 4);
        qToLittleEndian<quint32>(payloadOffset, e + 8);
        qToLittleEndian<quint32>(newOffset, bytes.data() + 4);
      }
      check(f.seek(0) && f.write(bytes) == bytes.size() &&
                f.write(table) == table.size() &&
                f.resize(qint64(payloadOffset + payloadSize)),
            "sparse layer fixture");
      auto before = digest(f);
      {
        RasterSource source(name, token);
        check(source.skippedLayers && source.renderedTiff,
              "layer filter and RGB detection");
      }
      Document doc;
      auto info = doc.open(name, {}, token);
      // Without lcms2 the fixture has no profile to preserve.
      check(info.size == QSize(80, 40) &&
                (!vips_icc_present() || info.text.contains("profil osadzony")) &&
                info.text.contains("warstw Photoshop"),
            "TIFF/renamed FFF metadata preservation");
      auto p = doc.tile(0, 0, 0).image.pixelColor(0, 0);
      check(std::abs(p.red() - 220) <= 1 && std::abs(p.green() - 80) <= 1,
            "flattened pixel and ICC fidelity");
      check(digest(f) == before, "original TIFF was modified");
      // Invalid byte range in the ignored tag must be rejected, not trusted.
      f.seek(qint64(newOffset + countBytes + count * entryBytes +
                    (wide ? 12 : 8)));
      QByteArray invalid(wide ? 8 : 4, char(0xff));
      f.write(invalid);
      f.flush();
      bool refused = false;
      try {
        RasterSource bad(name, token);
      } catch (const std::exception &) {
        refused = true;
      }
      check(refused, "invalid layer range");
    }
    // A reduced RGB IFD inside an unsupported RAW must never masquerade as
    // the full-resolution original. Thumbnails may use it, the photo view may
    // not.
    auto reducedName = tmp.path() + "/reduced.fff";
    vips::VImage::black(80, 40, vips::VImage::option()->set("bands", 3))
        .copy(vips::VImage::option()->set("interpretation",
                                          VIPS_INTERPRETATION_sRGB))
        .tiffsave(reducedName.toUtf8().constData());
    {
      QFile f(reducedName);
      check(f.open(QIODevice::ReadWrite), "reduced fixture");
      auto bytes = f.readAll();
      if (bytes.size() < 8)
        throw std::runtime_error("short fixture header");
      auto offset = qFromLittleEndian<quint32>(bytes.data() + 4);
      auto n = qFromLittleEndian<quint16>(bytes.data() + offset);
      QByteArray entries;
      for (int i = 0; i < n; ++i) {
        auto e = bytes.data() + offset + 2 + i * 12;
        if (qFromLittleEndian<quint16>(e) != 254)
          entries.append(e, 12);
      }
      QByteArray entry(12, 0);
      qToLittleEndian<quint16>(254, entry.data());
      qToLittleEndian<quint16>(4, entry.data() + 2);
      qToLittleEndian<quint32>(1, entry.data() + 4);
      qToLittleEndian<quint32>(1, entry.data() + 8);
      QByteArray table(2, 0);
      qToLittleEndian<quint16>(quint16(entries.size() / 12 + 1), table.data());
      table += entry + entries + QByteArray(4, 0);
      auto newOffset = bytes.size();
      qToLittleEndian<quint32>(quint32(newOffset), bytes.data() + 4);
      check(f.seek(0) && f.write(bytes) == bytes.size() &&
                f.write(table) == table.size(),
            "reduced root IFD");
    }
    {
      RasterSource input(reducedName, token);
      check(!input.renderedTiff && input.rgbPreview,
            "reduced RAW preview confused with full TIFF");
      Document d;
      bool rejected = false;
      try {
        d.open(reducedName, {}, token);
      } catch (const std::exception &e) {
        rejected = QString::fromUtf8(e.what()).contains("pomniejszony podgląd");
      }
      check(rejected, "unsupported RAW displayed thumbnail as original");
    }
    // Big-endian classic and BigTIFF metadata, no decoder allocation needed.
    for (bool wide : {false, true}) {
      QByteArray bytes(wide ? 72 : 38, 0);
      bytes[0] = 'M';
      bytes[1] = 'M';
      qToBigEndian<quint16>(wide ? 43 : 42, bytes.data() + 2);
      quint64 start = wide ? 16 : 8;
      if (wide) {
        qToBigEndian<quint16>(8, bytes.data() + 4);
        qToBigEndian<quint64>(start, bytes.data() + 8);
        qToBigEndian<quint64>(2, bytes.data() + 16);
      } else {
        qToBigEndian<quint32>(start, bytes.data() + 4);
        qToBigEndian<quint16>(2, bytes.data() + 8);
      }
      int countBytes = wide ? 8 : 2, entryBytes = wide ? 20 : 12;
      for (int i = 0; i < 2; ++i) {
        auto e = bytes.data() + start + countBytes + i * entryBytes;
        qToBigEndian<quint16>(i ? 277 : 262, e);
        qToBigEndian<quint16>(3, e + 2);
        if (wide)
          qToBigEndian<quint64>(1, e + 4);
        else
          qToBigEndian<quint32>(1, e + 4);
        qToBigEndian<quint16>(i ? 3 : 2, e + (wide ? 12 : 8));
      }
      auto name = tmp.path() + QString("/be-%1.tif").arg(wide);
      QFile f(name);
      check(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size(),
            "big-endian fixture");
      f.close();
      RasterSource input(name);
      check(input.renderedTiff && !input.skippedLayers,
            "big-endian inline metadata");
    }
    std::cout
        << "PASS: classic/BigTIFF/endian, sparse 64 MiB private layers, "
           "ICC/pixel preservation, immutable originals, invalid offsets\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    result = 1;
  }
  Document::clearSharedPreviews();
  vips_shutdown();
  return result;
}

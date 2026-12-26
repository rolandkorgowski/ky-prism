#include "turned_copy.h"
#include "document.h"
#include "exif_orientation.h"
#include "jpeg_file.h"
#include "jpeg_pieces.h"
#include "media_types.h"
#include "photo_turn.h"
#include "raster_source.h"
#include <QFile>
#include <QRegularExpression>
#include <QSet>
#include <QSize>
#include <QtEndian>
#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vips/vips8>
using vips::VImage;

namespace {
[[noreturn]] void fail(const QString &s) {
  throw std::runtime_error(s.toStdString());
}
constexpr char exifName[] = "Exif\0"; // six bytes with the closing zero
constexpr char xmpName[] = "http://ns.adobe.com/xap/1.0/"; // with its zero
const QString damaged =
    "Pole orientacji w pliku jest uszkodzone. Zapisz kopię jako .png lub .tif.";

bool jpegName(const QString &path) {
  const auto ext = MediaTypes::suffix(path);
  return ext == "jpg" || ext == "jpeg";
}
bool tiffName(const QString &path) {
  const auto ext = MediaTypes::suffix(path);
  return ext == "tif" || ext == "tiff";
}
bool rawName(const QString &path) {
  static const QSet<QString> pictures{"jpg",  "jpeg", "tif", "tiff", "png",
                                      "webp", "heic", "heif", "hif",  "avif"};
  const auto ext = MediaTypes::suffix(path);
  return MediaTypes::photos().contains(ext) && !pictures.contains(ext);
}

// The place of the digit when XMP names the orientation, exactly once. EXIF
// counts more, but Adobe's programs read this one too.
std::optional<qsizetype> xmpOrientation(const QByteArray &xmp) {
  static const QRegularExpression rule(
      "tiff:Orientation(?:\\s*=\\s*[\"']|>\\s*)([1-8])\\s*[\"'<]");
  auto all = rule.globalMatch(QString::fromLatin1(xmp));
  if (!all.hasNext())
    return {};
  const auto only = all.next();
  if (all.hasNext())
    return {};
  return only.capturedStart(1); // Latin-1: a character is a byte
}

// A TIFF structure: numbers in its own byte order, 32 or 64 bits wide.
struct Tiff {
  bool little = true, wide = false;
  qint64 directory = 0; // where the first directory is
  int countBytes() const { return wide ? 8 : 2; }
  int entryBytes() const { return wide ? 20 : 12; }
  int offsetBytes() const { return wide ? 8 : 4; }
  quint16 u16(const char *p) const {
    return little ? qFromLittleEndian<quint16>(p) : qFromBigEndian<quint16>(p);
  }
  quint64 offset(const char *p) const { // also the count in an entry
    if (wide)
      return little ? qFromLittleEndian<quint64>(p)
                    : qFromBigEndian<quint64>(p);
    return little ? qFromLittleEndian<quint32>(p) : qFromBigEndian<quint32>(p);
  }
  template <class T> QByteArray bytes(T value) const {
    QByteArray result(sizeof(T), 0);
    if (little)
      qToLittleEndian<T>(value, result.data());
    else
      qToBigEndian<T>(value, result.data());
    return result;
  }
  QByteArray offsetOf(qint64 value) const {
    return wide ? bytes<quint64>(quint64(value))
                : bytes<quint32>(quint32(value));
  }
  QByteArray countOf(qint64 value) const {
    return wide ? bytes<quint64>(quint64(value))
                : bytes<quint16>(quint16(value));
  }
};
Tiff tiffHeader(const TurnedCopy::Reader &read, qint64 size) {
  if (size < 8)
    fail(damaged);
  const auto head = read(0, 8);
  Tiff tiff;
  tiff.little = head.startsWith("II");
  if (!tiff.little && !head.startsWith("MM"))
    fail(damaged);
  const auto magic = tiff.u16(head.constData() + 2);
  tiff.wide = magic == 43;
  if (magic != 42 && magic != 43)
    fail(damaged);
  quint64 at;
  if (tiff.wide) {
    if (size < 16 || tiff.u16(head.constData() + 4) != 8 ||
        tiff.u16(head.constData() + 6) != 0)
      fail(damaged);
    at = tiff.offset(read(8, 8).constData());
  } else
    at = tiff.offset(head.constData() + 4);
  if (at < 8 || at > quint64(size) || quint64(size) - at < quint64(tiff.countBytes()))
    fail(damaged);
  tiff.directory = qint64(at);
  return tiff;
}
// The first directory: its entries and where the next one is, in one piece.
struct Directory {
  qint64 count = 0;
  QByteArray entries, next;
};
Directory firstDirectory(const Tiff &tiff, const TurnedCopy::Reader &read,
                         qint64 size) {
  const auto counted = read(tiff.directory, tiff.countBytes());
  const quint64 count = tiff.wide ? tiff.offset(counted.constData())
                                  : tiff.u16(counted.constData());
  const qint64 begin = tiff.directory + tiff.countBytes();
  if (count > 4096 ||
      qint64(count) * tiff.entryBytes() + tiff.offsetBytes() > size - begin)
    fail(damaged);
  Directory result;
  result.count = qint64(count);
  result.entries = read(begin, result.count * tiff.entryBytes());
  result.next = read(begin + result.count * tiff.entryBytes(),
                     tiff.offsetBytes());
  return result;
}
// The bytes of an EXIF block with this orientation. `alone`: without the
// thumbnail that may follow, for a picture turned itself.
QByteArray turnedExif(const QByteArray &exif, int orientation, bool alone) {
  const int prefix = exif.startsWith(QByteArray(exifName, 6)) ? 6 : 0;
  QByteArray tiff = exif.mid(prefix);
  const TurnedCopy::Reader read = [&tiff](qint64 at, qint64 count) {
    if (at < 0 || count < 0 || at > tiff.size() || count > tiff.size() - at)
      fail(damaged);
    return tiff.mid(at, count);
  };
  auto changes = TurnedCopy::tiffOrientation(read, tiff.size(), orientation);
  for (auto it = changes.crbegin(); it != changes.crend(); ++it)
    tiff.replace(it->at, it->removed, it->added);
  if (alone) {
    const auto header = tiffHeader(read, tiff.size());
    const auto first = firstDirectory(header, read, tiff.size());
    tiff.replace(header.directory + header.countBytes() + first.entries.size(),
                 header.offsetBytes(), header.offsetOf(0));
  }
  return exif.left(prefix) + tiff;
}

// The body of a JPEG segment behind its length.
QByteArray sized(const QByteArray &body) {
  if (body.size() > 65533)
    fail("Dane EXIF są za duże, aby dopisać obrót. Zapisz kopię jako .png lub "
         ".tif.");
  QByteArray length(2, 0);
  qToBigEndian<quint16>(quint16(body.size() + 2), length.data());
  return length + body;
}

// Size and orientation of a file, as the viewer reads them.
struct Look {
  QSize size;
  int orientation = 1;
  bool jpeg = false, tiff = false, heif = false;
};
VImage load(const QString &path, Look &look,
            const std::shared_ptr<std::atomic_bool> &token) {
  RasterSource raster(path, token);
  const char *loader = vips_foreign_find_load_source(raster.get());
  if (!supportedLoader(loader))
    fail(unsupportedFormat(MediaTypes::suffix(path), loader));
  VipsImage *opened = nullptr;
  if (vips_call(loader, raster.get(), &opened, "access", VIPS_ACCESS_RANDOM,
                "fail_on", VIPS_FAIL_ON_ERROR, nullptr))
    throw vips::VError();
  VImage image(opened);
  look.jpeg = std::strstr(loader, "LoadJpeg");
  look.tiff = std::strstr(loader, "LoadTiff");
  look.heif = heifLoader(loader);
  look.size = {image.width(), image.height()};
  look.orientation = look.heif ? 1 : exifOrientation(image);
  return image;
}
Look lookAt(const QString &path,
            const std::shared_ptr<std::atomic_bool> &token) {
  Look look;
  (void)load(path, look, token);
  return look;
}

TurnedCopy::Kind keepBytes(const QString &source, const QString &target,
                           int quarters, bool jpeg,
                           const std::shared_ptr<std::atomic_bool> &token,
                           const Progress &progress) {
  Look before;
  int wanted = 1;
  FileOps::copyChanged(
      source, target,
      [&](QFile &input) {
        // Looked up while the copy already watches the source for changes.
        before = lookAt(source, token);
        wanted = PhotoTurn::orientation(before.orientation, quarters);
        if (jpeg)
          return TurnedCopy::jpegOrientation(JpegFile::beginning(input),
                                             wanted);
        return TurnedCopy::tiffOrientation(
            [&input](qint64 at, qint64 count) {
              const auto bytes =
                  input.seek(at) ? input.read(count) : QByteArray();
              if (bytes.size() != count)
                fail(damaged);
              return bytes;
            },
            input.size(), wanted);
      },
      [&](const QString &copy) {
        const Look after = lookAt(copy, token);
        if (after.orientation != wanted || after.size != before.size)
          fail(damaged);
      },
      token, progress);
  return TurnedCopy::Kind::Orientation;
}

// Metadata for pixels that are upright themselves.
void settle(VImage &image) {
  image = image.copy(); // its own metadata, not those of a shared image
  auto blob = [&image](const char *name) {
    const void *data = nullptr;
    size_t length = 0;
    if (!image.get_typeof(name) ||
        vips_image_get_blob(image.get_image(), name, &data, &length)) {
      vips_error_clear();
      return QByteArray();
    }
    return QByteArray(static_cast<const char *>(data), qsizetype(length));
  };
  const auto exif = blob(VIPS_META_EXIF_NAME);
  const auto xmp = blob(VIPS_META_XMP_NAME);
  if (!exif.isEmpty()) {
    QByteArray upright;
    try {
      upright = turnedExif(exif, 1, true);
    } catch (const std::exception &) {
      // Unreadable notes about an orientation could turn the photo again.
    }
    image.remove(VIPS_META_EXIF_NAME);
    if (!upright.isEmpty())
      vips_image_set_blob_copy(image.get_image(), VIPS_META_EXIF_NAME,
                               upright.constData(), size_t(upright.size()));
  }
  if (xmp.contains("tiff:Orientation")) {
    image.remove(VIPS_META_XMP_NAME);
    if (const auto digit = xmpOrientation(xmp)) {
      QByteArray upright = xmp;
      upright[*digit] = '1';
      vips_image_set_blob_copy(image.get_image(), VIPS_META_XMP_NAME,
                               upright.constData(), size_t(upright.size()));
    }
  }
  vips_autorot_remove_angle(image.get_image());
  // The camera's own small picture is not turned: without it every program
  // makes one from the pixels.
  if (image.get_typeof("jpeg-thumbnail-data"))
    image.remove("jpeg-thumbnail-data");
}
TurnedCopy::Kind drawPixels(const QString &source, const QString &target,
                            int quarters, bool raw,
                            const std::shared_ptr<std::atomic_bool> &token) {
  FileOps::create(
      source, target,
      [&](const QString &temporary) {
        VImage image;
        Document document; // of a RAW photo; it must outlive the writing
        if (raw) {
          document.open(source, {}, token, {}, 256);
          image = document.photograph().copy();
          if (!image.get_typeof(VIPS_META_ICC_NAME)) {
            // Developed to sRGB: say so.
            VipsBlob *profile = VImage::profile_load("srgb");
            size_t length = 0;
            if (const void *data = profile ? vips_blob_get(profile, &length)
                                           : nullptr)
              vips_image_set_blob_copy(image.get_image(), VIPS_META_ICC_NAME,
                                       data, length);
            if (profile)
              vips_area_unref(VIPS_AREA(profile));
          }
        } else {
          Look look;
          image = load(source, look, token);
          if (!look.heif) // HEIC and AVIF arrive upright
            image = withExifOrientation(image).autorot();
        }
        static constexpr VipsAngle angles[] = {VIPS_ANGLE_D0, VIPS_ANGLE_D90,
                                               VIPS_ANGLE_D180, VIPS_ANGLE_D270};
        image = image.rot(angles[PhotoTurn::normal(quarters)]);
        settle(image);
        const bool png = MediaTypes::suffix(target) == "png";
        const auto kind = image.interpretation();
        if (png && (kind == VIPS_INTERPRETATION_CMYK ||
                    kind == VIPS_INTERPRETATION_LAB ||
                    kind == VIPS_INTERPRETATION_LABS ||
                    (image.format() != VIPS_FORMAT_UCHAR &&
                     image.format() != VIPS_FORMAT_USHORT)))
          fail("PNG nie zapisze barw tego zdjęcia bez zmian. Zapisz kopię "
               "jako .tif.");
        // The writing stops when the export is cancelled.
        vips_image_set_progress(image.get_image(), true);
        g_signal_connect(image.get_image(), "eval",
                         G_CALLBACK(+[](VipsImage *im, VipsProgress *, void *p) {
                           if (static_cast<std::atomic_bool *>(p)->load())
                             vips_image_set_kill(im, true);
                         }),
                         token.get());
        const auto name = QFile::encodeName(temporary);
        if (png)
          image.pngsave(name.constData(),
                        VImage::option()->set("compression", 6));
        else {
          const double bytes = double(image.width()) * image.height() *
                               image.bands() *
                               double(vips_format_sizeof(image.format()));
          image.tiffsave(
              name.constData(),
              VImage::option()
                  ->set("compression", VIPS_FOREIGN_TIFF_COMPRESSION_DEFLATE)
                  ->set("predictor", VIPS_FOREIGN_TIFF_PREDICTOR_HORIZONTAL)
                  ->set("bigtiff", bytes > 3.5e9));
        }
        if (token->load())
          fail("Anulowano.");
        const Look written = lookAt(temporary, token);
        if (written.orientation != 1 ||
            written.size != QSize(image.width(), image.height()))
          fail("Zapisany plik nie zgadza się ze zdjęciem. Kopii nie zapisano.");
      },
      token);
  return raw ? TurnedCopy::Kind::Developed : TurnedCopy::Kind::Pixels;
}
} // namespace

QString TurnedCopy::suffix(const QString &source) {
  if (jpegName(source) || tiffName(source))
    return source.mid(source.lastIndexOf('.') + 1); // as the photo spells it
  return rawName(source) ? "tif" : "png";
}
QString TurnedCopy::refusal(const QString &source, const QString &target) {
  if (MediaTypes::suffix(target) == "png" || tiffName(target))
    return {};
  if (jpegName(source))
    return jpegName(target)
               ? QString()
               : QString("Obrócone zdjęcie JPEG można zapisać jako .jpg, .png "
                         "lub .tif.");
  return "Obrócone zdjęcie tego typu można zapisać tylko jako .png lub .tif, "
         "bez utraty jakości.";
}
QList<FileSplice> TurnedCopy::tiffOrientation(const Reader &read, qint64 size,
                                              int orientation) {
  const Tiff tiff = tiffHeader(read, size);
  const Directory first = firstDirectory(tiff, read, size);
  // Tag, type SHORT, one value, the value at the start of its field.
  QByteArray entry = tiff.bytes<quint16>(0x0112) + tiff.bytes<quint16>(3) +
                     tiff.offsetOf(1) + tiff.bytes<quint16>(quint16(orientation));
  entry.append(QByteArray(tiff.entryBytes() - entry.size(), 0));
  QList<FileSplice> changes;
  qsizetype place = first.entries.size();
  bool found = false;
  // To the last one: XMP (700) comes after the orientation (274).
  for (qsizetype at = 0; at < first.entries.size(); at += tiff.entryBytes()) {
    const char *e = first.entries.constData() + at;
    const auto tag = tiff.u16(e);
    if (tag == 0x0112 && !found) {
      changes.append({tiff.directory + tiff.countBytes() + at,
                      tiff.entryBytes(), entry});
      found = true;
    } else if (tag > 0x0112)
      place = std::min(place, at);
    const quint64 length = tiff.offset(e + 4);
    const auto type = tiff.u16(e + 2);
    if (tag == 700 && (type == 1 || type == 7) && length > 64 &&
        length <= 4 * 1024 * 1024) {
      const quint64 xmp = tiff.offset(e + (tiff.wide ? 12 : 8));
      if (xmp >= 8 && xmp <= quint64(size) && length <= quint64(size) - xmp)
        if (const auto digit = xmpOrientation(read(qint64(xmp), qint64(length))))
          changes.append({qint64(xmp) + *digit, 1,
                          QByteArray::number(orientation)});
    }
  }
  if (!found) {
    // A new first directory at the end; every other offset stays right.
    const qint64 step = tiff.wide ? 8 : 2, pad = (step - size % step) % step;
    QByteArray table = tiff.countOf(first.count + 1) + first.entries.left(place) +
                       entry + first.entries.mid(place) + first.next;
    if (!tiff.wide &&
        (first.count >= 65535 ||
         size + pad + table.size() > qint64(std::numeric_limits<quint32>::max())))
      fail(damaged);
    changes.append({tiff.wide ? 8 : 4, tiff.offsetBytes(),
                    tiff.offsetOf(size + pad)});
    changes.append({size, 0, QByteArray(pad, 0) + table});
  }
  std::sort(changes.begin(), changes.end(),
            [](const FileSplice &a, const FileSplice &b) { return a.at < b.at; });
  return changes;
}
QList<FileSplice> TurnedCopy::jpegOrientation(const QByteArray &beginning,
                                              int orientation) {
  const auto *data =
      reinterpret_cast<const unsigned char *>(beginning.constData());
  if (beginning.size() < 4 || data[0] != 0xff || data[1] != 0xd8)
    fail(damaged);
  QList<FileSplice> changes;
  bool found = false, first = true;
  qint64 place = 2; // for a new block: behind JFIF's, which must come first
  const auto pixels = jpegSegments(
      data, size_t(beginning.size()),
      [&](int marker, const unsigned char *body, size_t n) {
        const qint64 at = body - data;
        const QByteArray bytes(reinterpret_cast<const char *>(body),
                               qsizetype(n));
        if (first && marker == 0xe0)
          place = at + qint64(n);
        first = false;
        if (marker != 0xe1)
          return;
        if (!found && bytes.startsWith(QByteArray(exifName, 6))) {
          found = true; // readers take the first one
          // The length in front of it belongs to the change.
          changes.append({at - 2, qint64(n) + 2,
                          sized(turnedExif(bytes, orientation, false))});
        } else if (bytes.startsWith(QByteArray(xmpName, sizeof xmpName)))
          if (const auto digit = xmpOrientation(bytes))
            changes.append({at + *digit, 1, QByteArray::number(orientation)});
      });
  if (!pixels)
    fail(damaged);
  if (!found) {
    // "Exif", a big-endian TIFF with one directory of one entry.
    const QByteArray block =
        QByteArray(exifName, 6) +
                       QByteArray::fromHex("4d4d002a00000008" // header
                                           "0001"             // one entry
                                           "0112000300000001") +
                       QByteArray(1, 0) + QByteArray(1, char(orientation)) +
                       QByteArray(6, 0); // rest of the value, no next one
    changes.append({place, 0, QByteArray::fromHex("ffe1") + sized(block)});
  }
  std::sort(changes.begin(), changes.end(),
            [](const FileSplice &a, const FileSplice &b) { return a.at < b.at; });
  return changes;
}
TurnedCopy::Kind TurnedCopy::write(const QString &source, const QString &target,
                                   int quarters,
                                   const std::shared_ptr<std::atomic_bool> &token,
                                   const Progress &progress) {
  if (const auto reason = refusal(source, target); !reason.isEmpty())
    fail(reason);
  if (rawName(source))
    return drawPixels(source, target, quarters, true, token);
  if (jpegName(target) || tiffName(target)) {
    const Look look = lookAt(source, token); // the content, not the name
    if (jpegName(target) ? look.jpeg : look.tiff)
      return keepBytes(source, target, quarters, look.jpeg, token, progress);
    if (jpegName(target))
      fail("To zdjęcie nie jest plikiem JPEG, choć ma taką nazwę. Zapisz "
           "kopię jako .png lub .tif.");
  }
  return drawPixels(source, target, quarters, false, token);
}

// Turning a photo by quarter turns: where points, tiles and corners go, the
// photo that is printed or copied, and the turned copies that Export saves:
// without loss, never over a file, and never half written.
#include "dng_fixture.h"
#include "document.h"
#include "exif_fixture.h"
#include "exif_orientation.h"
#include "photo_turn.h"
#include "turned_copy.h"
#include <QCoreApplication>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>

using vips::VImage;

namespace {
int failures = 0;
void check(bool ok, const QString &what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.toUtf8().constData());
    ++failures;
  }
}
// Every pixel tells its own place, so any wrong turn shows. The corners differ
// strongly, for the lossy JPEG.
QImage pattern(int w, int h) {
  QImage image(w, h, QImage::Format_RGB888);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      image.setPixelColor(x, y,
                          QColor(255 * x / (w - 1), 255 * y / (h - 1),
                                 x < w / 4 && y < h / 4 ? 255 : 0));
  return image;
}
// The same turn done by plain copying, without the code under test.
QImage copied(const QImage &image, int quarters) {
  QImage result = image;
  for (int i = 0; i < quarters; ++i) {
    QImage next(result.height(), result.width(), result.format());
    for (int y = 0; y < result.height(); ++y)
      for (int x = 0; x < result.width(); ++x)
        next.setPixelColor(result.height() - 1 - y, x, result.pixelColor(x, y));
    result = next;
  }
  return result;
}
int difference(const QImage &a, const QImage &b) {
  if (a.size() != b.size() || a.isNull())
    return 1000;
  int most = 0;
  for (int y = 0; y < a.height(); ++y)
    for (int x = 0; x < a.width(); ++x) {
      const QColor p = a.pixelColor(x, y), q = b.pixelColor(x, y);
      most = std::max({most, std::abs(p.red() - q.red()),
                       std::abs(p.green() - q.green()),
                       std::abs(p.blue() - q.blue())});
    }
  return most;
}
QImage plain(const QImage &image) {
  return image.convertToFormat(QImage::Format_RGB888);
}
std::shared_ptr<std::atomic_bool> token() {
  return std::make_shared<std::atomic_bool>(false);
}

void geometry() {
  const QSize photo(1301, 701);
  for (int quarters = -5; quarters <= 5; ++quarters) {
    const auto name = QString(" (%1 turns)").arg(quarters);
    const QSize shown = PhotoTurn::size(photo, quarters);
    check(shown == (quarters % 2 ? QSize(701, 1301) : photo), "size" + name);
    // The corners of the photo land on corners, and the way back is exact.
    const QRectF whole(QPointF(0, 0), QSizeF(photo));
    check(PhotoTurn::rect(whole, photo, quarters) ==
              QRectF(QPointF(0, 0), QSizeF(shown)),
          "the whole photo" + name);
    const QRectF tile(512, 0, 512, 512);
    const QRectF there = PhotoTurn::rect(tile, photo, quarters);
    check(PhotoTurn::rect(there, shown, -quarters) == tile, "and back" + name);
    // One tile's corners, by the rule used for the texture.
    const QPointF corners[] = {tile.topLeft(), tile.topRight(),
                               tile.bottomRight(), tile.bottomLeft()};
    const QPointF seen[] = {there.topLeft(), there.topRight(),
                            there.bottomRight(), there.bottomLeft()};
    for (int i = 0; i < 4; ++i)
      check(PhotoTurn::point(corners[PhotoTurn::sourceCorner(i, quarters)],
                             photo, quarters) == seen[i],
            QString("corner %1").arg(i) + name);
  }
  check(PhotoTurn::point({0, 0}, photo, 1) == QPointF(701, 0),
        "clockwise: the top left corner goes to the top right");
}

// Orientation n and a turn together must show what libvips shows for n,
// turned: checked in the pixels, for all eight.
void orientations() {
  const QImage small = pattern(7, 4);
  auto pixels = [](VImage image) {
    size_t length = 0;
    void *data = image.write_to_memory(&length);
    const QImage result =
        QImage(static_cast<const uchar *>(data), image.width(), image.height(),
               image.width() * 3, QImage::Format_RGB888)
            .copy();
    g_free(data);
    return result;
  };
  QByteArray packed;
  for (int y = 0; y < small.height(); ++y)
    packed.append(reinterpret_cast<const char *>(small.constScanLine(y)),
                  small.width() * 3);
  const VImage stored =
      VImage::new_from_memory(packed.data(), size_t(packed.size()),
                              small.width(), small.height(), 3,
                              VIPS_FORMAT_UCHAR);
  auto shown = [&](int orientation) {
    VImage image = stored.copy();
    image.set(VIPS_META_ORIENTATION, orientation);
    return pixels(image.autorot());
  };
  for (int exif = 1; exif <= 8; ++exif)
    for (int quarters = 0; quarters < 4; ++quarters)
      check(difference(shown(PhotoTurn::orientation(exif, quarters)),
                       copied(shown(exif), quarters)) == 0,
            QString("orientation %1 turned %2×").arg(exif).arg(quarters));
  check(PhotoTurn::orientation(0, 1) == 6 && PhotoTurn::orientation(9, -1) == 8,
        "an orientation out of range counts as upright");
}

// What is printed and copied: the decoded photo turned, whatever its own EXIF
// orientation, JPEG and PNG, also when it is reduced.
void documents(const QString &folder) {
  const QImage picture = pattern(1301, 701);
  const QString png = folder + "/wzór.png", jpg = folder + "/wzór.jpg",
                lying = folder + "/leżące.jpg";
  check(picture.save(png), "PNG written");
  auto image = VImage::new_from_file(png.toUtf8().constData());
  image.write_to_file(jpg.toUtf8().constData(), VImage::option()->set("Q", 95));
  auto turned = image.copy();
  turned.set(VIPS_META_ORIENTATION, 6);
  turned.write_to_file(lying.toUtf8().constData(),
                       VImage::option()->set("Q", 95));
  for (const QString &file : {png, jpg, lying}) {
    QImage upright;
    for (int quarters = 0; quarters < 4; ++quarters) {
      const auto name = QString("%1 turned %2×: ")
                            .arg(QFileInfo(file).fileName())
                            .arg(quarters);
      Document document;
      document.open(file, {}, token(), {}, 256);
      document.turn(quarters);
      if (!quarters)
        check(document.size() == (file == lying ? QSize(701, 1301)
                                                : QSize(1301, 701)),
              name + "size upright");
      QSize told;
      const QImage whole =
          plain(QImage::fromData(document.encodePng(0, &told), "PNG"));
      if (!quarters)
        upright = whole;
      check(told == whole.size() && told == document.size(), name + "size");
      check(difference(whole, copied(upright, quarters)) == 0,
            name + "the clipboard's picture");
      check(difference(plain(document.renderForPrint({}, false)),
                       copied(upright, quarters)) == 0,
            name + "the printed picture");
      const QSize half = document.size() / 2;
      const QImage reduced = document.renderForPrint(half, false);
      check(std::abs(reduced.width() - half.width()) <= 1 &&
                std::abs(reduced.height() - half.height()) <= 1,
            name + "the reduced size");
      // Tiles of a turned document belong to the turned photo too.
      const Tile tile = document.tile(0, 0, 0);
      const QImage part = plain(tile.image).copy(0, 0, 500, 500);
      check(difference(part, copied(upright, quarters).copy(0, 0, 500, 500)) <= 1,
            name + "its tile");
    }
  }
  Document empty;
  bool refused = false;
  empty.turn(0);
  try {
    empty.turn(1);
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused, "nothing open: nothing to turn");
}
// ---------------------------------------------------------- saved copies ---
QByteArray bytesOf(const QString &path) {
  QFile file(path);
  return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
void put(const QString &path, const QByteArray &bytes) {
  QFile file(path);
  check(file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
            file.write(bytes) == bytes.size(),
        "fixture " + path);
}
// The photo as the program shows and copies it.
QImage shown(const QString &path) {
  Document document;
  document.open(path, {}, token(), {}, 256);
  return QImage::fromData(document.encodePng(0), "PNG");
}
int storedOrientation(const QString &path) {
  return exifOrientation(
      VImage::new_from_file(QFile::encodeName(path).constData()));
}
QString folderOf; // where the copies go
int copies = 0;
QString fresh(const QString &suffix) {
  return QString("%1/kopia-%2.%3").arg(folderOf).arg(++copies).arg(suffix);
}
bool noTemporaries() {
  return QDir(folderOf)
      .entryList({".prism-copy-*"}, QDir::Files | QDir::Hidden | QDir::System)
      .isEmpty();
}
// Saves turned copies of `source` for one to three turns and compares them
// with the photo, turned by plain copying. The photo itself must not change.
void saves(const QString &source, const QString &suffix, TurnedCopy::Kind kind,
           const QString &name, int tolerance = 0,
           const std::function<void(const QString &, int)> &more = {}) {
  const QByteArray before = bytesOf(source);
  const auto time = QFileInfo(source).lastModified();
  const QImage upright = shown(source);
  check(!upright.isNull(), name + ": the photo opens");
  for (int quarters = 1; quarters < 4; ++quarters) {
    const auto what = QString("%1 → %2, %3×: ").arg(name, suffix).arg(quarters);
    const QString target = fresh(suffix);
    try {
      check(TurnedCopy::write(source, target, quarters, token()) == kind,
            what + "how it was saved");
      const QImage saved = shown(target);
      const int wrong = difference(saved, copied(upright, quarters));
      check(wrong <= tolerance, what + QString("the picture (%1)").arg(wrong));
      check(saved.hasAlphaChannel() == upright.hasAlphaChannel(),
            what + "transparency");
      if (more)
        more(target, quarters);
    } catch (const std::exception &e) {
      check(false, what + e.what());
    }
  }
  check(bytesOf(source) == before &&
            QFileInfo(source).lastModified() == time,
        name + ": the photo is as it was");
  check(noTemporaries(), name + ": nothing left behind");
}
void refuses(const QString &source, const QString &target, const QString &name,
             const std::shared_ptr<std::atomic_bool> &stop = token(),
             const Progress &progress = {}) {
  const bool existed = QFileInfo::exists(target);
  const QByteArray there = bytesOf(target);
  bool refused = false;
  try {
    TurnedCopy::write(source, target, 1, stop, progress);
  } catch (const std::exception &) {
    refused = true;
    vips_error_clear();
  }
  check(refused, name + ": refused");
  check(QFileInfo::exists(target) == existed && bytesOf(target) == there &&
            noTemporaries(),
        name + ": nothing written");
}

// A TIFF structure written here, in either byte order and width.
struct Field {
  quint16 tag, type;
  quint64 count;
  QByteArray value; // in the byte order of the file; long ones are put apart
};
struct Writer {
  bool little = true, wide = false;
  QByteArray n(quint64 value, int bytes) const {
    QByteArray result(bytes, 0);
    for (int i = 0; i < bytes; ++i)
      result[little ? i : bytes - 1 - i] = char(value >> (8 * i) & 255);
    return result;
  }
  // `data` comes right behind the header; its place is given to `fields`.
  QByteArray file(const QByteArray &data,
                  const std::function<QList<Field>(quint64)> &fields,
                  quint64 next = 0) const {
    const int size = wide ? 8 : 4;
    QByteArray head = QByteArray(little ? "II" : "MM") + n(wide ? 43 : 42, 2) +
                      (wide ? n(8, 2) + n(0, 2) : QByteArray());
    const quint64 begin = quint64(head.size() + size);
    QByteArray rest = data, table;
    const auto list = fields(begin);
    for (const auto &field : list) {
      table += n(field.tag, 2) + n(field.type, 2) + n(field.count, size);
      if (field.value.size() <= size)
        table += field.value + QByteArray(size - field.value.size(), 0);
      else {
        table += n(begin + quint64(rest.size()), size);
        rest += field.value;
      }
    }
    if (rest.size() % 2)
      rest += '\0';
    return head + n(begin + quint64(rest.size()), size) + rest +
           n(quint64(list.size()), wide ? 8 : 2) + table + n(next, size);
  }
  Field number(quint16 tag, quint16 type, quint64 value) const {
    return {tag, type, 1, n(value, type == 3 ? 2 : type == 4 ? 4 : 1)};
  }
};
// An uncompressed RGB TIFF without an orientation.
QByteArray plainTiff(const Writer &w, const QImage &picture,
                     const QByteArray &xmp = {}) {
  QByteArray pixels;
  for (int y = 0; y < picture.height(); ++y)
    pixels.append(reinterpret_cast<const char *>(picture.constScanLine(y)),
                  picture.width() * 3);
  return w.file(pixels, [&](quint64 at) {
    QList<Field> fields{w.number(256, 4, quint64(picture.width())),
                        w.number(257, 4, quint64(picture.height())),
                        {258, 3, 3, w.n(8, 2) + w.n(8, 2) + w.n(8, 2)},
                        w.number(259, 3, 1),
                        w.number(262, 3, 2),
                        w.number(273, 4, at),
                        w.number(277, 3, 3),
                        w.number(278, 4, quint64(picture.height())),
                        w.number(279, 4, quint64(pixels.size()))};
    if (!xmp.isEmpty())
      fields.append({700, 1, quint64(xmp.size()), xmp});
    return fields;
  });
}
// EXIF written here: a camera's name, optionally an orientation and an odd
// field behind it.
QByteArray exifBlock(const Writer &w, int orientation, int maker = 6) {
  return QByteArray("Exif\0\0", 6) + w.file({}, [&](quint64) {
    QList<Field> fields{{0x010f, 2, quint64(maker), QByteArray(maker - 1, 'k') + '\0'}};
    if (orientation)
      fields.append(w.number(0x0112, 3, quint64(orientation)));
    fields.append(w.number(0x0128, 3, 2));
    return fields;
  });
}
QByteArray segment(int marker, const QByteArray &body) {
  QByteArray result = QByteArray(1, char(0xff)) + char(marker);
  result += char((body.size() + 2) >> 8);
  result += char((body.size() + 2) & 255);
  return result + body;
}
QByteArray xmpSegment(const QByteArray &text) {
  return segment(0xe1, QByteArray("http://ns.adobe.com/xap/1.0/\0", 29) + text);
}
// The JPEG without its notes: from the first table on nothing may differ.
QByteArray withoutNotes(const QByteArray &jpeg) {
  qsizetype at = 2;
  while (at + 4 < jpeg.size() && uchar(jpeg[at]) == 0xff &&
         uchar(jpeg[at + 1]) >= 0xe0 && uchar(jpeg[at + 1]) <= 0xef)
    at += 2 + (qsizetype(uchar(jpeg[at + 2])) << 8 | uchar(jpeg[at + 3]));
  return jpeg.mid(at);
}

void jpegCopies(const QString &folder, const QImage &picture) {
  using enum TurnedCopy::Kind;
  const QString plain = folder + "/zwykłe.jpg";
  {
    const QString png = folder + "/jpeg-wzór.png";
    check(picture.save(png), "PNG written");
    VImage::new_from_file(png.toUtf8().constData())
        .write_to_file(plain.toUtf8().constData(),
                       VImage::option()->set("Q", 92)->set(
                           "keep", VIPS_FOREIGN_KEEP_NONE));
  }
  const QByteArray whole = bytesOf(plain), tables = withoutNotes(whole);
  const QByteArray jfif = segment(
      0xe0, QByteArray("JFIF\0", 5) + QByteArray::fromHex("010101012c012c0000"));
  check(!whole.contains("Exif"), "a JPEG without EXIF");
  // The pixels, and whatever a phone puts behind them, stay byte for byte.
  const QByteArray soi = whole.left(2), film("trailer of a moving picture");
  auto jpeg = [&](const QByteArray &before) {
    return soi + before + tables + film;
  };
  const QString photo = folder + "/aparat.jpg";
  auto same = [&](const QString &target, int) {
    check(withoutNotes(bytesOf(target)) == tables + film,
          "the compressed photo and what follows it stay as they are");
  };
  put(photo, jpeg(jfif));
  saves(photo, "jpg", Orientation, "no EXIF", 0,
        [&](const QString &target, int quarters) {
          same(target, quarters);
          check(bytesOf(target).startsWith(soi + jfif), "JFIF stays in front");
        });
  put(photo, jpeg({}));
  saves(photo, "JPEG", Orientation, "no notes at all", 0, same);
  for (const bool little : {true, false}) {
    const Writer w{little, false};
    const QString order = little ? " (II)" : " (MM)";
    for (int exif = 0; exif <= 8; ++exif) {
      const auto block = segment(0xe1, exifBlock(w, exif));
      put(photo, jpeg(jfif + block));
      check(storedOrientation(photo) == std::max(1, exif), "EXIF fixture");
      saves(photo, "jpg", Orientation,
            QString("EXIF orientation %1").arg(exif) + order, 0,
            [&](const QString &target, int quarters) {
              same(target, quarters);
              check(storedOrientation(target) ==
                        PhotoTurn::orientation(exif, quarters),
                    "the orientation in the copy");
              check(bytesOf(target).contains(QByteArray("kkkkk\0", 6)),
                    "the camera's name stays");
              if (exif) // only the value changes, nothing grows
                check(bytesOf(target).size() == bytesOf(photo).size(),
                      "no byte is added");
            });
    }
  }
  const Writer w;
  // Readers take the first EXIF block; the second one stays untouched.
  const auto second = segment(0xe1, exifBlock(w, 3, 9));
  put(photo, jpeg(jfif + segment(0xe1, exifBlock(w, 8)) + second));
  saves(photo, "jpg", Orientation, "two EXIF blocks", 0,
        [&](const QString &target, int) {
          check(bytesOf(target).contains(second), "the second EXIF block stays");
        });
  // XMP repeats the orientation for Adobe's programs.
  const QByteArray one = "<rdf:Description tiff:Orientation=\"6\" xmp:Rating=\"6\"/>",
                   element = "<tiff:Orientation>6</tiff:Orientation>";
  for (const auto &text : {one, element}) {
    put(photo, jpeg(segment(0xe1, exifBlock(w, 6)) + xmpSegment(text)));
    saves(photo, "jpg", Orientation, "XMP", 0,
          [&](const QString &target, int quarters) {
            QByteArray wanted = text;
            wanted[text.indexOf('6')] = char('0' + PhotoTurn::orientation(6, quarters));
            check(bytesOf(target).contains(wanted), "XMP names the new orientation");
          });
  }
  const QByteArray unclear = one + one;
  put(photo, jpeg(segment(0xe1, exifBlock(w, 6)) + xmpSegment(unclear)));
  saves(photo, "jpg", Orientation, "unclear XMP", 0,
        [&](const QString &target, int) {
          check(bytesOf(target).contains(unclear), "unclear XMP stays as it is");
        });
  // The largest block there can be: a value fits, another field does not.
  const int most = 65532 - 6 - 8 - 2 - 4;
  put(photo, jpeg(segment(0xe1, exifBlock(w, 6, most - 3 * 12))));
  saves(photo, "jpg", Orientation, "the largest EXIF", 0, same);
  put(photo, jpeg(segment(0xe1, exifBlock(w, 0, most - 2 * 12))));
  refuses(photo, fresh("jpg"), "no room for the orientation");
  // Broken EXIF: no guess for the .jpg, and a PNG that is upright by itself.
  auto broken = exifBlock(w, 6);
  broken[6 + 4] = char(0xf0); // the first directory lies far behind the end
  broken[6 + 5] = char(0xff);
  const auto cut = exifBlock(w, 6).left(6 + 8 + 2 + 5);
  for (const auto &bad : {broken, cut, QByteArray("Exif\0\0", 6)}) {
    put(photo, jpeg(jfif + segment(0xe1, bad)));
    refuses(photo, fresh("jpg"), "broken EXIF");
    saves(photo, "png", Pixels, "broken EXIF", 0,
          [&](const QString &target, int) {
            check(storedOrientation(target) == 1, "the PNG is upright");
          });
  }
  // The camera's small picture is not turned: a PNG or TIFF leaves it out.
  put(photo, withExifThumbnail(jpeg({}), jpeg({})));
  auto small = [](const QString &path) {
    return VImage::new_from_file(path.toUtf8().constData())
               .get_typeof("jpeg-thumbnail-data") != 0;
  };
  if (small(photo)) // needs libexif in libvips
    for (const auto *suffix : {"png", "tif"})
      saves(photo, suffix, Pixels, "a JPEG with a small picture", 0,
            [&](const QString &target, int) {
              check(!small(target), "no small picture lying on its side");
            });
  else
    std::puts("SKIP: libvips does not read the small picture in EXIF");
  // Pixels turned: the orientation of the photo is applied once.
  put(photo, jpeg(jfif + segment(0xe1, exifBlock(w, 6)) + xmpSegment(one)));
  for (const auto *suffix : {"png", "tif"})
    saves(photo, suffix, Pixels, "a JPEG with EXIF 6", 0,
          [&](const QString &target, int) {
            check(storedOrientation(target) == 1, "the picture is upright");
            const auto bytes = bytesOf(target);
            check(!bytes.contains("tiff:Orientation=\"6\""),
                  "no note turns it again");
          });

  // What must not happen.
  put(photo, jpeg(jfif));
  const QString taken = fresh("jpg");
  put(taken, "someone's file");
  refuses(photo, taken, "an existing file");
  refuses(photo, fresh("webp"), "another type");
  refuses(photo, folder + "/nie-ma/kopia.jpg", "a missing folder");
  refuses(folder + "/nie-ma.jpg", fresh("jpg"), "a missing photo");
  auto stop = std::make_shared<std::atomic_bool>(true);
  refuses(photo, fresh("jpg"), "cancelled", stop);
  refuses(photo, fresh("png"), "cancelled", stop);
  stop->store(false);
  refuses(photo, fresh("jpg"), "cancelled on the way", stop,
          [&](qint64, qint64) { stop->store(true); });
  refuses(photo, fresh("jpg"), "changed on the way", token(),
          [&](qint64, qint64) { put(photo, jpeg(jfif) + "more"); });
  put(photo, tables.left(100));
  refuses(photo, fresh("jpg"), "not a JPEG");
  const QString other = folder + "/udaje.jpg";
  check(picture.save(other, "PNG"), "a PNG named .jpg");
  refuses(other, fresh("jpg"), "a PNG named .jpg");
  saves(other, "png", Pixels, "a PNG named .jpg");
}

void tiffCopies(const QString &folder, const QImage &picture) {
  using enum TurnedCopy::Kind;
  const QString photo = folder + "/skan.tif";
  const QByteArray xmp =
      "<x:xmpmeta><rdf:Description tiff:Orientation='1' a='some more text'/></x:xmpmeta>";
  for (const bool little : {true, false})
    for (const bool wide : {false, true})
      for (const bool notes : {false, true}) {
        const QString name = QString("TIFF %1%2%3")
                                 .arg(little ? "II" : "MM", wide ? " Big" : "",
                                      notes ? " XMP" : "");
        const auto bytes =
            plainTiff({little, wide}, picture, notes ? xmp : QByteArray());
        put(photo, bytes);
        saves(photo, "tif", Orientation, name + " without the field", 0,
              [&](const QString &target, int quarters) {
                const auto copy = bytesOf(target);
                const int head = wide ? 16 : 8;
                if (!notes)
                  check(copy.mid(head, bytes.size() - head) == bytes.mid(head),
                        "nothing of the TIFF moves or changes");
                else
                  check(copy.contains(QByteArray("tiff:Orientation='") +
                                      char('0' + PhotoTurn::orientation(1, quarters))),
                        "XMP names the new orientation");
                // The field exists now: turning the copy changes no length.
                if (quarters == 1) {
                  const QString again = fresh("tif");
                  TurnedCopy::write(target, again, 1, token());
                  const auto second = bytesOf(again);
                  check(second.size() == copy.size() &&
                            storedOrientation(again) == 3,
                        "a copy of the copy");
                  // The field comes first now, XMP behind it.
                  check(!notes || second.contains("tiff:Orientation='3'"),
                        "XMP names the orientation of the second copy");
                }
              });
      }
  put(photo, plainTiff({}, picture));
  saves(photo, "png", Pixels, "TIFF");
  // 16 bit, several pages and an own orientation, as libvips writes them.
  const VImage page = VImage::new_from_file(
      (folder + "/jpeg-wzór.png").toUtf8().constData());
  auto deep = (page.cast(VIPS_FORMAT_USHORT) * 257.0 - 3.0)
                  .cast(VIPS_FORMAT_USHORT)
                  .copy(VImage::option()->set("interpretation",
                                              VIPS_INTERPRETATION_RGB16));
  auto pages = deep.join(deep.invert(), VIPS_DIRECTION_VERTICAL).copy();
  pages.set("page-height", page.height());
  pages.set(VIPS_META_ORIENTATION, 6);
  pages.tiffsave(photo.toUtf8().constData(),
                 VImage::option()->set("compression",
                                       VIPS_FOREIGN_TIFF_COMPRESSION_DEFLATE));
  saves(photo, "tiff", Orientation, "two 16-bit pages", 0,
        [&](const QString &target, int) {
          auto last = [](const QString &path) {
            return VImage::tiffload(QFile::encodeName(path).constData(),
                                    VImage::option()->set("page", 1));
          };
          check((last(target) - last(photo)).abs().max() == 0 &&
                    last(target).format() == VIPS_FORMAT_USHORT,
                "the second page stays");
        });
  // CMYK keeps its inks in a TIFF; PNG has none.
  const QString inks = folder + "/druk.tif", inksJpeg = folder + "/druk.jpg";
  auto cmyk = page.bandjoin(20.0).copy(VImage::option()->set(
      "interpretation", VIPS_INTERPRETATION_CMYK));
  cmyk.tiffsave(inks.toUtf8().constData());
  cmyk.jpegsave(inksJpeg.toUtf8().constData());
  refuses(inks, fresh("png"), "CMYK as PNG");
  const QString turned = fresh("tif");
  TurnedCopy::write(inks, turned, 1, token());
  check(storedOrientation(turned) == 6, "CMYK TIFF turned");
  const QString pixels = fresh("tif");
  check(TurnedCopy::write(inksJpeg, pixels, 1, token()) == Pixels,
        "a CMYK JPEG as TIFF");
  auto written = VImage::new_from_file(pixels.toUtf8().constData());
  auto wanted = VImage::new_from_file(inksJpeg.toUtf8().constData())
                    .rot(VIPS_ANGLE_D90);
  check(written.interpretation() == VIPS_INTERPRETATION_CMYK &&
            written.bands() == 4 && (written - wanted).abs().max() == 0,
        "its inks are the same");
}

void otherCopies(const QString &folder, const QImage &picture) {
  using enum TurnedCopy::Kind;
  // Transparent PNG in 16 bit, with a colour profile and a lying orientation.
  const QString photo = folder + "/przezroczyste.png";
  QImage clear = picture.convertToFormat(QImage::Format_RGBA64);
  for (int y = 0; y < clear.height(); ++y)
    for (int x = 0; x < clear.width() / 2; ++x) {
      QColor c = clear.pixelColor(x, y);
      c.setAlpha(100);
      clear.setPixelColor(x, y, c);
    }
  check(clear.save(photo), "a transparent PNG");
  auto image = VImage::new_from_file(photo.toUtf8().constData()).copy();
  VipsBlob *profile = VImage::profile_load("p3");
  size_t length = 0;
  const void *data = vips_blob_get(profile, &length);
  vips_image_set_blob_copy(image.get_image(), VIPS_META_ICC_NAME, data, length);
  const QByteArray p3(static_cast<const char *>(data), qsizetype(length));
  vips_area_unref(VIPS_AREA(profile));
  image.set(VIPS_META_ORIENTATION, 8);
  image.pngsave(photo.toUtf8().constData());
  for (const auto *suffix : {"png", "tif"})
    saves(photo, suffix, Pixels, "transparent PNG", 0,
          [&](const QString &target, int quarters) {
            auto copy = VImage::new_from_file(target.toUtf8().constData());
            size_t n = 0;
            const void *kept = copy.get_typeof(VIPS_META_ICC_NAME)
                                   ? copy.get_blob(VIPS_META_ICC_NAME, &n)
                                   : nullptr;
            check(copy.format() == VIPS_FORMAT_USHORT && copy.bands() == 4,
                  "16 bit and transparency stay");
            check(kept && QByteArray(static_cast<const char *>(kept),
                                     qsizetype(n)) == p3,
                  "the colour profile stays");
            check(exifOrientation(copy) == 1, "upright by itself");
            static constexpr VipsAngle angles[] = {VIPS_ANGLE_D0, VIPS_ANGLE_D90,
                                                   VIPS_ANGLE_D180,
                                                   VIPS_ANGLE_D270};
            const auto original =
                withExifOrientation(
                    VImage::new_from_file(photo.toUtf8().constData()))
                    .autorot()
                    .rot(angles[quarters]);
            const double most = (copy - original).abs().max();
            check(most == 0, QString("every value is the same (%1, %2×%3×%4)")
                                 .arg(most)
                                 .arg(original.width())
                                 .arg(original.height())
                                 .arg(original.bands()));
          });
  refuses(photo, fresh("jpg"), "a transparent PNG as JPEG");
  auto color = VImage::new_from_file(
      (folder + "/jpeg-wzór.png").toUtf8().constData());
  struct Format {
    const char *save, *file;
  };
  for (const auto &format :
       {Format{"webpsave", "/sieć.webp"}, Format{"heifsave", "/obraz.avif"}}) {
    const QString path = folder + format.file;
    try {
      auto lying = color.copy();
      lying.set(VIPS_META_ORIENTATION, 6);
      lying.write_to_file(path.toUtf8().constData(),
                          VImage::option()->set("Q", 90));
    } catch (const vips::VError &) {
      vips_error_clear();
      std::printf("SKIP: no %s here\n", format.save);
      continue;
    }
    saves(path, "png", Pixels, format.file);
  }
}
void rawCopies(const QString &folder) {
  const QString photo = folder + "/surowe.dng";
  put(photo, smallDng(96, 64));
  check(shown(photo).height() > shown(photo).width(),
        "the DNG is upright by its orientation");
  for (const auto *suffix : {"tif", "png"})
    saves(photo, suffix, TurnedCopy::Kind::Developed, "RAW", 0,
          [&](const QString &target, int) {
            auto copy = VImage::new_from_file(target.toUtf8().constData());
            check(copy.format() == VIPS_FORMAT_USHORT && copy.bands() == 3,
                  "16 bit without an added channel");
            check(copy.get_typeof(VIPS_META_ICC_NAME) != 0,
                  "it says that its colours are sRGB");
          });
  refuses(photo, fresh("jpg"), "RAW as JPEG");
  check(TurnedCopy::suffix(photo) == "tif" &&
            TurnedCopy::suffix("a.b/IMG.JPG") == "JPG" &&
            TurnedCopy::suffix("a.webp") == "png" &&
            TurnedCopy::suffix("a.heic") == "png",
        "the suggested types");
}
} // namespace

int main(int argc, char **argv) {
  if (VIPS_INIT(argv[0]))
    return 2;
  vips_cache_set_max(0); // as the program does: files change under one name
  QCoreApplication app(argc, argv);
  QTemporaryDir folder;
  if (!folder.isValid())
    return 2;
  try {
    geometry();
    orientations();
    documents(folder.path());
    folderOf = folder.path() + "/kopie";
    QDir().mkpath(folderOf);
    const QImage picture = pattern(150, 97);
    jpegCopies(folder.path(), picture);
    tiffCopies(folder.path(), picture);
    otherCopies(folder.path(), picture);
    rawCopies(folder.path());
  } catch (const std::exception &e) {
    check(false, QString("exception: ") + e.what());
  }
  vips_shutdown();
  if (failures)
    return 1;
  std::puts("photo turn: ok");
  return 0;
}

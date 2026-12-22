// Large photographs decoded by all cores: JPEG files cut at their restart
// markers and uncompressed TIFF files. The pictures must be those the ordinary
// way gives, and a damaged file must end there, never in a crash or a hang.
#include "document.h"
#include "jpeg_parallel.h"
#include "jpeg_pieces.h"
#include "tiff_rows.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstdio> // jpeglib.h needs it
#include <jpeglib.h>
#include <random>
#include <thread>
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
using Bytes = std::vector<unsigned char>;
// Shapes, soft shades and noise: every block differs from its neighbours.
Bytes scenery(int w, int h) {
  Bytes out(size_t(w) * size_t(h) * 3);
  std::minstd_rand noise(7);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      auto *p = out.data() + (size_t(y) * size_t(w) + size_t(x)) * 3;
      const int grain = int(noise() % 24);
      p[0] = uchar((x * 255 / w + grain) % 256);
      p[1] = uchar(((x / 37 + y / 41) % 2 ? 190 : 60) + grain);
      p[2] = uchar((y * 230 / h) + grain);
    }
  return out;
}
struct Kind {
  const char *name;
  int across, down; // blocks of brightness for one of colour
  int interval;     // units between restart markers; 0: none, -n: n rows
  bool progressive = false;
};
QByteArray jpeg(const Bytes &rgb, int w, int h, const Kind &kind) {
  jpeg_compress_struct info{};
  jpeg_error_mgr errors{};
  info.err = jpeg_std_error(&errors);
  jpeg_create_compress(&info);
  unsigned char *out = nullptr;
  unsigned long size = 0;
  jpeg_mem_dest(&info, &out, &size);
  info.image_width = JDIMENSION(w);
  info.image_height = JDIMENSION(h);
  info.input_components = 3;
  info.in_color_space = JCS_RGB;
  jpeg_set_defaults(&info);
  jpeg_set_quality(&info, 90, TRUE);
  info.comp_info[0].h_samp_factor = kind.across;
  info.comp_info[0].v_samp_factor = kind.down;
  if (kind.interval > 0)
    info.restart_interval = unsigned(kind.interval);
  else
    info.restart_in_rows = -kind.interval;
  if (kind.progressive)
    jpeg_simple_progression(&info);
  jpeg_start_compress(&info, TRUE);
  while (info.next_scanline < info.image_height) {
    auto *row = const_cast<JSAMPROW>(rgb.data() +
                                     size_t(info.next_scanline) * size_t(w) * 3);
    jpeg_write_scanlines(&info, &row, 1);
  }
  jpeg_finish_compress(&info);
  jpeg_destroy_compress(&info);
  QByteArray result(reinterpret_cast<const char *>(out), qsizetype(size));
  std::free(out);
  return result;
}
QString store(const QString &path, const QByteArray &bytes) {
  QFile file(path);
  check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(),
        "fixture written");
  return path;
}
QByteArray raw(VImage image) {
  size_t size = 0;
  void *data = image.write_to_memory(&size);
  QByteArray out(static_cast<const char *>(data), qsizetype(size));
  g_free(data);
  return out;
}
// What libvips makes of the file with one core; empty when it refuses.
QByteArray ordinary(const QString &path) {
  try {
    return raw(VImage::jpegload(path.toUtf8().constData(),
                                VImage::option()
                                    ->set("access", VIPS_ACCESS_SEQUENTIAL)
                                    ->set("fail_on", VIPS_FAIL_ON_ERROR)));
  } catch (const vips::VError &) {
    vips_error_clear();
    return {};
  }
}
struct Difference {
  double mean = 0;
  int most = 0;
};
template <typename Sample>
Difference difference(const void *a, const void *b, size_t count) {
  Difference d;
  const auto *p = static_cast<const Sample *>(a), *q = static_cast<const Sample *>(b);
  for (size_t i = 0; i < count; ++i) {
    const int e = std::abs(int(p[i]) - int(q[i]));
    d.mean += e;
    d.most = std::max(d.most, e);
  }
  d.mean /= double(std::max<size_t>(1, count));
  return d;
}
const auto running = std::make_shared<std::atomic_bool>(false);
constexpr int W = 3601, H = 2403; // odd, 8.7 megapixels

void pictures(const QString &directory, const Bytes &rgb) {
  const Kind kinds[] = {{"444", 1, 1, -1},      {"420", 2, 2, -1},
                        {"422", 2, 1, -1},      {"440", 1, 2, -1},
                        {"420, 3 rows", 2, 2, -3}, {"420, 7 units", 2, 2, 7},
                        {"444, 50 units", 1, 1, 50}};
  for (const auto &kind : kinds) {
    const auto path =
        store(directory + "/picture.jpg", jpeg(rgb, W, H, kind));
    const auto header = VImage::jpegload(path.toUtf8().constData());
    const auto before = JpegParallel::photos();
    const auto photo = JpegParallel::photo(path, header, 4, running);
    const QString name = QString("JPEG %1: ").arg(kind.name);
    if (!photo.full.get_image() || !photo.reduced.get_image()) {
      check(false, name + "not decoded by all cores");
      continue;
    }
    check(JpegParallel::photos() == before + 1, name + "not counted");
    check(raw(photo.full) == ordinary(path), name + "other pixels than libvips");
    check(photo.reduced.width() == W / 4 && photo.reduced.height() == H / 4,
          name + "size of the reduced picture");
    // Every pixel is the mean of the 4 x 4 it stands for.
    const auto small = raw(photo.reduced),
               reference = raw(photo.full.crop(0, 0, W / 4 * 4, H / 4 * 4)
                                   .cast(VIPS_FORMAT_FLOAT)
                                   .shrink(4, 4)
                                   .rint()
                                   .cast(VIPS_FORMAT_UCHAR));
    check(small.size() == reference.size() &&
              difference<uchar>(small.constData(), reference.constData(),
                                size_t(small.size()))
                      .most <= 1,
          name + "reduced picture");
  }
  // No markers, or not one after another: for the card or one core.
  for (const auto &kind : {Kind{"plain", 2, 2, 0}, Kind{"progressive", 2, 2, -1, true}}) {
    const auto path = store(directory + "/whole.jpg", jpeg(rgb, W, H, kind));
    const auto header = VImage::jpegload(path.toUtf8().constData());
    check(!JpegParallel::photo(path, header, 4, running).full.get_image(),
          QString("JPEG %1: cut although it cannot be").arg(kind.name));
  }
}
// Photographs as the window opens them.
void opened(const QString &directory, const Bytes &rgb) {
  const auto path = directory + "/turned.jpg";
  {
    auto image = VImage::new_from_memory(const_cast<uchar *>(rgb.data()),
                                         rgb.size(), W, H, 3, VIPS_FORMAT_UCHAR)
                     .copy(VImage::option()->set("interpretation",
                                                 VIPS_INTERPRETATION_sRGB));
    // The orientation goes in by hand: libvips may lack libexif.
    static const char exif[] = "\xff\xe1\x00\x22"
                               "Exif\0\0II*\0\x08\0\0\0\x01\0"
                               "\x12\x01\x03\0\x01\0\0\0\x06\0\0\0\0\0\0\0";
    auto bytes = jpeg(rgb, W, H, {"turned", 2, 2, -1});
    bytes.insert(2, exif, 36);
    store(path, bytes);
  }
  auto show = [&](Document &document, bool waited) {
    Document::clearSharedPreviews();
    std::function<void(const Info &)> early;
    if (waited)
      early = [](const Info &) {};
    return document.open(path, {}, running, early, 1024, {640, 480});
  };
  const auto before = JpegParallel::photos();
  Document quick, slow;
  const auto a = show(quick, true), b = show(slow, false);
  check(JpegParallel::photos() == before + 1, "opened photo not by all cores");
  check(a.size == QSize(H, W) && a.size == b.size &&
            a.preview.size() == b.preview.size(),
        "turned photo: size");
  check(difference<quint16>(a.preview.constBits(), b.preview.constBits(),
                            size_t(a.preview.sizeInBytes()) / 2)
                .mean < 400,
        "turned photo: preview");
  for (const QPoint at : {QPoint(0, 0), QPoint(2, 3), QPoint(4, 7)})
    check(quick.tile(0, at.x(), at.y()).image ==
              slow.tile(0, at.x(), at.y()).image,
          "turned photo: full detail differs");
  // A ready preview: all cores begin when detail is asked for.
  Document again;
  const auto counted = JpegParallel::photos();
  again.open(path, {}, running, [](const Info &) {}, 1024, {640, 480});
  check(JpegParallel::photos() == counted, "ready preview decoded again");
  check(again.tile(0, 2, 3).image == slow.tile(0, 2, 3).image &&
            JpegParallel::photos() == counted + 1,
        "detail behind a ready preview");
  // From a preview far smaller than decoders reduce to, to the whole photo,
  // and every size that is shown while zooming in.
  for (const auto &[edge, view] :
       {std::pair{64, QSize(40, 30)}, {256, QSize(200, 150)},
        {2048, QSize(1200, 900)}, {4096, QSize(3000, 3000)}}) {
    QList<QImage> shown[2];
    for (int waited = 0; waited < 2; ++waited) {
      Document::clearSharedPreviews();
      std::function<void(const Info &)> early;
      if (waited)
        early = [](const Info &) {};
      Document document;
      const auto taken = JpegParallel::photos();
      shown[waited].append(
          document.open(path, {}, running, early, edge, view).preview);
      check(JpegParallel::photos() == taken + quint64(waited),
            "who decodes a photo of another size");
      for (int level = 0; level < 5; ++level)
        shown[waited].append(document.tile(level, 0, 0).image);
    }
    for (int i = 0; i < 6; ++i) {
      const auto &one = shown[0].at(i), &all = shown[1].at(i);
      const bool alike = one.size() == all.size() && !one.isNull();
      const double off =
          alike ? difference<quint16>(one.constBits(), all.constBits(),
                                      size_t(one.sizeInBytes()) / 2)
                      .mean
                : 1e9;
      check(off < 500 && (i != 1 || off == 0),
            QString("preview %1, %2: %3x%4 and %5x%6, off by %7")
                .arg(edge)
                .arg(i ? QString("part at level %1").arg(i - 1) : "preview")
                .arg(one.width())
                .arg(one.height())
                .arg(all.width())
                .arg(all.height())
                .arg(off));
    }
  }
}
void damagedJpeg(const QString &directory, const Bytes &rgb) {
  const auto good = jpeg(rgb, W, H, {"420", 2, 2, -1});
  const auto header = [&] {
    const auto path = store(directory + "/good.jpg", good);
    return VImage::jpegload(path.toUtf8().constData());
  }();
  QList<qsizetype> markers;
  for (qsizetype i = 700; i + 1 < good.size(); ++i)
    if (uchar(good[i]) == 0xff && (uchar(good[i + 1]) & 0xf8) == 0xd0)
      markers.append(i);
  check(markers.size() > 100, "fixture has restart markers");
  struct Case {
    QString name;
    QByteArray bytes;
    bool refused; // must be: the markers do not fit the picture
  };
  QList<Case> cases;
  cases.append({"cut short", good.left(good.size() / 2), true});
  cases.append({"no end", good.left(good.size() - 2), true});
  auto change = [&](const QString &name, auto edit) {
    auto bytes = good;
    edit(bytes);
    cases.append({name, bytes, true});
  };
  change("marker missing", [&](QByteArray &b) { b.remove(markers[20], 2); });
  change("rows missing", [&](QByteArray &b) {
    b.remove(markers[16], markers[24] - markers[16]);
  });
  change("marker twice", [&](QByteArray &b) { b.insert(markers[9], b.mid(markers[9], 2)); });
  change("wrong number", [&](QByteArray &b) { b[markers[30] + 1] = char(0xd0); });
  change("other interval", [&](QByteArray &b) {
    const auto at = b.indexOf("\xff\xdd");
    b[at + 5] = char(uchar(b[at + 5]) + 1);
  });
  change("another scan", [&](QByteArray &b) { b[markers[5] + 1] = char(0xda); });
  std::minstd_rand chance(11);
  for (int n = 0; n < 12; ++n) {
    auto bytes = good;
    for (int k = 0; k <= n % 3; ++k) {
      const auto at = qsizetype(chance() % unsigned(good.size() - 800)) + 700;
      bytes[at] = char(chance() & 0xff);
    }
    cases.append({QString("bits changed %1").arg(n), bytes, false});
  }
  for (const auto &c : cases) {
    const auto path = store(directory + "/damaged.jpg", c.bytes);
    const auto photo = JpegParallel::photo(path, header, 4, running);
    const bool given = photo.full.get_image() != nullptr;
    check(!(given && c.refused), "damaged JPEG accepted: " + c.name);
    if (given)
      check(raw(photo.full) == ordinary(path),
            "damaged JPEG looks different: " + c.name);
  }
}
// The cutting itself with thousands of damaged headers and pixels.
void damagedPieces() {
  const int w = 333, h = 270;
  const auto rgb = scenery(w, h);
  std::minstd_rand chance(5);
  int cut = 0;
  for (const auto &kind : {Kind{"420", 2, 2, -1}, Kind{"444", 1, 1, 7}}) {
    const auto good = jpeg(rgb, w, h, kind);
    for (int n = 0; n < 4000; ++n) {
      auto bytes = good;
      for (int k = int(chance() % 4); k > 0; --k) {
        const bool front = chance() % 2;
        const auto at = qsizetype(
            chance() % unsigned(front ? 700 : bytes.size()));
        bytes[at] = char(chance() & 0xff);
      }
      if (chance() % 8 == 0)
        bytes.truncate(qsizetype(chance() % unsigned(bytes.size())));
      // An exact copy, so that a sanitizer sees a read past the end.
      const Bytes exact(bytes.begin(), bytes.end());
      JpegPieces::promising(exact.data(), exact.size());
      const JpegPieces pieces(exact.data(), exact.size(), w, h,
                              int(chance() % 40));
      Bytes out;
      int rows = 0;
      for (size_t i = 0; i < pieces.size(); ++i) {
        check(pieces[i].top == rows && pieces[i].rows > 0, "pieces in a row");
        rows += pieces[i].rows;
        pieces.write(i, out);
        check(out.size() > 100 && out.size() < exact.size() + 100,
              "size of a piece");
      }
      cut += !pieces.empty();
      check(pieces.empty() || rows == h, "pieces cover the picture");
    }
  }
  check(cut > 1000, "enough files were cut");
}
// Long notes in front of the pixels, and things behind them.
void surrounded(const QString &directory, const Bytes &rgb) {
  auto bytes = jpeg(rgb, W, H, {"420", 2, 2, -1});
  auto decoded = [&](const char *name) {
    const auto path = store(directory + "/" + name, bytes);
    const auto photo =
        JpegParallel::photo(path, VImage::jpegload(path.toUtf8().constData()),
                            1, running);
    return photo.full.get_image() && raw(photo.full) == ordinary(path);
  };
  QByteArray note("\xff\xeb\xff\xff", 4);
  note.append(65533, 'x');
  bytes.insert(2, note.repeated(20));
  check(decoded("notes.jpg"), "JPEG with 1.3 MB of notes not by all cores");
  bytes.append(5000000, char(0x11)); // a phone keeps a short film here
  check(decoded("film.jpg"), "JPEG with a film behind it not by all cores");
  bytes.append(qsizetype(W) * H * 3 + 12000000, '\0');
  check(!decoded("padded.jpg"), "JPEG far longer than its pixels read");
}
void cancelled(const QString &directory, const Bytes &rgb) {
  const auto path = store(directory + "/cancel.jpg",
                          jpeg(rgb, W, H, {"444", 1, 1, -1}));
  const auto header = VImage::jpegload(path.toUtf8().constData());
  for (int us : {0, 300, 2000, 5000, 9000}) {
    const auto token = std::make_shared<std::atomic_bool>(us == 0);
    std::thread stop([&] {
      std::this_thread::sleep_for(std::chrono::microseconds(us));
      *token = true;
    });
    QElapsedTimer timer;
    timer.start();
    const auto photo = JpegParallel::photo(path, header, 4, token);
    check(timer.elapsed() < 2000, "cancelling takes too long");
    check(us || !photo.full.get_image(), "cancelled photo decoded");
    stop.join();
  }
}

// ---------------------------------------------------------------- TIFF ---
struct Plain {
  const char *name;
  int bits = 16;
  bool big = false; // most significant byte first
  int perStrip = 1;
  int gap = 0; // bytes between strips
  int orientation = 1;
};
QByteArray tiff(const Bytes &rgb, int w, int h, const Plain &kind) {
  auto put = [&](QByteArray &to, quint32 value, int size) {
    char b[4];
    if (size == 2)
      kind.big ? qToBigEndian(quint16(value), b) : qToLittleEndian(quint16(value), b);
    else
      kind.big ? qToBigEndian(value, b) : qToLittleEndian(value, b);
    to.append(b, size);
  };
  const int strips = (h + kind.perStrip - 1) / kind.perStrip;
  QByteArray out(kind.big ? "MM" : "II"), pixels, offsets, lengths;
  put(out, 42, 2);
  const qsizetype row = qsizetype(w) * 3 * kind.bits / 8;
  // Header, pixels, then the lists and the directory.
  quint32 at = 8;
  for (int s = 0; s < strips; ++s) {
    const int first = s * kind.perStrip, last = std::min(h, first + kind.perStrip);
    put(offsets, at, 4);
    put(lengths, quint32((last - first) * row), 4);
    for (int y = first; y < last; ++y)
      for (int i = 0; i < w * 3; ++i) {
        const uchar v = rgb[size_t(y) * size_t(w) * 3 + size_t(i)];
        if (kind.bits == 8)
          pixels.append(char(v));
        else
          put(pixels, quint32(v) * 257 + quint32((i * 31 + y) % 97), 2);
      }
    pixels.append(kind.gap, char(0x55));
    at += quint32((last - first) * row + kind.gap);
  }
  if (at % 2) {
    pixels.append('\0');
    ++at;
  }
  const quint32 bitsAt = at, offsetsAt = at + 6 + 2, lengthsAt = offsetsAt + quint32(offsets.size()),
                directory = lengthsAt + quint32(lengths.size());
  put(out, directory, 4);
  out += pixels;
  for (int i = 0; i < 4; ++i)
    put(out, quint32(kind.bits), 2);
  out += offsets + lengths;
  const bool single = strips == 1;
  put(out, 11, 2);
  auto field = [&](int tag, int type, quint32 count, quint32 value) {
    put(out, quint32(tag), 2);
    put(out, quint32(type), 2);
    put(out, count, 4);
    if (type == 3 && count == 1) {
      put(out, value, 2);
      put(out, 0, 2);
    } else
      put(out, value, 4);
  };
  field(256, 4, 1, quint32(w));
  field(257, 4, 1, quint32(h));
  field(258, 3, 3, bitsAt);
  field(259, 3, 1, 1);
  field(262, 3, 1, 2);
  field(273, 4, quint32(strips), single ? 8 : offsetsAt);
  field(274, 3, 1, quint32(kind.orientation));
  field(277, 3, 1, 3);
  field(278, 4, 1, quint32(kind.perStrip));
  field(279, 4, quint32(strips), single ? quint32(h * row) : lengthsAt);
  field(284, 3, 1, 1);
  put(out, 0, 4);
  return out;
}
void tiffs(const QString &directory) {
  const int w = 4000, h = 2400;
  const auto rgb = scenery(w, h);
  const Plain kinds[] = {{"16 bit, one strip", 16, false, h},
                         {"16 bit, most significant first", 16, true, h},
                         {"8 bit, a strip per row", 8, false, 1},
                         {"16 bit, strips apart", 16, true, 7, 10},
                         {"turned", 8, false, 100, 0, 6}};
  for (const auto &kind : kinds) {
    const QString name = QString("TIFF %1: ").arg(kind.name);
    const auto path = store(directory + "/plain.tif", tiff(rgb, w, h, kind));
    QImage shown[2];
    const auto before = TiffRows::photos();
    for (int waited = 0; waited < 2; ++waited) {
      Document::clearSharedPreviews();
      Document document;
      std::function<void(const Info &)> early;
      if (waited)
        early = [](const Info &) {};
      const auto info = document.open(path, {}, running, early, 1024, {500, 500});
      shown[waited] = info.preview;
      check(info.size == (kind.orientation == 6 ? QSize(h, w) : QSize(w, h)),
            name + "size");
    }
    check(TiffRows::photos() == before + 1, name + "not read by all cores");
    // The size divides evenly, so both reduce the same way.
    const bool alike = shown[0].size() == shown[1].size();
    const auto off =
        alike ? difference<quint16>(shown[0].constBits(), shown[1].constBits(),
                                    size_t(shown[0].sizeInBytes()) / 2)
              : Difference{1e9, 0};
    check(alike && off.mean < 3,
          name + QString("other preview than libvips, %1").arg(off.mean));
  }
  // Every pixel from its place, also when nothing divides evenly.
  {
    const int ow = 3607, oh = 2411;
    Bytes ramp(size_t(ow) * size_t(oh) * 3);
    for (int y = 0; y < oh; ++y)
      for (int x = 0; x < ow; ++x) {
        auto *p = ramp.data() + (size_t(y) * size_t(ow) + size_t(x)) * 3;
        p[0] = uchar(x * 255 / ow);
        p[1] = uchar(y * 255 / oh);
        p[2] = 128;
      }
    const auto path = store(directory + "/ramp.tif",
                            tiff(ramp, ow, oh, {"ramp", 8, false, 64}));
    const auto header = VImage::tiffload(path.toUtf8().constData());
    const QSize size(902, 602);
    const auto image = TiffRows::reduced(path, header, size, running);
    check(image.get_image() && image.width() == 902 && image.height() == 602,
          "odd TIFF not reduced");
    if (image.get_image()) {
      double worst = 0;
      for (const double f : {0.0, 0.3, 0.7, 1.0}) {
        const int x = int(f * 901), y = int(f * 601);
        const auto pixel = image(x, y);
        // The middle of what the pixel covers; the steps are 257 high.
        worst = std::max({worst,
                          std::abs(pixel[0] - ((x + .5) / 902 * 65535 - 128)),
                          std::abs(pixel[1] - ((y + .5) / 602 * 65535 - 128)),
                          std::abs(pixel[2] - 128 * 257)});
      }
      check(worst < 200, QString("odd TIFF: moved, %1").arg(worst));
    }
  }
}
void damagedTiff(const QString &directory) {
  const int w = 4000, h = 2400;
  const auto rgb = scenery(w, h);
  const auto good = tiff(rgb, w, h, {"strips", 8, false, 24});
  const auto path = store(directory + "/damaged.tif", good);
  const auto header = VImage::tiffload(path.toUtf8().constData());
  const QSize size(1000, 600);
  auto read = [&](const QByteArray &bytes) {
    store(path, bytes);
    return TiffRows::reduced(path, header, size, running);
  };
  const auto reference = raw(read(good));
  check(!reference.isEmpty(), "plain TIFF not read");
  check(!read(good.left(good.size() / 2)).get_image(), "TIFF cut in half read");
  check(!read(good.left(good.size() - 100)).get_image(),
        "TIFF without its directory read");
  const auto cancel = std::make_shared<std::atomic_bool>(true);
  store(path, good);
  check(!TiffRows::reduced(path, header, size, cancel).get_image(),
        "cancelled TIFF read");
  // Behind the pixels: bits, lists of strips, directory.
  const qsizetype notes = 8 + qsizetype(w) * h * 3;
  std::minstd_rand chance(3);
  QFile file(path);
  int given = 0;
  for (int n = 0; n < 1500; ++n) {
    // Only the changed bytes are written: the file has 29 MB.
    check(file.open(QIODevice::ReadWrite), "damaged TIFF opened");
    QList<qsizetype> changed;
    for (int k = int(chance() % 3); k >= 0; --k) {
      const auto at = chance() % 5
                          ? notes + qsizetype(chance() % unsigned(good.size() - notes))
                          : qsizetype(chance() % 8);
      const char value = char(chance() & 0xff);
      file.seek(at);
      file.write(&value, 1);
      changed.append(at);
    }
    file.close();
    given += TiffRows::reduced(path, header, size, running).get_image() != nullptr;
    check(file.open(QIODevice::ReadWrite), "damaged TIFF opened");
    for (const auto at : changed) {
      file.seek(at);
      file.write(good.constData() + at, 1);
    }
    file.close();
  }
  check(raw(TiffRows::reduced(path, header, size, running)) == reference,
        "TIFF differs after it was repaired");
  check(given < 1500, "no damage was noticed");
  // Kinds left to libvips.
  auto image = VImage::new_from_memory(const_cast<uchar *>(rgb.data()), rgb.size(),
                                       w, h, 3, VIPS_FORMAT_UCHAR)
                   .copy(VImage::option()->set("interpretation",
                                               VIPS_INTERPRETATION_sRGB));
  const auto other = directory + "/other.tif";
  auto refuses = [&](const char *name, vips::VOption *options) {
    image.tiffsave(other.toUtf8().constData(), options);
    const auto opened = VImage::tiffload(other.toUtf8().constData());
    check(!TiffRows::reduced(other, opened, size, running).get_image(),
          QString("TIFF %1 taken for a plain one").arg(name));
  };
  refuses("compressed", VImage::option()->set(
                            "compression", VIPS_FOREIGN_TIFF_COMPRESSION_DEFLATE));
  refuses("tiled", VImage::option()->set("tile", true));
}
} // namespace
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (VIPS_INIT(argv[0]))
    return 2;
  vips_cache_set_max(0);
  g_log_set_default_handler(
      [](const gchar *, GLogLevelFlags, const gchar *, gpointer) {}, nullptr);
  damagedPieces();
  QTemporaryDir directory;
  // The test does not depend on how much memory is free just now.
  const auto plenty = store(directory.path() + "/meminfo",
                            "MemTotal: 32000000 kB\nMemAvailable: 20000000 kB\n");
  [[maybe_unused]] const auto little = store(directory.path() + "/little",
                            "MemTotal: 32000000 kB\nMemAvailable: 900000 kB\n");
  qputenv("PRISM_MEMINFO", plenty.toUtf8());
  if (QThread::idealThreadCount() < 2) {
    std::puts("SKIP: one core");
    return failures ? 1 : 77;
  }
  tiffs(directory.path());
  damagedTiff(directory.path());
  {
    const auto rgb = scenery(W, H);
    pictures(directory.path(), rgb);
    opened(directory.path(), rgb);
    damagedJpeg(directory.path(), rgb);
    surrounded(directory.path(), rgb);
    cancelled(directory.path(), rgb);
    const auto path = directory.path() + "/good.jpg";
    auto taken = [&](const QString &meminfo) {
      qputenv("PRISM_MEMINFO", meminfo.toUtf8());
      return JpegParallel::photo(
                 path, VImage::jpegload(path.toUtf8().constData()), 1, running)
                 .full.get_image() != nullptr;
    };
    check(taken("/nonexistent"), "nothing known of free memory, as on BSD");
#ifdef __linux__
    check(!taken(little), "whole photo although memory is short");
#endif
  }
  if (!failures)
    std::puts("PASS: JPEG and TIFF by all cores");
  return failures ? 1 : 0;
}

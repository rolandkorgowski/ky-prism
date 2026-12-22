// Video thumbnails through sandboxed ffmpeg/ffprobe children: every listed
// container gives an upright thumbnail with its duration; files that are not
// videos are refused before any parser sees them; a hanging, flooding or
// failing tool is stopped without holding up photo thumbnails. Fixtures are
// written at run time with ffmpeg; without ffmpeg the test is skipped (77).
#include "media_types.h"
#include "thumbnail_cache.h"
#include "thumbnail_disk.h"
#include "video_source.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <QtConcurrent>
#include <algorithm>
#include <cstdio>
#include <sys/stat.h>
#include <vips/vips8>

namespace {
int failures = 0;
void check(bool ok, const QString &what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.toUtf8().constData());
    ++failures;
  }
}
VideoSource::Token token() {
  return std::make_shared<std::atomic_bool>(false);
}
bool encode(const QString &ffmpeg, const QStringList &arguments) {
  QProcess p;
  p.setProcessChannelMode(QProcess::ForwardedErrorChannel);
  p.start(ffmpeg, QStringList{"-nostdin", "-v", "error", "-y"} + arguments);
  return p.waitForFinished(60000) && p.exitStatus() == QProcess::NormalExit &&
         p.exitCode() == 0;
}
QString script(const QString &dir, const QString &name, const QString &body) {
  const QString path = dir + "/" + name;
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly))
    return {};
  file.write(("#!/bin/sh\n" + body + "\n").toUtf8());
  file.close();
  file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
  return path;
}
// Children of this process that are still alive (Linux only; elsewhere 0).
int liveChildren() {
  int count = 0;
#ifdef __linux__
  QDirIterator tasks("/proc/self/task", QDir::Dirs | QDir::NoDotAndDotDot);
  while (tasks.hasNext()) {
    QFile children(tasks.next() + "/children");
    if (children.open(QIODevice::ReadOnly)) {
      const auto pids = children.readAll().simplified().split(' ');
      count += int(std::count_if(pids.begin(), pids.end(),
                                 [](const QByteArray &pid) { return !pid.isEmpty(); }));
    }
  }
#endif
  return count;
}
// Whether any process on the system runs `sleep <mark>` (Linux only).
bool running(const QByteArray &mark) {
#ifdef __linux__
  QDirIterator processes("/proc", QDir::Dirs | QDir::NoDotAndDotDot);
  while (processes.hasNext()) {
    QFile command(processes.next() + "/cmdline");
    if (command.open(QIODevice::ReadOnly) &&
        command.readAll().contains(QByteArray("sleep\0", 6) + mark))
      return true;
  }
#else
  Q_UNUSED(mark);
#endif
  return false;
}
// Waits for the cache to finish a request (thumbnail or failure).
QImage await(ThumbnailCache &cache, const QString &path, int ms,
             qint64 *duration = nullptr) {
  const QFileInfo info(path);
  QElapsedTimer clock;
  clock.start();
  while (clock.elapsed() < ms) {
    auto image = cache.request(info.absoluteFilePath(), info.size(),
                               info.lastModified().toMSecsSinceEpoch(),
                               duration);
    if (!image.isNull())
      return image;
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    QThread::msleep(5);
  }
  return {};
}
// Asks until the cache has nothing left to do for it: the thumbnail, or null
// once it failed (without waiting out `ms` as await() does).
QImage finish(ThumbnailCache &cache, const QString &path, int ms) {
  const QFileInfo info(path);
  auto ask = [&] {
    return cache.request(info.absoluteFilePath(), info.size(),
                         info.lastModified().toMSecsSinceEpoch());
  };
  auto image = ask();
  QElapsedTimer clock;
  clock.start();
  while (image.isNull() && cache.busy() && clock.elapsed() < ms) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    QThread::msleep(5);
    image = ask();
  }
  return image;
}
VideoSource::Failure failureOf(const QString &path, int budgetMs = 8000) {
  try {
    VideoSource::thumbnail(path, 128, token(), budgetMs);
  } catch (const VideoSource::Error &e) {
    return e.kind;
  } catch (const std::exception &) {
  }
  return VideoSource::Failure::Other;
}
} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (VIPS_INIT(argv[0]))
    return 2;
  const QString ffmpeg = VideoSource::ffmpeg(), ffprobe = VideoSource::ffprobe();
  if (ffmpeg.isEmpty() || ffprobe.isEmpty()) {
    std::puts("SKIP: brak ffmpeg/ffprobe");
    return 77;
  }
  QTemporaryDir tmp;
  const QString dir = tmp.path();
  QStringList skipped;

  // --- the shared list of types ----------------------------------------
  for (const char *name : {"a.mp4", "b.MOV", "c.mpeg", "d.mpg", "e.mkv",
                           "f.webm", "g.avi", "h.WMV", "i.3gp", "j.m4v"})
    check(MediaTypes::isVideo(name) && !MediaTypes::isPhoto(name) &&
              MediaTypes::isMedia(name) &&
              MediaTypes::mediaPattern().match(name).hasMatch(),
          QString("video type: ") + name);
  for (const char *name : {"a.jpg", "b.HEIC", "c.cr3", "d.avif"})
    check(!MediaTypes::isVideo(name) && MediaTypes::isPhoto(name) &&
              MediaTypes::mediaPattern().match(name).hasMatch(),
          QString("photo type: ") + name);
  check(!MediaTypes::isMedia("notes.txt") && !MediaTypes::isMedia("mp4") &&
            !MediaTypes::isVideo("dir.mp4/file") &&
            !MediaTypes::mediaPattern().match("x.mp4.txt").hasMatch(),
        "other names are not media");
  check(VideoSource::durationText(7400) == "0:07" &&
            VideoSource::durationText(754000) == "12:34" &&
            VideoSource::durationText(3723000) == "1:02:03" &&
            VideoSource::durationText(-1).isEmpty(),
        "duration text");
  check(VideoSource::seekPoint(-1) == 0 && VideoSource::seekPoint(1500) == 0 &&
            VideoSource::seekPoint(4000) == 1000 &&
            VideoSource::seekPoint(120000) == 12000 &&
            VideoSource::seekPoint(36000000) == 30000,
        "seek point");

  // --- fixtures: 4 s, 320×180 (a 3:2 frame for H.263) --------------------
  const QStringList source{"-f", "lavfi", "-i",
                           "testsrc2=size=320x180:rate=25:duration=4"};
  struct Fixture {
    QString name;
    QStringList codec;
    QSize size;
  };
  const QList<Fixture> fixtures{
      {"clip.mp4", {"-c:v", "mpeg4", "-g", "25"}, {320, 180}},
      {"clip.m4v", {"-c:v", "mpeg4", "-f", "mp4"}, {320, 180}},
      {"clip.mov", {"-c:v", "mpeg4"}, {320, 180}},
      {"clip.mkv", {"-c:v", "mpeg4", "-g", "1000"}, {320, 180}}, // 1 keyframe
      {"clip.webm", {"-c:v", "libvpx", "-b:v", "300k"}, {320, 180}},
      {"clip.avi", {"-c:v", "mpeg4"}, {320, 180}},
      {"clip.wmv", {"-c:v", "wmv2"}, {320, 180}},
      {"clip.mpeg", {"-c:v", "mpeg2video", "-f", "mpeg"}, {320, 180}},
      {"clip.mpg", {"-c:v", "mpeg1video", "-f", "mpeg"}, {320, 180}},
      {"clip.3gp", {"-c:v", "h263", "-vf", "scale=176:144,setsar=1"}, {176, 144}},
  };
  QStringList videos;
  for (const auto &f : fixtures) {
    const QString path = dir + "/" + f.name;
    if (encode(ffmpeg, source + f.codec + QStringList{"-an", path}))
      videos << path;
    else
      skipped << f.name + " (koder)";
  }
  const QString rotated = dir + "/rotated.mp4";
  if (!videos.contains(dir + "/clip.mp4") ||
      !encode(ffmpeg, {"-display_rotation", "90", "-i", dir + "/clip.mp4",
                       "-c", "copy", rotated}))
    skipped << "rotated.mp4";
  // DVD-like: 360×240 stored, 16:9 shown.
  const QString anamorphic = dir + "/anamorphic.mpg";
  if (!encode(ffmpeg, source + QStringList{"-vf", "scale=360:240", "-aspect",
                                           "16:9", "-c:v", "mpeg2video", "-f",
                                           "mpeg", "-an", anamorphic}))
    skipped << "anamorphic.mpg";

  // Fields (camcorders, TV): the player deinterlaces them (see
  // VideoPlayer::Options::interlaced).
  const QString fields = dir + "/fields.mpg";
  if (encode(ffmpeg, source + QStringList{"-c:v", "mpeg2video", "-flags", "+ildct+ilme",
                                          "-top", "1", "-f", "mpeg", "-an", fields}) &&
      videos.contains(dir + "/clip.mp4")) {
    try {
      check(VideoSource::probe(fields, token()).interlaced,
            "interlaced MPEG-2: probe reports fields");
      check(!VideoSource::probe(dir + "/clip.mp4", token()).interlaced,
            "progressive MP4: probe reports no fields");
    } catch (const std::exception &e) {
      check(false, QString("interlaced probe: ") + e.what());
    }
  } else {
    skipped << "fields.mpg";
  }

  // --- every container: checked, probed, thumbnailed ---------------------
  for (const auto &path : videos) {
    const auto name = QFileInfo(path).fileName();
    const QFileInfo before(path);
    check(VideoSource::checkFile(path).isEmpty(),
          name + ": recognised: " + VideoSource::checkFile(path));
    try {
      const auto thumb = VideoSource::thumbnail(path, 512, token());
      const QSize expected =
          std::find_if(fixtures.begin(), fixtures.end(), [&](const Fixture &f) {
            return f.name == name;
          })->size;
      check(thumb.image.format() == QImage::Format_RGBA8888 &&
                thumb.image.size() == expected,
            name + QString(": thumbnail %1x%2")
                       .arg(thumb.image.width())
                       .arg(thumb.image.height()));
      check(std::abs(thumb.durationMs - 4000) <= 200,
            name + QString(": duration %1 ms").arg(thumb.durationMs));
      // testsrc2: not a flat frame.
      const auto image = thumb.image;
      check(image.pixel(10, 10) != image.pixel(image.width() / 2,
                                                image.height() / 2),
            name + ": real picture");
    } catch (const std::exception &e) {
      check(false, name + ": " + e.what());
    }
    const QFileInfo after(path);
    check(after.size() == before.size() &&
              after.lastModified() == before.lastModified(),
          name + ": file untouched");
  }
  if (QFileInfo::exists(rotated)) {
    try {
      const auto thumb = VideoSource::thumbnail(rotated, 512, token());
      check(thumb.image.size() == QSize(180, 320),
            QString("rotated phone video: portrait thumbnail %1x%2")
                .arg(thumb.image.width())
                .arg(thumb.image.height()));
    } catch (const std::exception &e) {
      check(false, QString("rotated: ") + e.what());
    }
  }
  if (QFileInfo::exists(anamorphic)) {
    try {
      const auto thumb = VideoSource::thumbnail(anamorphic, 512, token());
      const double aspect =
          double(thumb.image.width()) / std::max(1, thumb.image.height());
      check(std::abs(aspect - 16.0 / 9.0) < 0.05,
            QString("anamorphic: shown 16:9 (%1x%2)")
                .arg(thumb.image.width())
                .arg(thumb.image.height()));
    } catch (const std::exception &e) {
      check(false, QString("anamorphic: ") + e.what());
    }
  }
  // Names a shell or ffmpeg could misread.
  if (videos.contains(dir + "/clip.mp4"))
    for (const QString name : {"-y.mp4", "a:b.mp4", "%d frame.mp4",
                               "zażółć gęślą jaźń.mp4", "$(touch x).mp4"}) {
      const QString path = dir + "/" + name;
      QFile::copy(dir + "/clip.mp4", path);
      try {
        check(!VideoSource::thumbnail(path, 128, token()).image.isNull(),
              "odd name: " + name);
      } catch (const std::exception &e) {
        check(false, "odd name: " + name + ": " + e.what());
      }
    }
  check(!QFileInfo::exists(dir + "/x"), "no command ran from a name");

  // --- files that are not videos never reach ffmpeg ----------------------
  auto write = [&](const QString &name, const QByteArray &bytes) {
    QFile file(dir + "/" + name);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
      check(false, "fixture written: " + name);
    return dir + "/" + name;
  };
  for (const auto &[name, bytes] :
       QList<QPair<QString, QByteArray>>{
           {"empty.mp4", {}},
           {"text.mp4", "just some text, not a movie\n"},
           {"playlist.mp4",
            "#EXTM3U\n#EXT-X-TARGETDURATION:10\n#EXTINF:10,\n"
            "http://127.0.0.1:9/segment.ts\n#EXT-X-ENDLIST\n"},
           {"dash.mkv", "<?xml version=\"1.0\"?><MPD></MPD>"},
           {"concat.avi", "ffconcat version 1.0\nfile '/etc/passwd'\n"}}) {
    const auto path = write(name, bytes);
    check(!VideoSource::checkFile(path).isEmpty(), name + ": refused");
    bool threw = false;
    try {
      VideoSource::thumbnail(path, 128, token());
    } catch (const std::exception &) {
      threw = true;
    }
    check(threw, name + ": no thumbnail");
  }
  QDir(dir).mkdir("folder.mp4");
  check(!VideoSource::checkFile(dir + "/folder.mp4").isEmpty(),
        "a directory is refused");
  const QString fifo = dir + "/pipe.mp4";
  if (::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0) {
    QElapsedTimer clock;
    clock.start();
    check(!VideoSource::checkFile(fifo).isEmpty() && clock.elapsed() < 500,
          "a FIFO is refused at once");
  } else
    skipped << "FIFO";
  // Cut in half: refused or failed, never hung or crashed.
  if (videos.contains(dir + "/clip.mp4")) {
    QFile whole(dir + "/clip.mp4");
    const auto bytes = whole.open(QIODevice::ReadOnly) ? whole.readAll()
                                                       : QByteArray();
    const auto truncated = write("truncated.mp4", bytes.left(bytes.size() / 3));
    QElapsedTimer clock;
    clock.start();
    try {
      VideoSource::thumbnail(truncated, 128, token());
    } catch (const std::exception &) {
    }
    check(clock.elapsed() < 5000, "truncated file: finishes quickly");
  }

  // --- disk records -------------------------------------------------------
  {
    const QString cache = dir + "/disk";
    // Opaque pictures are kept as JPEG: close, not equal.
    const auto close = [](const QImage &a, const QImage &b, double mean) {
      if (a.isNull() || a.size() != b.size() || a.format() != b.format())
        return false;
      qint64 sum = 0;
      for (int y = 0; y < a.height(); ++y)
        for (int x = 0; x < a.width() * 4; ++x) {
          const int off = a.constScanLine(y)[x] - b.constScanLine(y)[x];
          if (x % 4 == 3 && off)
            return false;
          sum += std::abs(off);
        }
      return double(sum) <= mean * a.width() * a.height() * 3;
    };
    const auto recordOf = [&cache](const char *magic) {
      QByteArray found;
      for (const auto &entry : QDir(cache).entryInfoList({"*.kthumb"})) {
        QFile file(entry.absoluteFilePath());
        if (file.open(QIODevice::ReadOnly))
          if (const auto bytes = file.readAll(); bytes.startsWith(magic))
            found = bytes;
      }
      return found;
    };
    QImage pixels(40, 30, QImage::Format_RGBA8888);
    pixels.fill(QColor(10, 200, 30));
    ThumbnailDisk::writeVideo(cache, "v", pixels, 123456);
    ThumbnailDisk::write(cache, "p", pixels);
    qint64 duration = 0;
    check(close(ThumbnailDisk::readVideo(cache, "v", &duration), pixels, 2) &&
              duration == 123456,
          "video record: pixels and duration");
    check(ThumbnailDisk::read(cache, "v").isNull() &&
              ThumbnailDisk::readVideo(cache, "p", &duration).isNull() &&
              duration == -1 && close(ThumbnailDisk::read(cache, "p"), pixels, 2),
          "photo and video records never mix");
    ThumbnailDisk::writeVideo(cache, "unknown", pixels, -1);
    check(!ThumbnailDisk::readVideo(cache, "unknown", &duration).isNull() &&
              duration == -1,
          "unknown duration kept");
    // A flipped duration byte fails the checksum.
    for (const auto &entry : QDir(cache).entryInfoList({"*.kthumb"})) {
      QFile file(entry.absoluteFilePath());
      if (!file.open(QIODevice::ReadWrite))
        continue;
      auto bytes = file.readAll();
      if (bytes.startsWith("KYTHV002")) {
        bytes[60] = char(bytes[60] ^ 0x40);
        file.seek(0);
        file.write(bytes);
      }
    }
    check(ThumbnailDisk::readVideo(cache, "v", &duration).isNull() &&
              close(ThumbnailDisk::read(cache, "p"), pixels, 2),
          "corrupt video record refused, photo record intact");

    // The size and quality of a picture with some detail in it.
    const auto path = [&cache](const QString &key) {
      return cache + '/' +
             QString::fromLatin1(
                 QCryptographicHash::hash(("ky-prism-thumb-v3/" + key).toUtf8(),
                                          QCryptographicHash::Sha256)
                     .toHex()) +
             ".kthumb";
    };
    const auto put = [&path](const QString &key, const QByteArray &bytes) {
      QFile file(path(key));
      return file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
             file.write(bytes) == bytes.size();
    };
    QImage picture(512, 341, QImage::Format_RGBA8888);
    for (int y = 0; y < picture.height(); ++y)
      for (int x = 0; x < picture.width(); ++x)
        picture.setPixelColor(x, y, QColor((x * 255) / 511, (y * 255) / 340,
                                           128 + (x / 16 + y / 16) % 2 * 40));
    ThumbnailDisk::write(cache, "small", picture);
    const auto small = recordOf("KYTHM004");
    QFile stored(path("small"));
    check(stored.open(QIODevice::ReadOnly) &&
              stored.readAll().startsWith("KYTHM004") &&
              stored.size() < 100 * 1024,
          "an opaque thumbnail takes little room on disk");
    stored.close();
    check(close(ThumbnailDisk::read(cache, "small"), picture, 4),
          "an opaque thumbnail comes back close to the original");

    // Transparency is kept exactly.
    QImage glass = picture;
    for (int y = 0; y < glass.height(); ++y)
      glass.scanLine(y)[4 * y + 3] = uchar(y);
    ThumbnailDisk::write(cache, "glass", glass);
    ThumbnailDisk::writeVideo(cache, "glass-v", glass, 77);
    check(ThumbnailDisk::read(cache, "glass") == glass &&
              ThumbnailDisk::read(cache, "glass") == glass &&
              recordOf("KYTHM003").size() > 0 &&
              ThumbnailDisk::readVideo(cache, "glass-v", &duration) == glass &&
              duration == 77,
          "transparent thumbnails stay exact");

    // Records written by versions up to 0.19.2: read exactly, then kept small.
    const auto old = [](const QImage &image, const qint64 *ms) {
      const auto big = [](QByteArray &out, auto n) {
        const auto value = qToBigEndian(n);
        out.append(reinterpret_cast<const char *>(&value), sizeof(value));
      };
      const QByteArray raw(reinterpret_cast<const char *>(image.constBits()),
                           image.sizeInBytes());
      const auto packed = qCompress(raw, 1).mid(4);
      QByteArray tail;
      if (ms)
        big(tail, *ms);
      QByteArray out(ms ? "KYTHV001" : "KYTHM003", 8);
      big(out, quint32(image.width()));
      big(out, quint32(image.height()));
      big(out, quint32(raw.size()));
      big(out, quint32(packed.size()));
      return out + QCryptographicHash::hash(raw + tail,
                                            QCryptographicHash::Sha256) +
             tail + packed;
    };
    const qint64 length = 4321;
    check(put("old", old(picture, nullptr)) && put("old-v", old(picture, &length)),
          "records of an older version, written by hand");
    const auto before = QFileInfo(path("old")).size();
    check(ThumbnailDisk::read(cache, "old") == picture &&
              ThumbnailDisk::readVideo(cache, "old-v", &duration) == picture &&
              duration == length,
          "records of an older version still read, exactly");
    check(QFileInfo(path("old")).size() < before &&
              close(ThumbnailDisk::read(cache, "old"), picture, 4) &&
              close(ThumbnailDisk::readVideo(cache, "old-v", &duration), picture, 4) &&
              duration == length,
          "and are small from then on");

    // Damage anywhere is refused: before the decoder, or by it.
    int accepted = 0;
    for (qsizetype i = 0; i < small.size(); i += i < 80 ? 1 : 997) {
      auto bytes = small;
      bytes[i] = char(bytes[i] ^ 0x10);
      put("bad", bytes);
      accepted += !ThumbnailDisk::read(cache, "bad").isNull();
    }
    for (const qsizetype cut : {0, 7, 55, 56, 57, 200, int(small.size()) - 1}) {
      put("bad", small.first(cut));
      accepted += !ThumbnailDisk::read(cache, "bad").isNull();
    }
    const auto signedAgain = [](QByteArray bytes) {
      const auto sum = QCryptographicHash::hash(bytes.first(24) + bytes.mid(56),
                                                QCryptographicHash::Sha256);
      return bytes.replace(24, 32, sum);
    };
    auto wrongSize = small; // a valid sum, but the JPEG has another width
    wrongSize[11] = char(wrongSize[11] ^ 1);
    auto noise = small;
    for (qsizetype i = 56; i < noise.size(); ++i)
      noise[i] = char(i * 31);
    for (const auto &bytes : {wrongSize, noise}) {
      put("bad", signedAgain(bytes));
      accepted += !ThumbnailDisk::read(cache, "bad").isNull();
    }
    check(put("bad", signedAgain(small)) &&
              !ThumbnailDisk::read(cache, "bad").isNull() && !accepted,
          "damaged thumbnail records are refused");

    // The directory stays within its limit; the oldest records go first.
    const QString full = dir + "/full";
    QDir().mkpath(full);
    qputenv("PRISM_THUMB_DISK_MIB", "16");
    const auto held = [&full] {
      qint64 sum = 0;
      for (const auto &entry : QDir(full).entryInfoList({"*.kthumb"}))
        sum += entry.size();
      return sum;
    };
    const auto start = QDateTime::currentDateTime().addDays(-1);
    for (int i = 0; i < 40; ++i) {
      QFile file(full + QString("/%1.kthumb").arg(i, 2, 10, QChar('0')));
      if (file.open(QIODevice::WriteOnly)) {
        file.resize(1024 * 1024);
        file.setFileTime(start.addSecs(i), QFileDevice::FileModificationTime);
      }
    }
    ThumbnailDisk::write(full, "new", picture);
    check(held() <= 16 * 1024 * 1024 && held() > 12 * 1024 * 1024 &&
              !QFile::exists(full + "/00.kthumb") &&
              QFile::exists(full + "/39.kthumb") &&
              !ThumbnailDisk::read(full, "new").isNull(),
          "a full directory loses its oldest records only");
    // What is written afterwards is counted without listing the directory.
    for (int y = 0; y < glass.height(); ++y)
      for (int x = 0; x < glass.width() * 4; ++x)
        glass.scanLine(y)[x] = uchar((x * 7919 + y * 104729) >> 3);
    for (int i = 0; i < 40; ++i)
      ThumbnailDisk::write(full, QString("more-%1").arg(i), glass);
    check(held() <= 17 * 1024 * 1024 &&
              ThumbnailDisk::read(full, "more-39") == glass,
          "and stays within the limit as more is written");
    qunsetenv("PRISM_THUMB_DISK_MIB");
  }

  // --- remembered failures -----------------------------------------------
  {
    const QString cache = dir + "/failures";
    const QByteArray tools = "ffmpeg 1", other = "ffmpeg 2";
    const qint64 now = QDateTime::currentSecsSinceEpoch(), day = 24 * 3600;
    check(!ThumbnailDisk::videoFailed(cache, "k", tools), "nothing remembered at first");
    ThumbnailDisk::recordVideoFailure(cache, "k", tools, false);
    check(ThumbnailDisk::videoFailed(cache, "k", tools), "a broken file is remembered");
    check(!ThumbnailDisk::videoFailed(cache, "k", other), "other tools try it again");
    check(!ThumbnailDisk::videoFailed(cache, "k2", tools), "only that file is remembered");
    check(ThumbnailDisk::videoFailed(cache, "k", tools, now + 29 * day) &&
              !ThumbnailDisk::videoFailed(cache, "k", tools, now + 31 * day),
          "remembered for 30 days");
    check(!ThumbnailDisk::videoFailed(cache, "k", tools, now - 2 * day),
          "a record from the future is not trusted");
    // A time limit counts from its second time: a busy disk or machine never
    // marks a good file at once.
    ThumbnailDisk::recordVideoFailure(cache, "slow", tools, true);
    check(!ThumbnailDisk::videoFailed(cache, "slow", tools), "one time limit: tried again");
    ThumbnailDisk::recordVideoFailure(cache, "slow", tools, true);
    check(ThumbnailDisk::videoFailed(cache, "slow", tools), "two time limits: remembered");
    ThumbnailDisk::forgetVideoFailure(cache, "slow");
    check(!ThumbnailDisk::videoFailed(cache, "slow", tools), "a success forgets the failure");
    ThumbnailDisk::recordVideoFailure(cache, "old", tools, true, now - 40 * day);
    ThumbnailDisk::recordVideoFailure(cache, "old", tools, true);
    check(!ThumbnailDisk::videoFailed(cache, "old", tools),
          "an expired time limit does not count");
    // A flipped byte fails the checksum; the file is tried again.
    int flipped = 0;
    for (const auto &entry : QDir(cache).entryInfoList({"*.kthumb"})) {
      QFile file(entry.absoluteFilePath());
      if (!file.open(QIODevice::ReadWrite))
        continue;
      auto bytes = file.readAll();
      if (bytes.startsWith("KYTHF001") && bytes.size() == 84) {
        bytes[17] = char(bytes[17] ^ 0x01);
        file.seek(0);
        file.write(bytes);
        ++flipped;
      }
    }
    check(flipped > 0 && !ThumbnailDisk::videoFailed(cache, "k", tools),
          "corrupt failure record refused");
    check(!ThumbnailDisk::videoFailed({}, "k", tools), "no disk cache: nothing remembered");
  }

  // --- misbehaving tools --------------------------------------------------
  const QString bin = dir + "/bin";
  QDir().mkpath(bin);
  const QString clip = videos.value(0);
  auto timed = [&](const QString &tool, int timeoutMs, const char *what,
                   bool expectThrow = true) {
    VideoSource::setTools(tool, tool);
    QElapsedTimer clock;
    clock.start();
    bool threw = false;
    QImage image;
    try {
      image = VideoSource::frame(clip, {}, 128, 0, token(), timeoutMs);
    } catch (const std::exception &) {
      threw = true;
    }
    check(threw == expectThrow && image.isNull(),
          QString(what) + ": refused");
    return clock.elapsed();
  };
  if (!clip.isEmpty()) {
    check(timed(script(bin, "hang", "exec sleep 30"), 300, "hanging tool") <
              1500,
          "hanging tool: stopped at its time limit");
    // A tool that leaves a grandchild holding the pipe: the whole group dies.
    check(timed(script(bin, "fork", "sleep 41.27 &\nsleep 41.27"), 300,
                "forking tool") < 1500,
          "forking tool: stopped with its children");
    QThread::msleep(50);
    check(!running("41.27"), "forking tool: no orphan left running");
    check(timed(script(bin, "flood", "exec cat /dev/zero"), 5000,
                "flooding tool") < 2000,
          "flooding tool: stopped at the output limit");
    timed(script(bin, "fail", "exit 3"), 2000, "failing tool");
    timed(script(bin, "huge", "printf 'P6\\n9999 9999\\n255\\n'"), 2000,
          "oversized frame", false);
    timed(script(bin, "bad", "printf 'P6\\n4 4\\n255\\nshort'"), 2000,
          "short frame", false);
    // No files: the size limit stops any write (the file stays empty).
    const QString trap = dir + "/written-by-tool";
    timed(script(bin, "writer", "printf data > '" + trap + "'"), 2000,
          "writing tool");
    check(QFileInfo(trap).size() == 0, "tool cannot write files");
    // Cancel from another thread: returns within a polling interval.
    VideoSource::setTools(bin + "/hang", bin + "/hang");
    auto cancel = token();
    auto future = QtConcurrent::run([cancel] {
      QThread::msleep(150);
      cancel->store(true);
    });
    QElapsedTimer clock;
    clock.start();
    try {
      VideoSource::frame(clip, {}, 128, 0, cancel, 10000);
    } catch (const std::exception &) {
    }
    future.waitForFinished();
    check(clock.elapsed() < 600, QString("cancel: stopped in %1 ms")
                                     .arg(clock.elapsed()));
    // One time limit for the whole file: a probe that answers and a frame
    // that never comes (nor its retry) end together at the limit.
    script(bin, "slowframe",
           "case \"$*\" in *show_entries*) printf '{\"format\":{\"duration\":"
           "\"10.0\",\"format_name\":\"mov\"},\"streams\":[{\"codec_name\":"
           "\"h264\",\"width\":64,\"height\":48}]}' ;; *) exec sleep 30 ;; esac");
    VideoSource::setTools(bin + "/slowframe", bin + "/slowframe");
    clock.restart();
    check(failureOf(clip, 1500) == VideoSource::Failure::Slow,
          "time limit: a slow failure");
    check(clock.elapsed() < 2500,
          QString("one time limit per file: %1 ms").arg(clock.elapsed()));
    VideoSource::setTools(bin + "/fail", bin + "/fail");
    check(failureOf(clip) == VideoSource::Failure::Content,
          "a tool's own error belongs to the file");
    VideoSource::setTools({}, {});
    check(failureOf(clip) == VideoSource::Failure::Other,
          "a missing tool is never the file's fault");
    VideoSource::setTools(ffmpeg, ffprobe);
    {
      QFile text(dir + "/refused-note.mp4");
      check(text.open(QIODevice::WriteOnly) && text.write("just text\n") > 0,
            "refused fixture");
    }
    check(failureOf(dir + "/refused-note.mp4") == VideoSource::Failure::Other,
          "a refused file is cheap to check again: not remembered");
    QThread::msleep(50);
    check(liveChildren() == 0, "no tool process left behind");
  }

  // --- the cache: videos in their own lane --------------------------------
  {
    qputenv("PRISM_THUMB_CACHE_DIR", (dir + "/cache").toUtf8());
    QImage photo(64, 48, QImage::Format_RGB888);
    photo.fill(QColor(200, 40, 40));
    const QString png = dir + "/photo.png";
    check(photo.save(png), "photo fixture saved");
    VideoSource::setTools(ffmpeg, ffprobe);
    {
      ThumbnailCache cache;
      cache.setActive(true);
      for (const auto &path : videos) {
        qint64 duration = -1;
        const auto image = await(cache, path, 15000, &duration);
        check(!image.isNull() && std::abs(duration - 4000) <= 200,
              "cache: " + QFileInfo(path).fileName());
      }
    }
    // A second cache reads the duration back from disk, no ffmpeg needed.
    VideoSource::setTools(bin + "/fail", bin + "/fail");
    if (!videos.isEmpty()) {
      ThumbnailCache cache;
      cache.setActive(true);
      qint64 duration = -1;
      check(!await(cache, videos.first(), 5000, &duration).isNull() &&
                std::abs(duration - 4000) <= 200,
            "cache: duration from the disk record");
    }
    // Hanging videos fill the video lane; the photo still arrives at once and
    // closing the cache does not wait for the tools.
    VideoSource::setTools(bin + "/hang", bin + "/hang");
    {
      auto cache = std::make_unique<ThumbnailCache>();
      cache->setActive(true);
      QStringList stuck;
      for (int i = 0; i < 6; ++i) {
        const QString path = dir + QString("/stuck%1.mp4").arg(i);
        QFile::copy(videos.value(0), path);
        stuck << path;
        const QFileInfo info(path);
        cache->request(info.absoluteFilePath(), info.size(),
                       info.lastModified().toMSecsSinceEpoch());
      }
      QCoreApplication::processEvents();
      QThread::msleep(100);
      QElapsedTimer clock;
      clock.start();
      check(!await(*cache, png, 5000).isNull() && clock.elapsed() < 2000,
            QString("photo not held up by hanging videos (%1 ms)")
                .arg(clock.elapsed()));
      check(cache->busy(), "videos still pending");
      clock.restart();
      cache.reset();
      check(clock.elapsed() < 1000,
            QString("cache closed in %1 ms with tools hanging")
                .arg(clock.elapsed()));
      QThread::msleep(50);
      check(liveChildren() == 0, "no tool left after closing the cache");
    }
    // A broken file costs its tools once: later sessions (new caches) and
    // other windows read the remembered failure instead of starting them;
    // other tools (an upgrade, new codec libraries) try it again.
    if (!videos.isEmpty()) {
      // Counted with directories: the tools may not write files.
      const QString starts = dir + "/starts";
      QDir().mkpath(starts);
      const QString broken = dir + "/broken-once.mp4";
      QFile::copy(videos.first(), broken);
      const QString body = "mkdir '" + starts + "/'$$\nexit 3";
      VideoSource::setTools(script(bin, "counted", body), script(bin, "counted", body));
      auto started = [&] {
        return int(QDir(starts).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size());
      };
      for (int session = 0; session < 3; ++session) {
        ThumbnailCache cache;
        cache.setActive(true);
        check(finish(cache, broken, 5000).isNull() && !cache.busy(),
              "broken video: no thumbnail");
      }
      check(started() == 1, QString("broken video: tools started %1 time(s) in "
                                    "three sessions").arg(started()));
      VideoSource::setTools(script(bin, "counted2", body), script(bin, "counted2", body));
      {
        ThumbnailCache cache;
        cache.setActive(true);
        finish(cache, broken, 5000);
      }
      check(started() == 2, "new tools try the broken video again");
      // A cancelled job is never remembered.
      VideoSource::setTools(bin + "/hang", bin + "/hang");
      const QString cancelledFile = dir + "/cancelled.mp4";
      QFile::copy(videos.first(), cancelledFile);
      {
        ThumbnailCache cache;
        cache.setActive(true);
        const QFileInfo info(cancelledFile);
        cache.request(info.absoluteFilePath(), info.size(),
                      info.lastModified().toMSecsSinceEpoch());
        QCoreApplication::processEvents();
        QThread::msleep(200);
      }
      VideoSource::setTools(ffmpeg, ffprobe);
      {
        ThumbnailCache cache;
        cache.setActive(true);
        check(!await(cache, cancelledFile, 15000).isNull(),
              "a cancelled video is tried again later");
      }
    }
    // Without ffmpeg nothing is queued for videos.
    VideoSource::setTools({}, {});
    {
      ThumbnailCache cache;
      cache.setActive(true);
      const QFileInfo info(videos.value(0, png));
      if (MediaTypes::isVideo(info.fileName())) {
        cache.request(info.absoluteFilePath(), info.size() + 1,
                      info.lastModified().toMSecsSinceEpoch());
        check(!cache.busy(), "no ffmpeg: video request not queued");
      }
    }
  }

  if (!skipped.isEmpty())
    std::printf("Pominięto: %s\n", skipped.join(", ").toUtf8().constData());
  if (failures)
    std::fprintf(stderr, "%d failure(s)\n", failures);
  else
    std::puts("video: OK");
  return failures ? 1 : 0;
}

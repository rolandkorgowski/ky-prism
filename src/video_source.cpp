// Video thumbnails and probing through sandboxed ffmpeg/ffprobe processes.
#include "video_source.h"
#include <QDateTime>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QProcess>
#include <QStandardPaths>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

namespace {
// Containers the tools may open (demuxer names). Everything else, above all
// playlists (HLS, DASH, concat) and image sequences, is refused by ffmpeg.
constexpr const char *formats = "mov,matroska,avi,asf,mpeg,mpegts,mpegvideo";
constexpr qint64 probeOutputCap = 64 * 1024;

QMutex toolsLock;
bool toolsResolved = false;
QString ffmpegTool, ffprobeTool;

QString resolve(const char *variable, const char *name) {
  const auto configured = qEnvironmentVariable(variable);
  if (configured == "0")
    return {};
  if (!configured.isEmpty())
    return QFileInfo(configured).isAbsolute() &&
                   QFileInfo(configured).isExecutable()
               ? configured
               : QString();
  return QStandardPaths::findExecutable(QString::fromLatin1(name));
}
void ensureTools() {
  if (!toolsResolved) {
    ffmpegTool = resolve("PRISM_FFMPEG", "ffmpeg");
    ffprobeTool = resolve("PRISM_FFPROBE", "ffprobe");
    toolsResolved = true;
  }
}

[[noreturn]] void fail(const char *text,
                       VideoSource::Failure why = VideoSource::Failure::Other) {
  throw VideoSource::Error(text, why);
}
void checkCancelled(const VideoSource::Token &cancel) {
  if (cancel && cancel->load())
    fail("Anulowano");
}

// Runs in the child between fork and exec: only async-signal-safe calls.
void limitChild() {
  // Its own process group: a stop kills whatever the tool started as well.
  setsid();
  const rlimit cpu{20, 21};
  setrlimit(RLIMIT_CPU, &cpu); // SIGXCPU, then SIGKILL
  const rlimit none{0, 0};
  setrlimit(RLIMIT_FSIZE, &none); // no files written; pipes are not files
  setrlimit(RLIMIT_CORE, &none);
  const rlim_t memory = rlim_t(3) * 1024 * 1024 * 1024;
  const rlimit space{memory, memory};
#if defined(RLIMIT_AS)
  setrlimit(RLIMIT_AS, &space);
#elif defined(RLIMIT_DATA)
  setrlimit(RLIMIT_DATA, &space);
#endif
  setpriority(PRIO_PROCESS, 0, 10);
#ifdef __linux__
  prctl(PR_SET_PDEATHSIG, SIGKILL); // the waiting thread dies → the child too
  prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
#endif
}

// Starts the tool with no shell, an empty stdin, no stderr, the root as the
// working directory and without the variables that make ffmpeg write files or
// load foreign code. Reads at most `cap` bytes of stdout; kills the child on
// cancel, on timeout and when it writes more.
QByteArray runTool(const QString &program, const QStringList &arguments,
                   qint64 cap, const VideoSource::Token &cancel,
                   int timeoutMs) {
  if (program.isEmpty())
    fail("Brak programu ffmpeg — podgląd filmów wymaga pakietu ffmpeg.");
  checkCancelled(cancel);
  QProcess process;
  process.setProgram(program);
  process.setArguments(arguments);
  process.setWorkingDirectory(QStringLiteral("/"));
  process.setStandardInputFile(QProcess::nullDevice());
  process.setStandardErrorFile(QProcess::nullDevice());
  auto environment = QProcessEnvironment::systemEnvironment();
  for (const char *name : {"FFREPORT", "LD_PRELOAD", "LD_AUDIT",
                           "AV_LOG_FORCE_COLOR", "DYLD_INSERT_LIBRARIES"})
    environment.remove(QString::fromLatin1(name));
  process.setProcessEnvironment(environment);
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
  process.setUnixProcessParameters(
      QProcess::UnixProcessFlag::ResetSignalHandlers |
      QProcess::UnixProcessFlag::CloseFileDescriptors);
#endif
  process.setChildProcessModifier(limitChild);
  process.start(QIODevice::ReadOnly);
  auto stop = [&process] {
    // The leader is not reaped yet, so its group id cannot have been reused.
    const qint64 pid = process.processId();
    if (pid > 0)
      ::kill(pid_t(-pid), SIGKILL);
    process.kill();
    process.waitForFinished(2000);
  };
  if (!process.waitForStarted(3000)) {
    stop();
    fail("Nie udało się uruchomić programu ffmpeg.");
  }
  QElapsedTimer clock;
  clock.start();
  QByteArray output;
  for (;;) {
    if (cancel && cancel->load()) {
      stop();
      fail("Anulowano");
    }
    if (clock.elapsed() > timeoutMs) {
      stop();
      fail("Odczyt filmu trwał za długo.", VideoSource::Failure::Slow);
    }
    // Wakes on data or on the child's exit; a closed stdout of a child that
    // still runs returns at once, so wait for its exit then (no busy loop).
    if (!process.waitForReadyRead(25))
      process.waitForFinished(25);
    output += process.read(cap + 1 - output.size());
    if (output.size() > cap) {
      stop();
      fail("Program ffmpeg zwrócił za dużo danych.",
           VideoSource::Failure::Content);
    }
    if (process.state() == QProcess::NotRunning)
      break;
  }
  output += process.read(cap + 1 - output.size());
  if (output.size() > cap)
    fail("Program ffmpeg zwrócił za dużo danych.", VideoSource::Failure::Content);
  // Killed (its CPU or memory limit, or by the system): counted as slow, so
  // only a repeat is remembered. A tool's own error belongs to the file.
  if (process.exitStatus() != QProcess::NormalExit)
    fail("Nie udało się odczytać filmu.", VideoSource::Failure::Slow);
  if (process.exitCode() != 0)
    fail("Nie udało się odczytać filmu.", VideoSource::Failure::Content);
  return output;
}

QString inputUrl(const QString &path) {
  // "file:" keeps names that start with '-' or contain ':' literal.
  return QStringLiteral("file:") + QFileInfo(path).absoluteFilePath();
}

// P6 with maxval 255, as written by ffmpeg's ppm encoder.
QImage readPpm(const QByteArray &data, int edge) {
  qsizetype at = 0;
  auto skipSpace = [&] {
    while (at < data.size()) {
      if (data[at] == '#')
        while (at < data.size() && data[at] != '\n')
          ++at;
      else if (data[at] == ' ' || data[at] == '\n' || data[at] == '\r' ||
               data[at] == '\t')
        ++at;
      else
        break;
    }
  };
  auto number = [&]() -> int {
    skipSpace();
    qint64 value = 0;
    const qsizetype start = at;
    while (at < data.size() && data[at] >= '0' && data[at] <= '9' &&
           value < 100000)
      value = value * 10 + (data[at++] - '0');
    return at == start ? -1 : int(value);
  };
  if (data.size() < 2 || data[0] != 'P' || data[1] != '6')
    return {};
  at = 2;
  const int w = number(), h = number(), maxval = number();
  if (w <= 0 || h <= 0 || w > edge || h > edge || maxval != 255 ||
      at >= data.size())
    return {};
  ++at; // the single whitespace before the pixels
  const qsizetype row = qsizetype(w) * 3;
  if (data.size() - at < row * h)
    return {};
  QImage image(w, h, QImage::Format_RGB888);
  if (image.isNull())
    return {};
  for (int y = 0; y < h; ++y)
    std::memcpy(image.scanLine(y), data.constData() + at + row * y,
                size_t(row));
  return image.convertToFormat(QImage::Format_RGBA8888);
}
} // namespace

namespace VideoSource {
QString ffmpeg() {
  QMutexLocker lock(&toolsLock);
  ensureTools();
  return ffmpegTool;
}
QString ffprobe() {
  QMutexLocker lock(&toolsLock);
  ensureTools();
  return ffprobeTool;
}
bool available() { return !ffmpeg().isEmpty() && !ffprobe().isEmpty(); }
void setTools(const QString &ffmpegPath, const QString &ffprobePath) {
  QMutexLocker lock(&toolsLock);
  ffmpegTool = ffmpegPath;
  ffprobeTool = ffprobePath;
  toolsResolved = true;
}

QString checkFile(const QString &path) {
  const QByteArray name = QFile::encodeName(path);
  struct stat info {};
  if (::stat(name.constData(), &info) != 0)
    return QStringLiteral("Nie można otworzyć pliku.");
  if (!S_ISREG(info.st_mode))
    return QStringLiteral("To nie jest zwykły plik.");
  // O_NONBLOCK: a FIFO swapped in after stat() cannot block the open.
  const int fd =
      ::open(name.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
  if (fd < 0)
    return QStringLiteral("Nie można otworzyć pliku.");
  unsigned char head[400] = {};
  ssize_t length = -1;
  if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
    do
      length = ::pread(fd, head, sizeof head, 0);
    while (length < 0 && errno == EINTR);
  }
  ::close(fd);
  if (!S_ISREG(info.st_mode))
    return QStringLiteral("To nie jest zwykły plik.");
  const auto is = [&](qsizetype offset, const char *bytes, size_t size) {
    return length >= ssize_t(offset + qsizetype(size)) &&
           std::memcmp(head + offset, bytes, size) == 0;
  };
  bool known = false;
  // ISO base media (mp4, mov, 3gp): the type of the first box.
  for (const char *box : {"ftyp", "moov", "mdat", "wide", "free", "skip",
                          "pnot"})
    known = known || is(4, box, 4);
  known = known || is(0, "\x1a\x45\xdf\xa3", 4);                 // Matroska
  known = known || (is(0, "RIFF", 4) && is(8, "AVI ", 4));        // AVI
  known = known ||
          is(0, "\x30\x26\xb2\x75\x8e\x66\xcf\x11\xa6\xd9\x00\xaa\x00\x62\xce\x6c",
             16);                                                 // ASF
  known = known || is(0, "\x00\x00\x01\xba", 4) ||
          is(0, "\x00\x00\x01\xb3", 4);                           // MPEG
  known = known || (length >= 377 && head[0] == 0x47 && head[188] == 0x47 &&
                    head[376] == 0x47);                           // MPEG-TS
  return known ? QString()
               : QStringLiteral(
                     "Plik nie wygląda na film w obsługiwanym formacie.");
}

Info probe(const QString &path, const Token &cancel, int timeoutMs) {
  const auto output = runTool(
      ffprobe(),
      {"-v", "error", "-protocol_whitelist", "file", "-format_whitelist",
       formats, "-select_streams", "V:0", "-show_entries",
       "format=duration,format_name:stream=codec_name,width,height,"
       "sample_aspect_ratio,field_order",
       "-of", "json", inputUrl(path)},
      probeOutputCap, cancel, timeoutMs);
  QJsonParseError error{};
  const auto document = QJsonDocument::fromJson(output, &error);
  if (error.error != QJsonParseError::NoError || !document.isObject())
    fail("Nie udało się odczytać filmu.", Failure::Content);
  Info info;
  const auto format = document.object().value("format").toObject();
  info.container = format.value("format_name").toString().left(64);
  bool ok = false;
  const double seconds = format.value("duration").toString().toDouble(&ok);
  if (ok && std::isfinite(seconds) && seconds >= 0 && seconds < 1e7)
    info.durationMs = qint64(std::llround(seconds * 1000));
  const auto streams = document.object().value("streams").toArray();
  if (!streams.isEmpty()) {
    const auto stream = streams.first().toObject();
    info.codec = stream.value("codec_name").toString().left(32);
    info.width = std::clamp(stream.value("width").toInt(), 0, 1 << 16);
    info.height = std::clamp(stream.value("height").toInt(), 0, 1 << 16);
    const auto order = stream.value("field_order").toString();
    info.interlaced = order == "tt" || order == "bb" || order == "tb" || order == "bt";
    const auto ratio = stream.value("sample_aspect_ratio").toString().split(':');
    if (ratio.size() == 2) {
      const int num = ratio[0].toInt(), den = ratio[1].toInt();
      if (num > 0 && den > 0 && num <= 1000 && den <= 1000)
        info.sampleAspect = double(num) / den;
    }
  }
  return info;
}

qint64 seekPoint(qint64 durationMs) {
  if (durationMs < 2000)
    return 0;
  return std::clamp<qint64>(durationMs / 10, 1000, 30000);
}

QImage frame(const QString &path, const Info &info, int edge, qint64 atMs,
             const Token &cancel, int timeoutMs) {
  edge = std::clamp(edge, 16, 512);
  // Rotation from the file is applied by ffmpeg before these filters; pixels
  // that are not square are stretched to the display shape first.
  QString filters;
  if (std::abs(info.sampleAspect - 1.0) > 0.01)
    filters = "scale=iw*sar:ih:flags=bilinear,setsar=1,";
  filters += QString("scale='min(%1,iw)':'min(%1,ih)':force_original_aspect_"
                     "ratio=decrease:flags=bilinear,format=rgb24")
                 .arg(edge);
  QStringList arguments{"-nostdin", "-hide_banner", "-v", "error",
                        "-protocol_whitelist", "file", "-format_whitelist",
                        formats, "-threads", "1", "-skip_frame", "nokey"};
  if (atMs > 0)
    arguments << "-ss" << QString::number(atMs / 1000.0, 'f', 3);
  arguments << "-i" << inputUrl(path) << "-map" << "0:V:0" << "-an" << "-sn"
            << "-dn" << "-frames:v" << "1" << "-vf" << filters << "-c:v"
            << "ppm" << "-f" << "image2pipe" << "-";
  const qint64 cap = qint64(edge) * edge * 3 + 1024;
  const auto output = runTool(ffmpeg(), arguments, cap, cancel, timeoutMs);
  return readPpm(output, edge);
}

QByteArray toolIdentity() {
  QByteArray identity;
  auto add = [&identity](const QString &path) {
    const QFileInfo info(path);
    identity += path.toUtf8() + '\n' + QByteArray::number(info.size()) + '\n' +
                QByteArray::number(info.lastModified().toMSecsSinceEpoch()) +
                '\n';
  };
  add(ffmpeg());
  add(ffprobe());
  // Linux, FreeBSD, OpenBSD: rewritten whenever libraries are installed.
  for (const char *index : {"/etc/ld.so.cache", "/var/run/ld-elf.so.hints",
                            "/var/run/ld.so.hints"})
    if (QFileInfo::exists(QString::fromLatin1(index))) {
      add(QString::fromLatin1(index));
      break;
    }
  return identity;
}

Thumbnail thumbnail(const QString &path, int edge, const Token &cancel,
                    int budgetMs) {
  const auto problem = checkFile(path);
  if (!problem.isEmpty())
    throw Error(problem.toStdString(), Failure::Other);
  // One time limit for the whole file: a broken file costs at most this,
  // not a probe limit plus a frame limit plus a retry.
  QElapsedTimer clock;
  clock.start();
  auto left = [&] {
    const qint64 rest = budgetMs - clock.elapsed();
    if (rest < 50)
      fail("Odczyt filmu trwał za długo.", Failure::Slow);
    return int(rest);
  };
  Thumbnail result;
  const auto info = probe(path, cancel, std::min(5000, left()));
  result.durationMs = info.durationMs;
  if (info.width <= 0 || info.height <= 0)
    fail("Plik nie zawiera obrazu wideo.", Failure::Content);
  const qint64 at = seekPoint(info.durationMs);
  result.image = frame(path, info, edge, at, cancel, left());
  // Few keyframes (one at the start, as in short clips): no keyframe after
  // the seek point, so take the first one.
  if (result.image.isNull() && at > 0) {
    checkCancelled(cancel);
    result.image = frame(path, info, edge, 0, cancel, left());
  }
  if (result.image.isNull())
    fail("Nie udało się odczytać klatki filmu.", Failure::Content);
  return result;
}

QString durationText(qint64 ms) {
  if (ms < 0)
    return {};
  const qint64 seconds = (ms + 500) / 1000;
  const qint64 h = seconds / 3600, m = seconds / 60 % 60, s = seconds % 60;
  return h > 0 ? QString("%1:%2:%3")
                     .arg(h)
                     .arg(m, 2, 10, QLatin1Char('0'))
                     .arg(s, 2, 10, QLatin1Char('0'))
               : QString("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}
} // namespace VideoSource

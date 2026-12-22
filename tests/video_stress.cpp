// Stability of video thumbnails (tests/video.cpp covers what they look like):
// broken files of every container and several codecs, special files, a
// library of many videos mixed with photos that is scrolled, paused and
// hidden the way the window does it, several caches and many threads at
// once. Every request ends as a thumbnail or a failure within a hard bound,
// no tool process outlives its job, photos never wait behind videos, the
// source files stay untouched, and descriptors, threads and memory stay flat.
// The broken files are derived from clips written at run time with a fixed
// seed, so every run sees the same bytes.
// PRISM_VIDEO_STRESS=full runs the large version (several minutes).
// PRISM_STRESS_SLOW=<n> stretches the timing limits (sanitizer builds: 4).
// Without ffmpeg/ffprobe the test is skipped (77).
#include "allocator.h"
#include "media_types.h"
#include "thumbnail_cache.h"
#include "thumbnail_disk.h"
#include "video_source.h"
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QMap>
#include <QProcess>
#include <QSet>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QtConcurrent>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <functional>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vips/vips8>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define PRISM_STRESS_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define PRISM_STRESS_SANITIZED 1
#endif
#endif

namespace {
// ------------------------------------------------------------- basics ---
int failures = 0;
void check(bool ok, const QString &what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.toUtf8().constData());
    std::fflush(stderr);
    ++failures;
  }
}
void note(const QString &text) {
  std::printf("%s\n", text.toUtf8().constData());
  std::fflush(stdout);
}
bool fullScale() {
  static const bool full = qgetenv("PRISM_VIDEO_STRESS") == "full";
  return full;
}
int slowdown() {
  static const int factor = [] {
#ifdef PRISM_STRESS_SANITIZED
    int value = 4;
#else
    int value = 1;
#endif
    bool ok = false;
    const int configured = qEnvironmentVariableIntValue("PRISM_STRESS_SLOW", &ok);
    return ok && configured > 0 ? configured : value;
  }();
  return factor;
}
qint64 scaled(qint64 ms) { return ms * slowdown(); }
// PRISM_STRESS_ONLY=corpus,queue,... runs only those parts (the fixtures
// always): corpus special changed latency queue storm cycles caches threads
// again memory.
bool wanted(const char *part) {
  static const QStringList only =
      qEnvironmentVariable("PRISM_STRESS_ONLY").split(',', Qt::SkipEmptyParts);
  return only.isEmpty() || only.contains(QString::fromUtf8(part));
}
// The longest one video may take: probe (5 s) + frame (8 s) + the retry of
// the frame at the start (8 s), plus up to 2 s for each stopped tool.
// One time limit per file (8 s for probe, frame and retry) plus killing.
constexpr qint64 perFileBoundMs = 8000 + 3 * 2000;
constexpr qint64 probeLimitMs = 5000;

// Aborts the run when a phase does not finish in time: a hang is a failure,
// never a stuck CTest. Children die with the process (PR_SET_PDEATHSIG).
class Watchdog {
public:
  Watchdog() : thread([this] { run(); }) {}
  ~Watchdog() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopped = true;
    }
    wake.notify_all();
    thread.join();
  }
  void phase(const char *name, int seconds) {
    if (!started.isValid())
      started.start();
    {
      std::lock_guard<std::mutex> lock(mutex);
      current = name;
      deadline = std::chrono::steady_clock::now() +
                 std::chrono::seconds(qint64(seconds) * slowdown());
    }
    wake.notify_all();
    note(QString("-- %1 (at %2 s)")
             .arg(QString::fromUtf8(name))
             .arg(started.elapsed() / 1000.0, 0, 'f', 1));
  }

private:
  void run() {
    std::unique_lock<std::mutex> lock(mutex);
    while (!stopped) {
      wake.wait_until(lock, deadline);
      if (!stopped && std::chrono::steady_clock::now() >= deadline) {
        std::fprintf(stderr,
                     "FAIL: watchdog: \"%s\" did not finish in time (hang)\n",
                     current);
        std::fflush(stderr);
        std::_Exit(1);
      }
    }
  }
  std::mutex mutex;
  std::condition_variable wake;
  bool stopped = false;
  const char *current = "start";
  QElapsedTimer started;
  std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::hours(1);
  std::thread thread; // last: starts after the members above exist
};

// Deterministic on every platform (std distributions are not).
struct Rng {
  quint64 state;
  explicit Rng(quint64 seed) : state(seed) {}
  quint64 next() {
    quint64 z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  qint64 below(qint64 n) { return n <= 0 ? 0 : qint64(next() % quint64(n)); }
  qint64 between(qint64 low, qint64 high) {
    return high <= low ? low : low + below(high - low + 1);
  }
};
quint64 seedOf(const QString &text) {
  quint64 hash = 1469598103934665603ULL;
  for (const char c : text.toUtf8()) {
    hash ^= quint8(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

// ---------------------------------------------------- process checks ---
QByteArray runDirectory, sleepMark;
int entries(const char *path) {
#ifdef __linux__
  DIR *directory = ::opendir(path);
  if (!directory)
    return -1;
  int count = 0;
  while (const dirent *entry = ::readdir(directory))
    if (entry->d_name[0] != '.')
      ++count;
  ::closedir(directory);
  return count;
#else
  Q_UNUSED(path);
  return -1;
#endif
}
// Open descriptors (the listing's own one included: a constant offset).
int fdCount() { return entries("/proc/self/fd"); }
int threadCount() { return entries("/proc/self/task"); }
// Threads by name; libvips keeps idle workers in a pool and lets them expire
// on its own schedule, so they are counted apart.
int threadsNamed(const QByteArray &prefix, bool matching) {
  int count = 0;
  QDirIterator tasks("/proc/self/task", QDir::Dirs | QDir::NoDotAndDotDot);
  while (tasks.hasNext()) {
    QFile comm(tasks.next() + "/comm");
    if (comm.open(QIODevice::ReadOnly))
      count += comm.readAll().startsWith(prefix) == matching ? 1 : 0;
  }
  return count;
}
// "name×count" of this process's threads, for a thread count that moves.
QString threadNames() {
  QMap<QString, int> names;
  QDirIterator tasks("/proc/self/task", QDir::Dirs | QDir::NoDotAndDotDot);
  while (tasks.hasNext()) {
    QFile comm(tasks.next() + "/comm");
    if (comm.open(QIODevice::ReadOnly))
      ++names[QString::fromUtf8(comm.readAll().trimmed())];
  }
  QStringList out;
  for (auto it = names.begin(); it != names.end(); ++it)
    out << QString("%1x%2").arg(it.key()).arg(it.value());
  return out.join(' ');
}
qint64 statusKiB(const char *field) {
  QFile status("/proc/self/status");
  if (!status.open(QIODevice::ReadOnly))
    return -1;
  for (const auto &line : status.readAll().split('\n'))
    if (line.startsWith(field))
      return line.mid(qstrlen(field)).simplified().split(' ').value(0).toLongLong();
  return -1;
}
qint64 rssKiB() { return statusKiB("VmRSS:"); }
// Bytes this process has read through read() and friends.
qint64 bytesRead() {
  QFile io("/proc/self/io");
  if (!io.open(QIODevice::ReadOnly))
    return -1;
  for (const auto &line : io.readAll().split('\n'))
    if (line.startsWith("rchar:"))
      return line.mid(6).trimmed().toLongLong();
  return -1;
}
// Children of this process, zombies included (Linux only; elsewhere 0).
int liveChildren() {
  int count = 0;
#ifdef __linux__
  QDirIterator tasks("/proc/self/task", QDir::Dirs | QDir::NoDotAndDotDot);
  while (tasks.hasNext()) {
    QFile children(tasks.next() + "/children");
    if (children.open(QIODevice::ReadOnly))
      for (const auto &pid : children.readAll().simplified().split(' '))
        count += pid.isEmpty() ? 0 : 1;
  }
#endif
  return count;
}
// Processes anywhere on the system that run on this run's files or sleep
// with this run's mark: tools that escaped their process group.
int strayTools() {
  int count = 0;
#ifdef __linux__
  const QString self = QString::number(::getpid());
  QDirIterator processes("/proc", QDir::Dirs | QDir::NoDotAndDotDot);
  while (processes.hasNext()) {
    const QString path = processes.next();
    const QString pid = QFileInfo(path).fileName();
    if (pid == self || pid.isEmpty() || !pid.at(0).isDigit())
      continue;
    QFile command(path + "/cmdline");
    if (!command.open(QIODevice::ReadOnly))
      continue;
    const auto line = command.readAll();
    if (line.contains(runDirectory) ||
        line.contains(QByteArray("sleep\0", 6) + sleepMark))
      ++count;
  }
#endif
  return count;
}
void expectNoTools(const QString &where) {
  QElapsedTimer clock;
  clock.start();
  int children = 0, strays = 0;
  do {
    children = liveChildren();
    strays = strayTools();
    if (!children && !strays)
      break;
    QThread::msleep(20);
  } while (clock.elapsed() < 3000);
  check(!children && !strays,
        QString("%1: no tool process left (children %2, elsewhere %3)")
            .arg(where)
            .arg(children)
            .arg(strays));
}
void trimMemory() {
#ifdef __GLIBC__
  malloc_trim(0);
#endif
}

// ------------------------------------------------------------ helpers ---
VideoSource::Token token() {
  return std::make_shared<std::atomic_bool>(false);
}
bool encode(const QString &ffmpeg, const QStringList &arguments) {
  QProcess p;
  p.setStandardErrorFile(QProcess::nullDevice());
  p.setStandardOutputFile(QProcess::nullDevice());
  p.start(ffmpeg, QStringList{"-nostdin", "-v", "error", "-y"} + arguments);
  return p.waitForFinished(120000) && p.exitStatus() == QProcess::NormalExit &&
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
QString quoted(const QString &text) {
  return "'" + QString(text).replace("'", "'\\''") + "'";
}
bool writeFile(const QString &path, const QByteArray &bytes) {
  QFile file(path);
  return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
QByteArray readFile(const QString &path) {
  QFile file(path);
  return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
// Runs the event loop of this thread for `ms` (timers, finished jobs).
void spin(int ms) {
  QEventLoop loop;
  QTimer::singleShot(ms, &loop, &QEventLoop::quit);
  loop.exec();
}
int countFiles(const QString &dir, const QString &pattern = "*") {
  return int(QDir(dir).entryList({pattern}, QDir::Files | QDir::System).size());
}
void clearFiles(const QString &dir) {
  for (const auto &name : QDir(dir).entryList(QDir::Files | QDir::System))
    QFile::remove(dir + "/" + name);
}
qint64 percentile(QVector<qint64> values, double p) {
  if (values.isEmpty())
    return -1;
  std::sort(values.begin(), values.end());
  const auto index = std::clamp<qsizetype>(
      qsizetype(std::ceil(p * double(values.size()))) - 1, 0,
      values.size() - 1);
  return values[index];
}
QString word(bool image) {
  return image ? QStringLiteral("thumbnail") : QStringLiteral("failure");
}
QString spread(const QVector<qint64> &values) {
  if (values.isEmpty())
    return "n=0";
  return QString("n=%1 p50=%2 p95=%3 max=%4 ms")
      .arg(values.size())
      .arg(percentile(values, 0.5))
      .arg(percentile(values, 0.95))
      .arg(*std::max_element(values.begin(), values.end()));
}

struct Media {
  QString path;
  qint64 size = 0, mtime = 0;
  bool video = false;
};
Media media(const QString &path) {
  const QFileInfo info(path);
  return {info.absoluteFilePath(), info.size(),
          info.lastModified().toMSecsSinceEpoch(), MediaTypes::isVideo(path)};
}

// Stamps of files that must stay untouched: size and modification time.
QHash<QString, QPair<qint64, qint64>> stamps;
void stamp(const QString &path) {
  const QFileInfo info(path);
  stamps.insert(path, {info.size(), info.lastModified().toMSecsSinceEpoch()});
}

// ----------------------------------------------------- direct thumbnail ---
struct Direct {
  bool image = false;
  QString error;
  qint64 ms = 0, durationMs = -1;
  QSize size;
};
Direct direct(const QString &path,
              const VideoSource::Token &cancel = VideoSource::Token()) {
  Direct result;
  QElapsedTimer clock;
  clock.start();
  try {
    const auto thumb =
        VideoSource::thumbnail(path, 512, cancel ? cancel : token());
    result.image = !thumb.image.isNull();
    result.size = thumb.image.size();
    result.durationMs = thumb.durationMs;
  } catch (const std::exception &e) {
    result.error = QString::fromUtf8(e.what());
  }
  result.ms = clock.elapsed();
  return result;
}
QVector<Direct> directAll(const QStringList &paths, int threads) {
  QThreadPool pool;
  pool.setMaxThreadCount(threads);
  QVector<Direct> out(paths.size());
  Direct *slots = out.data();
  QList<QFuture<void>> futures;
  for (qsizetype i = 0; i < paths.size(); ++i)
    futures << QtConcurrent::run(&pool, [slots, &paths, i] {
      slots[i] = direct(paths[i]);
    });
  for (auto &future : futures)
    future.waitForFinished();
  return out;
}

// ------------------------------------------- the cache, asked directly ---
// Every item is asked again on each changed(), as the library does; when the
// cache has nothing queued or running and a fresh request neither returns an
// image nor queues the item, that item has failed.
struct Outcome {
  bool image = false, resolved = false;
  qint64 durationMs = -1, atMs = -1;
};
struct Batch {
  ThumbnailCache *cache = nullptr;
  QVector<Media> items;
  qint64 salt = 0;
  QVector<Outcome> out;
  int remaining = 0;
  bool dirty = true;
  QMetaObject::Connection link;
  void ask(qint64 now) {
    for (qsizetype i = 0; i < items.size(); ++i) {
      if (out[i].resolved)
        continue;
      qint64 duration = -1;
      const auto &m = items[i];
      if (!cache->request(m.path, m.size, m.mtime + salt, &duration).isNull()) {
        out[i] = {true, true, duration, now};
        --remaining;
      }
    }
  }
};
// Returns false when some request did not end within `limitMs`.
bool settle(const QList<Batch *> &batches, qint64 limitMs) {
  QElapsedTimer clock;
  clock.start();
  for (auto *b : batches) {
    b->out = QVector<Outcome>(b->items.size());
    b->remaining = int(b->items.size());
    b->dirty = true;
    b->link = QObject::connect(b->cache, &ThumbnailCache::changed,
                               [b] { b->dirty = true; });
    b->cache->setActive(true);
  }
  bool ended = false;
  for (;;) {
    bool left = false;
    for (auto *b : batches) {
      if (!b->remaining)
        continue;
      const qint64 now = clock.elapsed();
      if (b->dirty) {
        b->dirty = false;
        b->ask(now);
      }
      if (b->remaining && !b->cache->busy()) {
        b->ask(now);
        if (!b->cache->busy()) {
          for (auto &outcome : b->out)
            if (!outcome.resolved)
              outcome = {false, true, -1, now};
          b->remaining = 0;
        }
      }
      left = left || b->remaining > 0;
    }
    if (!left) {
      ended = true;
      break;
    }
    if (clock.elapsed() > limitMs)
      break;
    spin(5);
  }
  for (auto *b : batches)
    QObject::disconnect(b->link);
  return ended;
}

// ------------------------------------------ the library, as the window ---
// A grid of `rows` visible cells over `items`: a cell asks when it is bound
// (scrolling discards queued work and binds again after 16 ms) and on every
// changed(); a photo open pauses the cache, a hidden panel deactivates it.
struct Library {
  ThumbnailCache &cache;
  QVector<Media> items;
  qint64 salt;
  int rows, top = 0;
  bool paused = false, active = true;
  QVector<qint64> entered, durations;
  QVector<char> done;
  QVector<qint64> photoMs, videoMs; // visible and running → thumbnail
  int completed = 0, videosDone = 0, lostWakeups = 0, scrolls = 0,
      pauses = 0, hides = 0;
  qint64 idleSince = -1;
  QElapsedTimer clock;
  QTimer rebindDelay;
  QMetaObject::Connection link;

  Library(ThumbnailCache &c, QVector<Media> list, qint64 s, int visible)
      : cache(c), items(std::move(list)), salt(s), rows(visible),
        entered(items.size(), -1), durations(items.size(), -1),
        done(items.size(), 0) {
    clock.start();
    rebindDelay.setSingleShot(true);
    rebindDelay.setInterval(16);
    QObject::connect(&rebindDelay, &QTimer::timeout, [this] { bind(); });
    link = QObject::connect(&cache, &ThumbnailCache::changed,
                            [this] { bind(); });
    cache.setPaused(false);
    cache.setActive(true);
    for (int i = top; i < end(); ++i)
      entered[i] = 0;
    bind();
  }
  ~Library() { QObject::disconnect(link); }
  Library(const Library &) = delete;
  Library &operator=(const Library &) = delete;

  int end() const { return std::min<int>(top + rows, int(items.size())); }
  void bind() {
    for (int i = top; i < end(); ++i)
      ask(i);
  }
  void ask(int i) {
    if (done[i])
      return;
    const auto &m = items[i];
    qint64 duration = -1;
    if (cache.request(m.path, m.size, m.mtime + salt, &duration).isNull())
      return;
    done[i] = 1;
    ++completed;
    durations[i] = duration;
    if (m.video)
      ++videosDone;
    if (entered[i] >= 0)
      (m.video ? videoMs : photoMs) << clock.elapsed() - entered[i];
  }
  bool visibleDone() const {
    for (int i = top; i < end(); ++i)
      if (!done[i])
        return false;
    return true;
  }
  bool allDone() const { return completed == items.size(); }
  int firstPending() const {
    for (int i = 0; i < items.size(); ++i)
      if (!done[i])
        return i;
    return -1;
  }
  void restartVisible() {
    const qint64 now = clock.elapsed();
    for (int i = top; i < end(); ++i)
      if (!done[i])
        entered[i] = now;
  }
  void scrollTo(int target) {
    target = std::clamp(target, 0, std::max(0, int(items.size()) - rows));
    cache.discardRequests();
    for (int i = top; i < end(); ++i)
      entered[i] = -1;
    top = target;
    if (!paused && active)
      restartVisible();
    ++scrolls;
    rebindDelay.start();
  }
  void pause(bool value) {
    if (value == paused)
      return;
    paused = value;
    if (value) {
      ++pauses;
      for (int i = top; i < end(); ++i)
        entered[i] = -1;
    } else
      restartVisible();
    cache.setPaused(value);
  }
  void show(bool value) {
    if (value == active)
      return;
    active = value;
    if (!value) {
      ++hides;
      for (int i = top; i < end(); ++i)
        entered[i] = -1;
    } else
      restartVisible();
    cache.setActive(value);
  }
  // Visible work pending while the cache has nothing queued or running and
  // no rebind is due: the window would never ask again (a lost wakeup).
  void watch() {
    if (paused || !active || rebindDelay.isActive() || cache.busy() ||
        visibleDone()) {
      idleSince = -1;
      return;
    }
    const qint64 now = clock.elapsed();
    if (idleSince < 0)
      idleSince = now;
    else if (now - idleSince >= 250) {
      ++lostWakeups;
      idleSince = -1;
      bind();
    }
  }
};

struct Sampler {
  QElapsedTimer clock;
  qint64 last = -1;
  int maxFds = 0, maxThreads = 0;
  qint64 maxRss = 0;
  void tick(bool force = false) {
    if (!clock.isValid())
      clock.start();
    if (!force && last >= 0 && clock.elapsed() - last < 200)
      return;
    last = clock.elapsed();
    maxFds = std::max(maxFds, fdCount());
    maxThreads = std::max(maxThreads, threadCount());
    maxRss = std::max(maxRss, rssKiB());
  }
};

struct StormPlan {
  qint64 durationMs = 3000;
  int scrollMinMs = 150, scrollMaxMs = 600;
  bool pauses = false, hides = false, forward = false;
};
// Random scrolling (with jumps), photo opens and hidden panels.
void storm(Library &lib, Rng &rng, const StormPlan &plan,
           Sampler *sampler = nullptr) {
  QElapsedTimer clock;
  clock.start();
  qint64 nextScroll = rng.between(plan.scrollMinMs, plan.scrollMaxMs),
         nextPause = rng.between(300, 1500), resume = -1,
         nextHide = rng.between(2000, 4000), reshow = -1;
  const int n = int(lib.items.size());
  while (clock.elapsed() < plan.durationMs) {
    spin(5);
    const qint64 now = clock.elapsed();
    if (now >= nextScroll) {
      int target = lib.top;
      if (plan.forward)
        target = lib.top + lib.rows / 2 >= n - lib.rows ? 0
                                                        : lib.top + lib.rows / 2;
      else if (rng.below(10) == 0)
        target = int(rng.below(n));
      else
        target = lib.top + int(rng.between(-lib.rows, 3 * lib.rows));
      lib.scrollTo(target);
      nextScroll = now + rng.between(plan.scrollMinMs, plan.scrollMaxMs);
    }
    if (plan.pauses) {
      if (resume < 0 && now >= nextPause) {
        lib.pause(true);
        resume = now + rng.between(30, 300);
      } else if (resume >= 0 && now >= resume) {
        lib.pause(false);
        resume = -1;
        nextPause = now + rng.between(300, 1500);
      }
    }
    if (plan.hides) {
      if (reshow < 0 && now >= nextHide) {
        lib.show(false);
        reshow = now + rng.between(50, 200);
      } else if (reshow >= 0 && now >= reshow) {
        lib.show(true);
        reshow = -1;
        nextHide = now + rng.between(2000, 4000);
      }
    }
    lib.watch();
    if (sampler)
      sampler->tick();
  }
  lib.pause(false);
  lib.show(true);
}
// Scrolls each library to its first unfinished cell until all are done.
bool sweep(const QList<Library *> &libraries, qint64 limitMs,
           Sampler *sampler = nullptr) {
  QElapsedTimer clock;
  clock.start();
  while (clock.elapsed() < limitMs) {
    bool all = true;
    for (auto *lib : libraries) {
      if (lib->allDone())
        continue;
      all = false;
      if (lib->visibleDone() && !lib->rebindDelay.isActive())
        lib->scrollTo(lib->firstPending());
      lib->watch();
    }
    if (all)
      return true;
    spin(5);
    if (sampler)
      sampler->tick();
  }
  return false;
}
qint64 destroyTimed(std::unique_ptr<ThumbnailCache> &cache) {
  QElapsedTimer clock;
  clock.start();
  cache.reset();
  return clock.elapsed();
}

// --------------------------------------------------- broken files ---
struct Sample {
  QString tag;
  QByteArray bytes;
};
quint32 readBe32(const QByteArray &b, qsizetype at) {
  return at >= 0 && at + 4 <= b.size()
             ? qFromBigEndian<quint32>(b.constData() + at)
             : 0;
}
quint64 readBe64(const QByteArray &b, qsizetype at) {
  return at >= 0 && at + 8 <= b.size()
             ? qFromBigEndian<quint64>(b.constData() + at)
             : 0;
}
void writeBe32(QByteArray &b, qsizetype at, quint32 value) {
  if (at >= 0 && at + 4 <= b.size())
    qToBigEndian(value, b.data() + at);
}
void writeLe32(QByteArray &b, qsizetype at, quint32 value) {
  if (at >= 0 && at + 4 <= b.size())
    qToLittleEndian(value, b.data() + at);
}
void writeLe64(QByteArray &b, qsizetype at, quint64 value) {
  if (at >= 0 && at + 8 <= b.size())
    qToLittleEndian(value, b.data() + at);
}
void writeLe16(QByteArray &b, qsizetype at, quint16 value) {
  if (at >= 0 && at + 2 <= b.size())
    qToLittleEndian(value, b.data() + at);
}
void writeBe16(QByteArray &b, qsizetype at, quint16 value) {
  if (at >= 0 && at + 2 <= b.size())
    qToBigEndian(value, b.data() + at);
}
QString tagOf(const QByteArray &type) {
  QString tag;
  for (const char c : type)
    tag += (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9')
               ? QChar(c)
               : QChar('_');
  return tag;
}

// Damage any container can get: cut short, flipped bits, garbage, zeroed
// ranges, repeated parts.
QList<Sample> generic(const QByteArray &clip, Rng &rng) {
  QList<Sample> out;
  const qsizetype n = clip.size();
  QList<qsizetype> cuts{8, 64, 400, n / 4, n / 2, n * 9 / 10, n - 1};
  if (fullScale()) {
    cuts << 1 << 4 << 12 << 31 << 188 << 1024 << 4096 << n / 10 << n / 3
         << n * 2 / 3 << n * 3 / 4 << n - 188;
    for (int i = 0; i < 12; ++i)
      cuts << rng.between(1, n - 1);
  }
  for (const auto cut : cuts)
    if (cut > 0 && cut < n)
      out.append({QString("cut%1").arg(cut), clip.left(cut)});
  const qsizetype head = std::min<qsizetype>(n, 2048);
  auto flipped = [&](qsizetype from, qsizetype to, int count) {
    QByteArray b = clip;
    for (int i = 0; i < count; ++i) {
      const qsizetype at = rng.between(from, to - 1);
      b[at] = char(quint8(b[at]) ^ quint8(rng.between(1, 255)));
    }
    return b;
  };
  auto filled = [&](qsizetype from, qsizetype to, qsizetype length,
                    bool random) {
    QByteArray b = clip;
    const qsizetype at = rng.between(from, std::max(from, to - length));
    for (qsizetype i = at; i < std::min(n, at + length); ++i)
      b[i] = random ? char(rng.below(256)) : char(0);
    return b;
  };
  const int rounds = fullScale() ? 8 : 2;
  for (int r = 0; r < rounds; ++r) {
    out.append({"fliphead", flipped(0, head, 8)});
    out.append({"flipbody", flipped(n / 8, n, 64)});
  }
  for (int r = 0; r < (fullScale() ? 4 : 1); ++r) {
    out.append({"garbagehead", filled(4, head, 256, true)});
    out.append({"garbagebody", filled(n / 8, n, 256, true)});
  }
  for (int r = 0; r < (fullScale() ? 3 : 1); ++r) {
    out.append({"zerohead", filled(16, head, 512, false)});
    out.append({"zerobody", filled(n / 8, n, 8192, false)});
  }
  out.append({"headtwice", clip.left(head) + clip});
  if (fullScale()) {
    out.append({"twice", clip + clip});
    out.append({"halves-swapped", clip.mid(n / 2) + clip.left(n / 2)});
    out.append({"head-then-garbage", clip.left(head) + filled(0, n, n, true)});
  }
  return out;
}

// ISO base media (mp4, m4v, mov, 3gp): box sizes and table counts.
QList<Sample> isoStructure(const QByteArray &clip) {
  QList<Sample> out;
  struct Box {
    qsizetype at;
    quint64 size;
    QByteArray type;
  };
  QList<Box> boxes;
  for (qsizetype at = 0; at + 8 <= clip.size() && boxes.size() < 16;) {
    quint64 size = readBe32(clip, at);
    if (size == 1)
      size = readBe64(clip, at + 8);
    else if (size == 0)
      size = quint64(clip.size() - at);
    boxes.append({at, size, clip.mid(at + 4, 4)});
    if (size < 8 || size > quint64(clip.size() - at))
      break;
    at += qsizetype(size);
  }
  for (const auto &box : boxes) {
    const QString t = tagOf(box.type);
    QByteArray b = clip;
    writeBe32(b, box.at, 0xffffffffu); // 4 GiB box in a small file
    out.append({t + "-size-ffffffff", b});
    b = clip;
    writeBe32(b, box.at, 0); // "up to the end of the file"
    out.append({t + "-size-0", b});
    b = clip;
    writeBe32(b, box.at, 9); // smaller than its own contents
    out.append({t + "-size-9", b});
    b = clip;
    writeBe32(b, box.at, 1); // a 64-bit size of 4 EiB
    QByteArray large(8, Qt::Uninitialized);
    qToBigEndian<quint64>(0x3fffffffffffffffULL, large.data());
    b.insert(box.at + 8, large);
    out.append({t + "-size64-4eib", b});
    if (box.type == "moov") {
      const QByteArray moov = clip.mid(
          box.at, qsizetype(std::min<quint64>(box.size,
                                              quint64(clip.size() - box.at))));
      out.append({"moov-twice-end", clip + moov});
      b = clip;
      b.insert(qsizetype(std::min<quint64>(boxes.first().size,
                                           quint64(clip.size()))),
               moov);
      out.append({"moov-twice-front", b});
      out.append({"cut-mid-moov", clip.left(box.at + moov.size() / 2)});
      out.append({"cut-moov-header", clip.left(box.at + 12)});
    }
  }
  static const char *const inner[] = {
      "mvhd", "trak", "tkhd", "elst", "mdia", "mdhd", "hdlr",
      "minf", "stbl", "stsd", "stts", "stss", "stsc", "stsz",
      "stco", "co64", "ctts", "avcC", "hvcC", "av1C", "esds"};
  static const QSet<QByteArray> counted{"stsd", "stts", "stss", "stsc",
                                        "stco", "co64", "ctts", "elst"};
  for (const char *name : inner) {
    const qsizetype at = clip.indexOf(name);
    if (at < 4)
      continue;
    QByteArray b = clip;
    writeBe32(b, at - 4, 0xffffffffu);
    out.append({QString(name) + "-size-ffffffff", b});
    b = clip;
    writeBe32(b, at - 4, 7);
    out.append({QString(name) + "-size-7", b});
    if (counted.contains(name)) { // version/flags, then the entry count
      b = clip;
      writeBe32(b, at + 8, 0xffffffffu);
      out.append({QString(name) + "-entries-4g", b});
    }
    if (qstrcmp(name, "stsz") == 0) {
      b = clip;
      writeBe32(b, at + 12, 0xffffffffu);
      out.append({"stsz-samples-4g", b});
      b = clip;
      writeBe32(b, at + 8, 0x7fffffffu);
      out.append({"stsz-sample-2g", b});
    }
    if (qstrcmp(name, "mdhd") == 0 || qstrcmp(name, "mvhd") == 0) {
      b = clip; // version 0: times, then the time scale and the duration
      writeBe32(b, at + 16, 0);
      out.append({QString(name) + "-timescale-0", b});
      b = clip;
      writeBe32(b, at + 20, 0xffffffffu);
      out.append({QString(name) + "-duration-max", b});
    }
  }
  return out;
}

int vintLength(quint8 first) {
  for (int i = 0; i < 8; ++i)
    if (first & (0x80 >> i))
      return i + 1;
  return 0;
}
// Matroska/WebM: element sizes of petabytes, unknown, zero or invalid.
QList<Sample> ebmlStructure(const QByteArray &clip) {
  QList<Sample> out;
  const QList<QPair<QString, QByteArray>> ids{
      {"EBML", QByteArray("\x1a\x45\xdf\xa3", 4)},
      {"Segment", QByteArray("\x18\x53\x80\x67", 4)},
      {"SeekHead", QByteArray("\x11\x4d\x9b\x74", 4)},
      {"Info", QByteArray("\x15\x49\xa9\x66", 4)},
      {"Tracks", QByteArray("\x16\x54\xae\x6b", 4)},
      {"Cluster", QByteArray("\x1f\x43\xb6\x75", 4)},
      {"Cues", QByteArray("\x1c\x53\xbb\x6b", 4)},
      {"Tags", QByteArray("\x12\x54\xc3\x67", 4)},
      {"CodecPrivate", QByteArray("\x63\xa2", 2)},
      {"DocType", QByteArray("\x42\x82", 2)}};
  for (const auto &[name, id] : ids) {
    qsizetype at = clip.indexOf(id);
    const int wanted = name == "Cluster" ? 3 : 1;
    for (int found = 0; at >= 0 && found < wanted;
         ++found, at = clip.indexOf(id, at + 1)) {
      const qsizetype s = at + id.size();
      if (s >= clip.size())
        break;
      const int length = vintLength(quint8(clip[s]));
      if (!length || s + length > clip.size())
        continue;
      const QString t = found ? QString("%1%2").arg(name).arg(found) : name;
      // 2^56 - 2 bytes, about 72 PB.
      QByteArray b = clip;
      b.replace(s, length, QByteArray("\x01\xff\xff\xff\xff\xff\xff\xfe", 8));
      out.append({t + "-size-72pb", b});
      b = clip; // the largest size of the same width
      b[s] = char(0xff >> (length - 1));
      for (int k = 1; k < length; ++k)
        b[s + k] = char(0xff);
      b[s + length - 1] = char(quint8(b[s + length - 1]) & 0xfe);
      out.append({t + "-size-max", b});
      b = clip; // all ones: "unknown size"
      b[s] = char(0xff >> (length - 1));
      for (int k = 1; k < length; ++k)
        b[s + k] = char(0xff);
      out.append({t + "-size-unknown", b});
      b = clip;
      b[s] = char(0x80 >> (length - 1));
      for (int k = 1; k < length; ++k)
        b[s + k] = 0;
      out.append({t + "-size-0", b});
      b = clip; // a first byte of zero is no valid length at all
      b[s] = 0;
      out.append({t + "-size-invalid", b});
    }
  }
  return out;
}
// AVI: RIFF and chunk sizes, header fields, the index.
QList<Sample> riffStructure(const QByteArray &clip) {
  QList<Sample> out;
  auto variant = [&](const QString &tag, auto change) {
    QByteArray b = clip;
    change(b);
    out.append({tag, b});
  };
  variant("RIFF-size-ffffffff", [](QByteArray &b) { writeLe32(b, 4, 0xffffffffu); });
  variant("RIFF-size-0", [](QByteArray &b) { writeLe32(b, 4, 0); });
  for (const char *id : {"LIST", "avih", "strh", "strf", "idx1", "JUNK"}) {
    const qsizetype at = clip.indexOf(id);
    if (at < 0)
      continue;
    variant(QString(id) + "-size-ffffffff",
            [at](QByteArray &b) { writeLe32(b, at + 4, 0xffffffffu); });
    variant(QString(id) + "-size-0",
            [at](QByteArray &b) { writeLe32(b, at + 4, 0); });
  }
  if (const qsizetype movi = clip.indexOf("movi"); movi >= 4) {
    variant("movi-size-ffffffff",
            [movi](QByteArray &b) { writeLe32(b, movi - 4, 0xffffffffu); });
    variant("movi-size-4", [movi](QByteArray &b) { writeLe32(b, movi - 4, 4); });
  }
  if (const qsizetype a = clip.indexOf("avih"); a >= 0) {
    variant("avih-frames-4g", [a](QByteArray &b) { writeLe32(b, a + 24, 0xffffffffu); });
    variant("avih-streams-4g", [a](QByteArray &b) { writeLe32(b, a + 32, 0xffffffffu); });
    variant("avih-size-4g", [a](QByteArray &b) {
      writeLe32(b, a + 40, 0xffffffffu);
      writeLe32(b, a + 44, 0xffffffffu);
    });
    variant("avih-rate-0", [a](QByteArray &b) { writeLe32(b, a + 8, 0); });
  }
  if (const qsizetype a = clip.indexOf("strh"); a >= 0) {
    variant("strh-scale-0", [a](QByteArray &b) {
      writeLe32(b, a + 28, 0);
      writeLe32(b, a + 32, 0);
    });
    variant("strh-length-4g", [a](QByteArray &b) { writeLe32(b, a + 40, 0xffffffffu); });
  }
  if (const qsizetype a = clip.indexOf("strf"); a >= 0) {
    variant("strf-huge-frame", [a](QByteArray &b) {
      writeLe32(b, a + 12, 0x7fffffffu);
      writeLe32(b, a + 16, 0x80000000u);
    });
    variant("strf-bits-ffff", [a](QByteArray &b) { writeLe16(b, a + 22, 0xffff); });
  }
  if (const qsizetype a = clip.indexOf("idx1"); a >= 0)
    variant("idx1-garbage", [a](QByteArray &b) {
      for (int k = 0; k < 8; ++k) {
        writeLe32(b, a + 8 + 16 * k + 8, 0xfffffff0u);
        writeLe32(b, a + 8 + 16 * k + 12, 0xffffffffu);
      }
    });
  return out;
}
// ASF (wmv): object sizes, counts and packet sizes.
QList<Sample> asfStructure(const QByteArray &clip) {
  QList<Sample> out;
  auto variant = [&](const QString &tag, auto change) {
    QByteArray b = clip;
    change(b);
    out.append({tag, b});
  };
  variant("header-size-max", [](QByteArray &b) { writeLe64(b, 16, ~0ULL); });
  variant("header-size-30", [](QByteArray &b) { writeLe64(b, 16, 30); });
  variant("header-objects-4g", [](QByteArray &b) { writeLe32(b, 24, 0xffffffffu); });
  const QByteArray fileProperties(
      "\xa1\xdc\xab\x8c\x47\xa9\xcf\x11\x8e\xe4\x00\xc0\x0c\x20\x53\x65", 16);
  const QByteArray streamProperties(
      "\x91\x07\xdc\xb7\xb7\xa9\xcf\x11\x8e\xe6\x00\xc0\x0c\x20\x53\x65", 16);
  const QByteArray data(
      "\x36\x26\xb2\x75\x8e\x66\xcf\x11\xa6\xd9\x00\xaa\x00\x62\xce\x6c", 16);
  if (const qsizetype a = clip.indexOf(fileProperties); a >= 0) {
    variant("packets-size-0", [a](QByteArray &b) {
      writeLe32(b, a + 92, 0);
      writeLe32(b, a + 96, 0);
    });
    variant("packets-size-4g", [a](QByteArray &b) {
      writeLe32(b, a + 92, 0xffffffffu);
      writeLe32(b, a + 96, 0xffffffffu);
    });
    variant("packets-count-max", [a](QByteArray &b) { writeLe64(b, a + 56, ~0ULL); });
  }
  if (const qsizetype a = clip.indexOf(streamProperties); a >= 0)
    variant("stream-data-4g", [a](QByteArray &b) { writeLe32(b, a + 64, 0xffffffffu); });
  if (const qsizetype a = clip.indexOf(data); a >= 0) {
    variant("data-size-max", [a](QByteArray &b) { writeLe64(b, a + 16, ~0ULL); });
    variant("data-packets-max", [a](QByteArray &b) { writeLe64(b, a + 40, ~0ULL); });
  }
  return out;
}
// MPEG program streams (mpeg, mpg): start codes and their lengths.
QList<Sample> mpegStructure(const QByteArray &clip) {
  QList<Sample> out;
  auto variant = [&](const QString &tag, auto change) {
    QByteArray b = clip;
    change(b);
    out.append({tag, b});
  };
  const QByteArray sequence("\x00\x00\x01\xb3", 4), pes("\x00\x00\x01\xe0", 4),
      system("\x00\x00\x01\xbb", 4), pack("\x00\x00\x01\xba", 4),
      end("\x00\x00\x01\xb9", 4);
  if (const qsizetype s = clip.indexOf(sequence); s >= 0) {
    variant("sequence-4095x4095", [s](QByteArray &b) {
      for (int k = 4; k < 7; ++k)
        b[s + k] = char(0xff);
    });
    variant("sequence-0x0", [s](QByteArray &b) {
      for (int k = 4; k < 7; ++k)
        b[s + k] = 0;
    });
    variant("sequence-rate-garbage", [s](QByteArray &b) { b[s + 7] = char(0xff); });
  }
  if (const qsizetype p = clip.indexOf(pes); p >= 0) {
    variant("pes-length-ffff", [p](QByteArray &b) { writeBe16(b, p + 4, 0xffff); });
    variant("pes-length-0", [p](QByteArray &b) { writeBe16(b, p + 4, 0); });
    variant("pes-header-ff", [p](QByteArray &b) { b[p + 8] = char(0xff); });
  }
  if (const qsizetype s = clip.indexOf(system); s >= 0)
    variant("system-length-ffff", [s](QByteArray &b) { writeBe16(b, s + 4, 0xffff); });
  if (const qsizetype p = clip.indexOf(pack, 4); p >= 0) {
    variant("pack-garbage", [p](QByteArray &b) {
      for (int k = 4; k < 14; ++k)
        b[p + k] = char(0xff);
    });
    variant("pack-code-zeroed", [p](QByteArray &b) {
      for (int k = 0; k < 4; ++k)
        b[p + k] = 0;
    });
  }
  QByteArray early = clip;
  early.insert(clip.size() / 3, end);
  out.append({"end-code-early", early});
  return out;
}
// Default scale: the named variants and a few others chosen by the seed.
QList<Sample> pick(QList<Sample> all, const QStringList &always, int extra,
                   Rng &rng) {
  if (fullScale())
    return all;
  QList<Sample> out;
  for (qsizetype i = 0; i < all.size();)
    if (always.contains(all[i].tag))
      out.append(all.takeAt(i));
    else
      ++i;
  for (int k = 0; k < extra && !all.isEmpty(); ++k)
    out.append(all.takeAt(rng.below(all.size())));
  return out;
}
QList<Sample> structural(const QByteArray &clip, const QString &ext, Rng &rng) {
  if (QStringList{"mp4", "m4v", "mov", "3gp"}.contains(ext))
    return pick(isoStructure(clip),
                {"moov-size-ffffffff", "cut-mid-moov", "stsz-samples-4g"}, 3,
                rng);
  if (ext == "mkv" || ext == "webm")
    return pick(ebmlStructure(clip), {"Segment-size-72pb", "Cluster-size-72pb"},
                4, rng);
  if (ext == "avi")
    return pick(riffStructure(clip), {"RIFF-size-ffffffff", "idx1-garbage"}, 4,
                rng);
  if (ext == "wmv")
    return pick(asfStructure(clip), {"header-size-max", "data-size-max"}, 4,
                rng);
  return pick(mpegStructure(clip), {"pes-length-ffff", "sequence-4095x4095"},
              4, rng);
}
} // namespace

int main(int argc, char **argv) {
  tuneAllocator(); // memory and libvips as the program sets them
  // Isolated before any cache or thread exists: the disk records go to the
  // temporary directory (the pruning deletes records there) and JPEG
  // thumbnails use the CPU, so CUDA stays out of the numbers.
  QTemporaryDir tmp;
  if (!tmp.isValid())
    return 2;
  const QString dir = tmp.path();
  qputenv("PRISM_JPEG_BACKEND", "cpu");
  qunsetenv("PRISM_THUMB_DISK_CACHE");
  qputenv("PRISM_THUMB_CACHE_DIR", QFile::encodeName(dir + "/thumbs"));
  QCoreApplication app(argc, argv);
  if (VIPS_INIT(argv[0]))
    return 2;
  // Otherwise libvips keeps the photos it read last open.
  vips_cache_set_max(0);
  const QString ffmpeg = VideoSource::ffmpeg(), ffprobe = VideoSource::ffprobe();
  if (ffmpeg.isEmpty() || ffprobe.isEmpty()) {
    std::puts("SKIP: brak ffmpeg/ffprobe");
    return 77;
  }
  Watchdog watchdog;
  QElapsedTimer total;
  total.start();
  runDirectory = QFile::encodeName(dir);
  sleepMark = QByteArray("1000.") + QByteArray::number(::getpid());
  note(QString("scale: %1, timing x%2, %3 cores, video workers per cache: %4")
           .arg(QString(fullScale() ? "full" : "default"))
           .arg(slowdown())
           .arg(QThread::idealThreadCount())
           .arg(std::clamp(QThread::idealThreadCount() / 8, 1, 2)));
  const QString baseDir = dir + "/base", corpusDir = dir + "/corpus",
                specialDir = dir + "/special", libraryDir = dir + "/library",
                bin = dir + "/bin", spawns = dir + "/spawns";
  for (const auto &path : {baseDir, corpusDir, specialDir, libraryDir, bin,
                           spawns})
    QDir().mkpath(path);
  QStringList skipped;

  // Fake tools. Each spawn of a counting tool leaves an empty file in
  // `spawns` (RLIMIT_FSIZE 0 still allows creating one).
  const QString hang = script(bin, "hang", "exec sleep " + sleepMark);
  const QString countFail =
      script(bin, "count-fail", ": > " + quoted(spawns) + "/fail.$$\nexit 1");
  // Hangs on files named hang-*, runs the real tool on everything else.
  auto selective = [&](const QString &name, const QString &real) {
    return script(bin, name,
                  "for a; do case \"$a\" in file:*/hang-*) : > " +
                      quoted(spawns) + "/hang.$$; exec sleep " + sleepMark +
                      ";; esac; done\nexec " + quoted(real) + " \"$@\"");
  };
  const QString selectFfmpeg = selective("select-ffmpeg", ffmpeg),
                selectFfprobe = selective("select-ffprobe", ffprobe);
  // Marks "<file name>.<pid>", waits 0.3 s, then runs the real tool: the
  // test can change the file while the job runs.
  auto slow = [&](const QString &name, const QString &real) {
    return script(bin, name,
                  "n=x\nfor a; do case \"$a\" in file:*) n=${a##*/};; esac; "
                  "done\n: > " +
                      quoted(spawns) + "/\"$n\".$$\nsleep 0.3\nexec " +
                      quoted(real) + " \"$@\"");
  };
  const QString slowFfmpeg = slow("slow-ffmpeg", ffmpeg),
                slowFfprobe = slow("slow-ffprobe", ffprobe);

  // ----------------------------------------------------------- fixtures ---
  watchdog.phase("fixtures", 240);
  struct Base {
    QString name;
    QStringList video, audio, fallback;
  };
  const QStringList picture{"-f", "lavfi", "-i",
                            "testsrc2=size=128x96:rate=25:duration=2"};
  const QStringList sound{"-f", "lavfi", "-i",
                          "sine=frequency=440:sample_rate=48000:duration=2"};
  const QStringList x264{"-c:v", "libx264", "-preset", "ultrafast", "-g", "12",
                         "-pix_fmt", "yuv420p"};
  const QStringList x265{"-c:v", "libx265", "-preset", "ultrafast",
                         "-x265-params", "log-level=none:keyint=12",
                         "-pix_fmt", "yuv420p"};
  const QStringList av1{"-c:v", "libsvtav1", "-preset", "12", "-g", "12",
                        "-pix_fmt", "yuv420p"};
  const QStringList aom{"-c:v", "libaom-av1", "-cpu-used", "8", "-g", "12",
                        "-pix_fmt", "yuv420p"};
  const QStringList vp9{"-c:v", "libvpx-vp9", "-deadline", "realtime",
                        "-cpu-used", "8", "-g", "12"};
  const QStringList mpeg4{"-c:v", "mpeg4", "-g", "12"};
  const QList<Base> bases{
      {"h264-aac.mp4", x264, {"-c:a", "aac"}, mpeg4},
      {"hevc.mp4", x265 + QStringList{"-tag:v", "hvc1"}, {}, {}},
      {"av1.mp4", av1, {}, aom},
      {"h264-faststart.m4v",
       x264 + QStringList{"-movflags", "+faststart", "-f", "mp4"}, {},
       mpeg4 + QStringList{"-f", "mp4"}},
      {"mpeg4-pcm.mov", mpeg4, {"-c:a", "pcm_s16le"}, {}},
      {"h264.3gp", x264 + QStringList{"-profile:v", "baseline"}, {}, {}},
      {"h263-aac.3gp", {"-c:v", "h263"}, {"-c:a", "aac", "-ar", "16000", "-ac", "1"}, {}},
      {"vp9-opus.mkv", vp9, {"-c:a", "libopus"}, mpeg4},
      {"hevc.mkv", x265, {}, {}},
      {"vp9.webm", vp9, {}, {"-c:v", "libvpx"}},
      {"av1.webm", aom, {}, av1},
      {"mpeg4-mp2.avi", mpeg4, {"-c:a", "mp2"}, {}},
      {"wmv2-wma.wmv", {"-c:v", "wmv2"}, {"-c:a", "wmav2"}, {}},
      {"mpeg2-mp2.mpeg", {"-c:v", "mpeg2video", "-f", "mpeg"}, {"-c:a", "mp2"}, {}},
      {"mpeg1.mpg", {"-c:v", "mpeg1video", "-f", "mpeg"}, {}, {}},
  };
  // Tiny clips for the library: one per listed type, copied many times.
  const QStringList tiny{"-f", "lavfi", "-i",
                         "testsrc2=size=64x48:rate=25:duration=1"};
  const QList<Base> libraryBases{
      {"s.mp4", {"-c:v", "libx264", "-preset", "ultrafast"}, {}, {"-c:v", "mpeg4"}},
      {"s.m4v", {"-c:v", "mpeg4", "-f", "mp4"}, {}, {}},
      {"s.mov", {"-c:v", "mpeg4"}, {}, {}},
      {"s.mkv", {"-c:v", "mpeg4"}, {}, {}},
      {"s.webm", {"-c:v", "libvpx", "-deadline", "realtime"}, {}, {}},
      {"s.avi", {"-c:v", "mpeg4"}, {}, {}},
      {"s.wmv", {"-c:v", "wmv2"}, {}, {}},
      {"s.mpeg", {"-c:v", "mpeg2video", "-f", "mpeg"}, {}, {}},
      {"s.mpg", {"-c:v", "mpeg1video", "-f", "mpeg"}, {}, {}},
      {"s.3gp", {"-c:v", "h263", "-s", "128x96"}, {}, {}},
  };
  QStringList baseClips, libraryClips;
  {
    QThreadPool encoders;
    encoders.setMaxThreadCount(std::max(2, QThread::idealThreadCount()));
    QVector<char> made(bases.size() + libraryBases.size(), 0);
    char *flags = made.data();
    QList<QFuture<void>> jobs;
    for (qsizetype i = 0; i < bases.size(); ++i)
      jobs << QtConcurrent::run(&encoders, [&, i] {
        const auto &b = bases[i];
        const QString path = baseDir + "/" + b.name;
        auto arguments = [&](const QStringList &video) {
          QStringList a = picture;
          if (!b.audio.isEmpty())
            a += sound;
          a += video;
          a += b.audio.isEmpty() ? QStringList{"-an"} : b.audio;
          return a << path;
        };
        flags[i] = encode(ffmpeg, arguments(b.video)) ||
                   (!b.fallback.isEmpty() && encode(ffmpeg, arguments(b.fallback)));
      });
    for (qsizetype i = 0; i < libraryBases.size(); ++i)
      jobs << QtConcurrent::run(&encoders, [&, i] {
        const auto &b = libraryBases[i];
        const QString path = baseDir + "/" + b.name;
        flags[bases.size() + i] =
            encode(ffmpeg, tiny + b.video + QStringList{"-an", path}) ||
            (!b.fallback.isEmpty() &&
             encode(ffmpeg, tiny + b.fallback + QStringList{"-an", path}));
      });
    for (auto &job : jobs)
      job.waitForFinished();
    for (qsizetype i = 0; i < bases.size(); ++i)
      if (made[i])
        baseClips << baseDir + "/" + bases[i].name;
      else
        skipped << bases[i].name + " (koder)";
    for (qsizetype i = 0; i < libraryBases.size(); ++i)
      if (made[bases.size() + i])
        libraryClips << baseDir + "/" + libraryBases[i].name;
      else
        skipped << libraryBases[i].name + " (koder)";
  }
  check(baseClips.size() >= 10 && libraryClips.size() >= 8,
        QString("fixtures: %1 base clips, %2 library clips")
            .arg(baseClips.size())
            .arg(libraryClips.size()));
  // Every base clip must thumbnail: the damage is measured against a
  // working file.
  {
    const auto results = directAll(baseClips + libraryClips, 8);
    const QStringList all = baseClips + libraryClips;
    for (qsizetype i = 0; i < all.size(); ++i)
      check(results[i].image && results[i].durationMs > 0,
            QFileInfo(all[i]).fileName() + ": base clip thumbnails: " +
                results[i].error);
  }
  for (const auto &clip : baseClips + libraryClips)
    stamp(clip);
  auto clipOf = [&](const QString &name) {
    return baseClips.contains(baseDir + "/" + name) ? baseDir + "/" + name
                                                    : baseClips.value(0);
  };

  // --------------------------------------------- 1. the broken corpus ---
  watchdog.phase("corpus: writing", 120);
  QStringList corpus;
  for (const auto &clip : baseClips) {
    const QFileInfo info(clip);
    const QString ext = info.suffix(), stem = info.completeBaseName();
    const QByteArray bytes = readFile(clip);
    Rng rng(seedOf(info.fileName()));
    auto samples = generic(bytes, rng) + structural(bytes, ext, rng);
    int index = 0;
    for (const auto &sample : samples) {
      const QString path = QString("%1/%2__%3-%4.%5")
                               .arg(corpusDir, stem, sample.tag)
                               .arg(index++)
                               .arg(ext);
      if (writeFile(path, sample.bytes)) {
        corpus << path;
        stamp(path);
      }
    }
  }
  note(QString("corpus: %1 broken files from %2 clips")
           .arg(corpus.size())
           .arg(baseClips.size()));

  QVector<Direct> corpusDirect;
  if (wanted("corpus")) {
    watchdog.phase("corpus: VideoSource::thumbnail on 16 threads", 600);
    QElapsedTimer clock;
    clock.start();
    corpusDirect = directAll(corpus, 16);
    QVector<qint64> times;
    int images = 0, atLimit = 0;
    for (qsizetype i = 0; i < corpus.size(); ++i) {
      const auto &r = corpusDirect[i];
      times << r.ms;
      images += r.image ? 1 : 0;
      atLimit += r.ms >= probeLimitMs - 200 ? 1 : 0;
      check(r.ms <= scaled(perFileBoundMs),
            QString("%1: ended in %2 ms (bound %3 ms)")
                .arg(QFileInfo(corpus[i]).fileName())
                .arg(r.ms)
                .arg(perFileBoundMs));
      if (r.ms >= probeLimitMs - 200)
        note(QString("   slow: %1 %2 ms %3")
                 .arg(QFileInfo(corpus[i]).fileName())
                 .arg(r.ms)
                 .arg(r.error));
    }
    note(QString("corpus direct: %1 thumbnails, %2 failures, %3 at a tool "
                 "time limit, %4 s wall; per file %5")
             .arg(images)
             .arg(corpus.size() - images)
             .arg(atLimit)
             .arg(clock.elapsed() / 1000.0, 0, 'f', 1)
             .arg(spread(times)));
  }
  expectNoTools("corpus direct");

  if (wanted("corpus")) {
    watchdog.phase("corpus: through 4 thumbnail caches", 900);
    QList<std::shared_ptr<ThumbnailCache>> caches;
    QList<Batch> batches(4);
    QList<Batch *> pointers;
    for (int k = 0; k < 4; ++k) {
      caches << std::make_shared<ThumbnailCache>();
      batches[k].cache = caches.last().get();
      batches[k].salt = 1;
      pointers << &batches[k];
    }
    for (qsizetype i = 0; i < corpus.size(); ++i)
      batches[i % 4].items << media(corpus[i]);
    QElapsedTimer clock;
    clock.start();
    const qint64 limit =
        scaled(std::max<qint64>(120000, corpus.size() / 4 * 2000));
    check(settle(pointers, limit),
          QString("corpus through the cache: every request ended within %1 s")
              .arg(limit / 1000));
    const qint64 wall = clock.elapsed();
    int images = 0, mismatches = 0, unresolved = 0;
    qint64 directSerial = 0;
    for (qsizetype i = 0; i < corpus.size(); ++i) {
      const auto &o = batches[i % 4].out[i / 4];
      const auto &d = corpusDirect[i];
      directSerial += d.ms;
      images += o.image ? 1 : 0;
      unresolved += o.resolved ? 0 : 1;
      // Outcomes agree unless the direct run was near a time limit.
      if (o.resolved && d.ms < 2000 && o.image != d.image) {
        ++mismatches;
        check(false, QString("%1: cache %2, direct %3 (%4)")
                         .arg(QFileInfo(corpus[i]).fileName())
                         .arg(word(o.image))
                         .arg(word(d.image))
                         .arg(d.error));
      }
    }
    note(QString("corpus via 4 caches: %1 thumbnails, %2 failures, %3 "
                 "unresolved, %4 outcome mismatches; %5 s wall (direct "
                 "serial sum %6 s, 4 lanes)")
             .arg(images)
             .arg(corpus.size() - images - unresolved)
             .arg(unresolved)
             .arg(mismatches)
             .arg(wall / 1000.0, 0, 'f', 1)
             .arg(directSerial / 1000.0, 0, 'f', 1));
    QElapsedTimer closing;
    closing.start();
    caches.clear();
    check(closing.elapsed() < scaled(1000),
          QString("corpus caches closed in %1 ms").arg(closing.elapsed()));
  }
  expectNoTools("corpus cache");

  // ------------------------------------------------- 1b. special files ---
  watchdog.phase("special files", 300);
  enum class Expect { Thumbnail, Failure, Either };
  struct Special {
    QString path;
    Expect expect;
    qint64 maxMs, minMs = 0;
  };
  QList<Special> specials;
  auto special = [&](const QString &name) { return specialDir + "/" + name; };
  const qint64 twentyGiB = 20LL * 1024 * 1024 * 1024;
  {
    const qint64 fast = scaled(500), tool = scaled(3000);
    writeFile(special("zero-length.mp4"), {});
    specials.append({special("zero-length.mp4"), Expect::Failure, fast});
    if (encode(ffmpeg, sound + QStringList{"-vn", "-c:a", "aac",
                                           special("audio-only.mp4")}))
      specials.append({special("audio-only.mp4"), Expect::Failure, tool});
    else
      skipped << "audio-only.mp4";
    if (encode(ffmpeg, sound + QStringList{"-vn", "-c:a", "libopus",
                                           special("audio-only.mkv")}))
      specials.append({special("audio-only.mkv"), Expect::Failure, tool});
    else
      skipped << "audio-only.mkv";
    for (const auto &[name, codec] : QList<QPair<QString, QStringList>>{
             {"one-frame.mp4", {"-c:v", "libx264", "-preset", "ultrafast"}},
             {"one-frame.mkv", {"-c:v", "mpeg4"}},
             {"one-frame.mpg", {"-c:v", "mpeg1video", "-f", "mpeg"}}}) {
      if (encode(ffmpeg, QStringList{"-f", "lavfi", "-i",
                                     "testsrc2=size=128x96:rate=25"} +
                             QStringList{"-frames:v", "1"} + codec +
                             QStringList{special(name)}))
        specials.append({special(name), Expect::Thumbnail, tool});
      else
        skipped << name;
    }
    // 20 GiB sparse files with a valid start: the index is read, not the
    // file (a thumbnail within the normal time).
    for (const auto &[name, source] : QList<QPair<QString, QString>>{
             {"sparse-valid.mp4", clipOf("h264-aac.mp4")},
             {"sparse-faststart.m4v", clipOf("h264-faststart.m4v")},
             {"sparse-valid.mkv", clipOf("vp9-opus.mkv")}}) {
      QFile::copy(source, special(name));
      QFile file(special(name));
      if (file.open(QIODevice::ReadWrite) && file.resize(twentyGiB))
        specials.append({special(name), Expect::Thumbnail, tool});
      else
        skipped << name;
    }
    // A matroska header followed by 20 GiB of nothing, and a program stream
    // padded to 20 GiB: ffprobe scans for data until it is stopped at its
    // time limit.
    writeFile(special("sparse-header.mkv"), readFile(clipOf("hevc.mkv")).left(300));
    QFile::copy(clipOf("mpeg1.mpg"), special("sparse-padded.mpg"));
    for (const QString name : {"sparse-header.mkv", "sparse-padded.mpg"}) {
      QFile file(special(name));
      if (file.open(QIODevice::ReadWrite) && file.resize(twentyGiB))
        specials.append({special(name), Expect::Either,
                         scaled(perFileBoundMs)});
      else
        skipped << name;
    }
    // Things that are not regular readable files.
    auto link = [&](const char *target, const QString &name) {
      if (::symlink(target, QFile::encodeName(special(name)).constData()) == 0)
        return true;
      skipped << name;
      return false;
    };
    if (link("loop-b.mp4", "loop-a.mp4") && link("loop-a.mp4", "loop-b.mp4"))
      specials.append({special("loop-a.mp4"), Expect::Failure, fast});
    if (link("/dev/zero", "device.mp4"))
      specials.append({special("device.mp4"), Expect::Failure, fast});
    if (link("missing.mp4", "dangling.mp4"))
      specials.append({special("dangling.mp4"), Expect::Failure, fast});
    QDir().mkpath(special("folder.mp4"));
    specials.append({special("folder.mp4"), Expect::Failure, fast});
    if (::mkfifo(QFile::encodeName(special("pipe.mp4")).constData(), 0600) == 0)
      specials.append({special("pipe.mp4"), Expect::Failure, fast});
    else
      skipped << "pipe.mp4";
    QFile::copy(clipOf("h264-aac.mp4"), special("locked.mp4"));
    QFile::setPermissions(special("locked.mp4"), QFileDevice::Permissions());
    // root reads it anyway
    specials.append({special("locked.mp4"),
                     ::geteuid() == 0 ? Expect::Either : Expect::Failure,
                     ::geteuid() == 0 ? tool : fast});
  }
  for (const auto &s : specials)
    if (QFileInfo(s.path).isFile())
      stamp(s.path);
  // The process itself never reads a 20 GiB file: only the 400-byte sniff.
  if (wanted("special") && QFileInfo::exists(special("sparse-valid.mp4"))) {
    const qint64 before = bytesRead();
    const auto r = direct(special("sparse-valid.mp4"));
    const qint64 read = bytesRead() - before;
    check(before < 0 || read < 4 * 1024 * 1024,
          QString("sparse 20 GiB file: this process read %1 bytes").arg(read));
    note(QString("sparse-valid.mp4 (20 GiB): %1 in %2 ms, this process read "
                 "%3 KiB")
             .arg(r.image ? "thumbnail" : "failure: " + r.error)
             .arg(r.ms)
             .arg(read / 1024));
  }
  QHash<QString, Direct> specialDirect;
  if (wanted("special")) {
    QStringList paths;
    for (const auto &s : specials)
      paths << s.path;
    const auto results = directAll(paths, 16);
    for (qsizetype i = 0; i < specials.size(); ++i) {
      const auto &s = specials[i];
      const auto &r = results[i];
      specialDirect.insert(s.path, r);
      const QString name = QFileInfo(s.path).fileName();
      note(QString("   %1: %2 in %3 ms %4")
               .arg(name, word(r.image))
               .arg(r.ms)
               .arg(r.error));
      check(r.ms <= s.maxMs,
            QString("%1: ended in %2 ms (limit %3 ms)").arg(name).arg(r.ms).arg(s.maxMs));
      check(s.expect == Expect::Either ||
                r.image == (s.expect == Expect::Thumbnail),
            QString("%1: %2 (%3)").arg(name, word(r.image), r.error));
    }
  }
  expectNoTools("special files direct");
  // The same files through two caches (the two time-limit cases in
  // separate lanes); outcomes as above.
  if (wanted("special")) {
    auto first = std::make_unique<ThumbnailCache>(),
         second = std::make_unique<ThumbnailCache>();
    Batch a, b;
    a.cache = first.get();
    b.cache = second.get();
    a.salt = b.salt = 2;
    bool toggle = false;
    for (const auto &s : specials) {
      // QFileInfo of a FIFO or a loop: size 0, as the library sees them.
      ((toggle = !toggle) ? a : b).items << media(s.path);
    }
    QElapsedTimer clock;
    clock.start();
    check(settle({&a, &b}, scaled(2 * perFileBoundMs + 30000)),
          "special files through the cache: every request ended");
    for (auto *batch : {&a, &b})
      for (qsizetype i = 0; i < batch->items.size(); ++i) {
        const auto &path = batch->items[i].path;
        const auto it = std::find_if(specials.begin(), specials.end(),
                                     [&](const Special &s) {
                                       return QFileInfo(s.path).absoluteFilePath() == path;
                                     });
        if (it == specials.end())
          continue;
        const auto &o = batch->out[i];
        check(o.resolved && (it->expect == Expect::Either ||
                             o.image == (it->expect == Expect::Thumbnail)),
              QString("%1 through the cache: %2")
                  .arg(QFileInfo(path).fileName(),
                       o.resolved ? word(o.image) : QString("no answer")));
      }
    note(QString("special files via 2 caches: %1 ms wall").arg(clock.elapsed()));
    QElapsedTimer closing;
    closing.start();
    first.reset();
    second.reset();
    check(closing.elapsed() < scaled(1000),
          QString("special caches closed in %1 ms").arg(closing.elapsed()));
  }
  expectNoTools("special files cache");

  // Files changed while their job runs: grown, deleted before the probe or
  // before the frame, swapped for a FIFO after the content check. The slow
  // tools mark their start and wait 0.3 s before running the real tool.
  if (wanted("changed")) {
    watchdog.phase("files changed during the job", 300);
    struct Changing {
      QString name;
      int trigger; // act at this many tool starts for the file
      std::function<void(const QString &, std::atomic_bool &)> act;
    };
    auto appendWhileRunning = [&](const QString &path, std::atomic_bool &stop) {
      const QByteArray chunk = readFile(clipOf("mpeg1.mpg"));
      QFile file(path);
      if (!file.open(QIODevice::Append))
        return;
      while (!stop.load()) {
        file.write(chunk);
        file.flush();
        QThread::msleep(5);
      }
    };
    auto remove = [](const QString &path, std::atomic_bool &) {
      QFile::remove(path);
    };
    auto swapForFifo = [](const QString &path, std::atomic_bool &) {
      const QByteArray fifo = QFile::encodeName(path + ".fifo");
      if (::mkfifo(fifo.constData(), 0600) == 0)
        ::rename(fifo.constData(), QFile::encodeName(path).constData());
    };
    const QList<Changing> cases{
        {"growing.mpg", 1, appendWhileRunning},
        {"deleted-before-probe.mp4", 1, remove},
        {"deleted-before-frame.mp4", 2, remove},
        {"swapped-for-fifo.mp4", 1, swapForFifo}};
    auto prepare = [&](const QString &name) {
      const QString path = special(name);
      QFile::remove(path);
      QFile::copy(name.endsWith(".mpg") ? clipOf("mpeg1.mpg")
                                        : clipOf("h264-aac.mp4"),
                  path);
      return path;
    };
    // Acts on the file once the slow tool for it started `trigger` times.
    auto coordinate = [&](const Changing &c, const QString &path,
                          std::atomic_bool &finished) {
      return std::thread([&c, path, &finished, &spawns] {
        std::atomic_bool stop{false};
        while (!finished.load() &&
               countFiles(spawns, c.name + ".*") < c.trigger)
          QThread::msleep(2);
        if (finished.load())
          return;
        if (c.name.startsWith("growing")) {
          std::thread writer([&] { c.act(path, stop); });
          while (!finished.load())
            QThread::msleep(5);
          stop.store(true);
          writer.join();
        } else
          c.act(path, stop);
      });
    };
    VideoSource::setTools(slowFfmpeg, slowFfprobe);
    clearFiles(spawns);
    std::vector<std::thread> coordinators;
    std::vector<std::unique_ptr<std::atomic_bool>> finished;
    QStringList paths;
    for (const auto &c : cases) {
      paths << prepare(c.name);
      finished.push_back(std::make_unique<std::atomic_bool>(false));
    }
    for (qsizetype i = 0; i < cases.size(); ++i)
      coordinators.push_back(coordinate(cases[i], paths[i], *finished[size_t(i)]));
    QVector<Direct> results(cases.size());
    {
      QThreadPool pool;
      pool.setMaxThreadCount(int(cases.size()));
      QList<QFuture<void>> futures;
      Direct *slots = results.data();
      for (qsizetype i = 0; i < cases.size(); ++i)
        futures << QtConcurrent::run(&pool, [&, slots, i] {
          slots[i] = direct(paths[i]);
          finished[size_t(i)]->store(true);
        });
      for (auto &f : futures)
        f.waitForFinished();
    }
    for (auto &t : coordinators)
      t.join();
    for (qsizetype i = 0; i < cases.size(); ++i) {
      const auto &r = results[i];
      note(QString("   %1: %2 in %3 ms %4")
               .arg(cases[i].name, word(r.image))
               .arg(r.ms)
               .arg(r.error));
      check(r.ms <= scaled(perFileBoundMs + 1000),
            QString("%1: ended in %2 ms").arg(cases[i].name).arg(r.ms));
      if (cases[i].name.startsWith("deleted"))
        check(!r.image, cases[i].name + ": no thumbnail of a deleted file");
      if (cases[i].name.startsWith("swapped"))
        check(!r.image, "swapped for a FIFO: no thumbnail");
    }
    expectNoTools("changed files direct");
    // The same through a cache, one after the other in its lane. The FIFO
    // swap costs a full probe time limit: large run only.
    clearFiles(spawns);
    for (auto &f : finished)
      f->store(false);
    coordinators.clear();
    QList<qsizetype> chosen;
    for (qsizetype i = 0; i < cases.size(); ++i)
      if (fullScale() || !cases[i].name.startsWith("swapped"))
        chosen << i;
    auto cache = std::make_unique<ThumbnailCache>();
    QList<Batch> batches(chosen.size());
    QList<Batch *> pointers;
    for (qsizetype k = 0; k < chosen.size(); ++k) {
      const auto i = chosen[k];
      const QString path = prepare(cases[i].name);
      coordinators.push_back(coordinate(cases[i], path, *finished[size_t(i)]));
      batches[k].cache = cache.get();
      batches[k].salt = 3;
      batches[k].items << media(path);
      pointers << &batches[k];
    }
    QElapsedTimer clock;
    clock.start();
    // One batch at a time, so each coordinator acts on its own job.
    for (qsizetype k = 0; k < chosen.size(); ++k) {
      check(settle({pointers[k]}, scaled(perFileBoundMs + 5000)),
            cases[chosen[k]].name + " through the cache: ended");
      finished[size_t(chosen[k])]->store(true);
      const auto &o = batches[k].out.value(0);
      note(QString("   %1 via the cache: %2 at %3 ms")
               .arg(cases[chosen[k]].name,
                    o.resolved ? word(o.image) : QString("no answer"))
               .arg(clock.elapsed()));
      if (cases[chosen[k]].name.startsWith("deleted"))
        check(o.resolved && !o.image,
              cases[chosen[k]].name + " via the cache: failure");
    }
    for (auto &t : coordinators)
      t.join();
    check(destroyTimed(cache) < scaled(1000), "changed-files cache closed");
    VideoSource::setTools(ffmpeg, ffprobe);
  }
  // The window between the content check and the tool opening the file:
  // a FIFO there costs exactly the probe's time limit.
  if (wanted("changed") && QFileInfo::exists(special("pipe.mp4"))) {
    QElapsedTimer clock;
    clock.start();
    bool threw = false;
    try {
      VideoSource::probe(special("pipe.mp4"), token(), 300);
    } catch (const std::exception &) {
      threw = true;
    }
    check(threw && clock.elapsed() < scaled(1500),
          QString("probe of a FIFO stopped at its limit (%1 ms)")
              .arg(clock.elapsed()));
  }
  expectNoTools("changed files");

  // ------------------------------------------------ 2. many videos ---
  watchdog.phase("library: writing", 300);
  const int videoCount = fullScale() ? 2000 : 300,
            photoCount = fullScale() ? 1000 : 150;
  QVector<Media> library;
  {
    QStringList photoBases;
    for (int k = 0; k < 4; ++k) {
      QImage image(1024, 768, QImage::Format_RGB888);
      for (int y = 0; y < image.height(); ++y) {
        auto *line = image.scanLine(y);
        for (int x = 0; x < image.width(); ++x) {
          line[3 * x] = uchar(x * (k + 1));
          line[3 * x + 1] = uchar(y * 2 + k * 40);
          line[3 * x + 2] = uchar((x ^ y) + k * 60);
        }
      }
      const QString png = baseDir + QString("/photo%1.png").arg(k);
      check(image.save(png), "photo written");
      if (k % 2) {
        const QString jpg = baseDir + QString("/photo%1.jpg").arg(k);
        try {
          vips::VImage::new_from_file(QFile::encodeName(png).constData())
              .jpegsave(QFile::encodeName(jpg).constData());
          photoBases << jpg;
        } catch (const std::exception &) {
          photoBases << png;
        }
      } else
        photoBases << png;
    }
    QStringList paths;
    for (int i = 0; i < videoCount; ++i) {
      const QString source = libraryClips[i % libraryClips.size()];
      const QString path = libraryDir + QString("/v%1.%2")
                                            .arg(i, 5, 10, QChar('0'))
                                            .arg(QFileInfo(source).suffix());
      QFile::copy(source, path);
      paths << path;
    }
    for (int i = 0; i < photoCount; ++i) {
      const QString source = photoBases[i % photoBases.size()];
      const QString path = libraryDir + QString("/p%1.%2")
                                            .arg(i, 5, 10, QChar('0'))
                                            .arg(QFileInfo(source).suffix());
      QFile::copy(source, path);
      paths << path;
    }
    Rng rng(seedOf("library"));
    for (qsizetype i = paths.size() - 1; i > 0; --i)
      paths.swapItemsAt(i, rng.below(i + 1));
    for (const auto &path : paths) {
      library << media(path);
      stamp(path);
    }
  }
  QVector<Media> libraryVideos, libraryPhotos;
  for (const auto &m : library)
    (m.video ? libraryVideos : libraryPhotos) << m;

  // Photo latency: alone, beside a busy video lane, beside a hanging one.
  struct Latency {
    QVector<qint64> photos;
    int videos = 0;
  };
  auto latencyRun = [&](const QString &name, const QVector<Media> &items,
                        qint64 salt, qint64 durationMs) {
    auto cache = std::make_unique<ThumbnailCache>();
    Latency result;
    {
      Library lib(*cache, items, salt, 40);
      Rng rng(seedOf(name));
      StormPlan plan;
      plan.durationMs = durationMs;
      plan.scrollMinMs = 300;
      plan.scrollMaxMs = 500;
      plan.forward = true;
      storm(lib, rng, plan);
      result.photos = lib.photoMs;
      result.videos = lib.videosDone;
      const int pending = cache->pendingCount();
      const qint64 closed = destroyTimed(cache);
      check(closed < scaled(1000),
            QString("%1: cache closed in %2 ms mid-storm").arg(name).arg(closed));
      note(QString("photo latency, %1: %2; videos done %3, pending at close "
                   "%4, closed in %5 ms")
               .arg(name, spread(result.photos))
               .arg(result.videos)
               .arg(pending)
               .arg(closed));
    }
    expectNoTools(name);
    return result;
  };
  QVector<Media> mixed; // two videos for each photo
  for (int i = 0, v = 0, p = 0; i < 180; ++i)
    mixed << (i % 3 == 2 ? libraryPhotos[p++ % libraryPhotos.size()]
                         : libraryVideos[v++ % libraryVideos.size()]);
  if (wanted("latency")) {
    const qint64 latencyMs = fullScale() ? 10000 : 2000;
    watchdog.phase("photo latency", 120);
    const auto alone = latencyRun("photos alone", libraryPhotos.mid(0, 90), 100,
                                  latencyMs);
    const auto busy = latencyRun("videos in the lane (real ffmpeg)", mixed, 101,
                                 latencyMs);
    VideoSource::setTools(hang, hang);
    const auto hanging = latencyRun("hanging ffprobe in the lane", mixed, 102,
                                    latencyMs);
    VideoSource::setTools(ffmpeg, ffprobe);
    const qint64 photoLimit =
        scaled(std::max<qint64>(500, 4 * percentile(alone.photos, 0.95)));
    for (const auto *run : {&busy, &hanging}) {
      check(!run->photos.isEmpty() &&
                percentile(run->photos, 0.95) <= photoLimit &&
                *std::max_element(run->photos.begin(), run->photos.end()) <=
                    scaled(2000),
            QString("photos beside videos: p95 %1 ms (limit %2), max %3 ms "
                    "(limit %4)")
                .arg(percentile(run->photos, 0.95))
                .arg(photoLimit)
                .arg(run->photos.isEmpty()
                         ? -1
                         : *std::max_element(run->photos.begin(),
                                             run->photos.end()))
                .arg(scaled(2000)));
    }
    check(busy.videos > 0, "the video lane made progress beside the photos");
  }

  // More cells bound than the request queue takes (a wide library panel):
  // hanging videos first, photos after them. The photos must still come.
  if (wanted("queue")) {
    watchdog.phase("photos behind a full video queue", 60);
    VideoSource::setTools(hang, hang);
    QVector<Media> crowd = libraryVideos.mid(0, std::min<int>(230, int(libraryVideos.size())));
    const int photosAt = int(crowd.size());
    crowd += libraryPhotos.mid(0, 12);
    auto cache = std::make_unique<ThumbnailCache>();
    QVector<qint64> photoTimes;
    {
      Library lib(*cache, crowd, 103, int(crowd.size()));
      QElapsedTimer clock;
      clock.start();
      while (clock.elapsed() < scaled(6000)) {
        spin(5);
        bool photosDone = true;
        for (int i = photosAt; i < crowd.size(); ++i)
          photosDone = photosDone && lib.done[i];
        if (photosDone)
          break;
      }
      int done = 0;
      for (int i = photosAt; i < crowd.size(); ++i)
        done += lib.done[i] ? 1 : 0;
      photoTimes = lib.photoMs;
      note(QString("photos behind %1 hanging videos: %2 of %3 done in %4 ms; %5")
               .arg(photosAt)
               .arg(done)
               .arg(crowd.size() - photosAt)
               .arg(clock.elapsed())
               .arg(spread(photoTimes)));
      check(done == crowd.size() - photosAt &&
                (photoTimes.isEmpty() ||
                 *std::max_element(photoTimes.begin(), photoTimes.end()) <=
                     scaled(2000)),
            QString("photos are not held up by a full video queue (%1 of %2 "
                    "in 6 s)")
                .arg(done)
                .arg(crowd.size() - photosAt));
    }
    check(destroyTimed(cache) < scaled(1000), "crowded cache closed");
    VideoSource::setTools(ffmpeg, ffprobe);
    expectNoTools("full video queue");
  }

  // The library storm: random scrolling with jumps, photo opens (pause)
  // and a hidden panel, then a sweep until every cell has its thumbnail.
  QVector<qint64> stormDurations;
  if (wanted("storm")) {
    watchdog.phase("library storm", fullScale() ? 1800 : 240);
    Sampler sampler;
    trimMemory();
    const int fdsBefore = fdCount(), threadsBefore = threadCount();
    const qint64 rssBefore = rssKiB();
    auto cache = std::make_unique<ThumbnailCache>();
    Library lib(*cache, library, 200, 40);
    Rng rng(seedOf("storm"));
    StormPlan plan;
    plan.durationMs = fullScale() ? 30000 : 6000;
    plan.pauses = plan.hides = true;
    QElapsedTimer clock;
    clock.start();
    storm(lib, rng, plan, &sampler);
    const int afterStorm = lib.completed;
    const bool all = sweep({&lib}, scaled(qint64(library.size()) * 400 + 60000),
                           &sampler);
    const qint64 wall = clock.elapsed();
    sampler.tick(true);
    check(all, QString("library: every cell got its thumbnail (%1 of %2)")
                   .arg(lib.completed)
                   .arg(library.size()));
    check(lib.lostWakeups == 0,
          QString("library: no cell left waiting without a request (%1 times)")
              .arg(lib.lostWakeups));
    int unknown = 0;
    for (int i = 0; i < library.size(); ++i)
      if (library[i].video && lib.done[i] && lib.durations[i] <= 0)
        ++unknown;
    check(unknown == 0, QString("library: %1 videos without a duration").arg(unknown));
    stormDurations = lib.durations;
    note(QString("library storm: %1 videos + %2 photos, %3 s (%4 done during "
                 "the storm phase); %5 scrolls, %6 photo opens, %7 hidden "
                 "panels; source decodes (videos + photos) %8")
             .arg(videoCount)
             .arg(photoCount)
             .arg(wall / 1000.0, 0, 'f', 1)
             .arg(afterStorm)
             .arg(lib.scrolls)
             .arg(lib.pauses)
             .arg(lib.hides)
             .arg(cache->sourceDecodes()));
    note("   threads at the end: " + threadNames());
    note(QString("   photo latency (visible, not paused): %1").arg(spread(lib.photoMs)));
    note(QString("   video latency (visible, not paused): %1").arg(spread(lib.videoMs)));
    note(QString("   fds %1 → max %2, threads %3 → max %4, RSS %5 → max %6 MiB")
             .arg(fdsBefore)
             .arg(sampler.maxFds)
             .arg(threadsBefore)
             .arg(sampler.maxThreads)
             .arg(rssBefore / 1024)
             .arg(sampler.maxRss / 1024));
    check(fdsBefore < 0 || sampler.maxFds <= fdsBefore + 40,
          QString("library: descriptors bounded (%1 → %2)").arg(fdsBefore).arg(sampler.maxFds));
    check(threadsBefore < 0 || sampler.maxThreads <= threadsBefore + 40,
          QString("library: threads bounded (%1 → %2)")
              .arg(threadsBefore)
              .arg(sampler.maxThreads));
    check(destroyTimed(cache) < scaled(1000), "library cache closed");
  }
  expectNoTools("library storm");

  // A new cache reads every video thumbnail and its duration back from the
  // disk records: the tools would fail and count each start.
  if (wanted("storm")) {
    watchdog.phase("disk records read back", 300);
    VideoSource::setTools(countFail, countFail);
    clearFiles(spawns);
    auto cache = std::make_unique<ThumbnailCache>();
    Batch batch;
    batch.cache = cache.get();
    batch.salt = 200;
    batch.items = library;
    QElapsedTimer clock;
    clock.start();
    check(settle({&batch}, scaled(120000)), "disk records: every request ended");
    int images = 0, durationsMatch = 0;
    for (qsizetype i = 0; i < library.size(); ++i) {
      const auto &o = batch.out[i];
      images += o.image ? 1 : 0;
      if (library[i].video && o.image && o.durationMs == stormDurations[i])
        ++durationsMatch;
    }
    const int started = countFiles(spawns, "fail.*");
    note(QString("disk records: %1 of %2 thumbnails, %3 of %4 durations equal, "
                 "%5 tool starts, %6 ms")
             .arg(images)
             .arg(library.size())
             .arg(durationsMatch)
             .arg(videoCount)
             .arg(started)
             .arg(clock.elapsed()));
    check(images == library.size() && durationsMatch == videoCount &&
              started == 0,
          "disk records: every thumbnail and duration without a tool");
    destroyTimed(cache);
    VideoSource::setTools(ffmpeg, ffprobe);
  }

  // Identical cycles with fresh caches: descriptors, threads and memory at
  // quiet points must not grow from one cycle to the next.
  if (wanted("cycles")) {
    watchdog.phase("repeated cycles", fullScale() ? 900 : 240);
    const int cycles = fullScale() ? 8 : 4;
    const int videos = fullScale() ? 200 : 20, photos = fullScale() ? 100 : 10;
    QVector<Media> set = libraryVideos.mid(0, videos) + libraryPhotos.mid(0, photos);
    QVector<int> fds, threads, vipsThreads;
    QVector<qint64> rss;
    for (int k = 0; k < cycles; ++k) {
      {
        auto cache = std::make_unique<ThumbnailCache>();
        Library lib(*cache, set, 1000 + k, 20);
        Rng rng(seedOf("cycle") + quint64(k));
        StormPlan plan;
        plan.durationMs = 800;
        plan.pauses = true;
        storm(lib, rng, plan);
        check(sweep({&lib}, scaled(qint64(set.size()) * 500 + 30000)),
              QString("cycle %1: every cell done").arg(k));
        destroyTimed(cache);
      }
      spin(100);
      trimMemory();
      fds << fdCount();
      threads << threadsNamed("libvips", false);
      vipsThreads << threadsNamed("libvips", true);
      rss << rssKiB();
    }
    QStringList table;
    for (int k = 0; k < cycles; ++k)
      table << QString("%1/%2+%3/%4")
                   .arg(fds[k])
                   .arg(threads[k])
                   .arg(vipsThreads[k])
                   .arg(rss[k] / 1024);
    note(QString("cycles (fds/threads+idle libvips workers/RSS MiB at rest): %1")
             .arg(table.join("  ")));
    if (fds.first() >= 0) {
      const int fdBase = fds[1], threadBase = threads[1];
      check(*std::max_element(fds.begin() + 1, fds.end()) <= fdBase + 2,
            "cycles: descriptors flat after the first");
      check(*std::max_element(threads.begin() + 1, threads.end()) <=
                threadBase + 2,
            "cycles: threads flat after the first");
      check(*std::max_element(vipsThreads.begin(), vipsThreads.end()) <= 64,
            "cycles: idle libvips workers bounded");
#ifndef PRISM_STRESS_SANITIZED // ASan keeps freed memory in quarantine:
      // there LeakSanitizer is the leak check, not the resident size.
      check(rss.last() - rss[1] <= (fullScale() ? 32 : 16) * 1024,
            QString("cycles: memory flat after the first (+%1 KiB)")
                .arg(rss.last() - rss[1]));
#endif
    }
  }
  expectNoTools("repeated cycles");

  // ------------------------------------------------- 3. concurrency ---
  if (wanted("caches")) {
    watchdog.phase("three caches at once", 600);
    // Two caches with the same keys write the same disk records at once.
    const QVector<Media> set = library.mid(0, fullScale() ? 600 : 60);
    std::vector<std::unique_ptr<ThumbnailCache>> caches;
    std::vector<std::unique_ptr<Library>> libraries;
    QList<Library *> pointers;
    for (int k = 0; k < 3; ++k) {
      caches.push_back(std::make_unique<ThumbnailCache>());
      libraries.push_back(std::make_unique<Library>(*caches.back(), set,
                                                    k < 2 ? 300 : 301, 30));
      pointers << libraries.back().get();
    }
    QElapsedTimer clock;
    clock.start();
    check(sweep(pointers, scaled(qint64(set.size()) * 500 + 60000)),
          "three caches: every cell done in each");
    int lost = 0;
    for (auto *lib : pointers)
      lost += lib->lostWakeups;
    check(lost == 0, QString("three caches: %1 lost wakeups").arg(lost));
    note(QString("three caches over %1 items: %2 ms").arg(set.size()).arg(clock.elapsed()));
    libraries.clear();
    QElapsedTimer closing;
    closing.start();
    caches.clear();
    check(closing.elapsed() < scaled(1000), "three caches closed");
  }
  expectNoTools("three caches");

  if (wanted("threads")) {
    watchdog.phase("VideoSource::thumbnail from 16 threads", 600);
    QStringList paths = corpus;
    if (!fullScale()) {
      Rng rng(seedOf("threads"));
      QStringList chosen;
      for (int i = 0; i < 160 && !paths.isEmpty(); ++i)
        chosen << paths.takeAt(rng.below(paths.size()));
      paths = chosen;
    }
    for (const QString name : {"folder.mp4", "pipe.mp4", "loop-a.mp4",
                               "device.mp4", "zero-length.mp4", "locked.mp4",
                               "one-frame.mp4", "audio-only.mp4"})
      if (QFileInfo(special(name)).exists() || QFileInfo(special(name)).isSymLink())
        paths << special(name);
    paths += baseClips;
    std::atomic_bool stop{false};
    std::atomic_int toggles{0}, checks{0};
    // Tools swapped and looked up while jobs run: the real ones and the
    // wrappers that run them (for these names), so outcomes do not change.
    // (A missing tool fails every call at once: tests/video.cpp has it.)
    std::thread toggler([&] {
      Rng rng(7);
      while (!stop.load()) {
        if (rng.below(2) == 0)
          VideoSource::setTools(selectFfmpeg, selectFfprobe);
        else
          VideoSource::setTools(ffmpeg, ffprobe);
        VideoSource::available();
        ++toggles;
        QThread::usleep(500);
      }
      VideoSource::setTools(ffmpeg, ffprobe);
    });
    std::thread checker([&] {
      while (!stop.load()) {
        for (const QString name : {"pipe.mp4", "loop-a.mp4", "device.mp4", "folder.mp4"})
          VideoSource::checkFile(special(name));
        ++checks;
      }
    });
    // A quarter of the calls are cancelled after a random delay.
    std::mutex cancelLock;
    QList<QPair<qint64, VideoSource::Token>> cancels;
    QElapsedTimer clock;
    clock.start();
    std::thread canceller([&] {
      while (!stop.load()) {
        {
          std::lock_guard<std::mutex> lock(cancelLock);
          for (qsizetype i = 0; i < cancels.size();)
            if (cancels[i].first <= clock.elapsed()) {
              cancels[i].second->store(true);
              cancels.removeAt(i);
            } else
              ++i;
        }
        QThread::msleep(2);
      }
    });
    QVector<Direct> results(paths.size());
    QVector<qint64> cancelAt(paths.size(), -1), startAt(paths.size(), 0);
    {
      QThreadPool pool;
      pool.setMaxThreadCount(16);
      QList<QFuture<void>> futures;
      Direct *slots = results.data();
      qint64 *cancelSlots = cancelAt.data(), *startSlots = startAt.data();
      for (qsizetype i = 0; i < paths.size(); ++i)
        futures << QtConcurrent::run(&pool, [&, slots, cancelSlots, startSlots, i] {
          auto t = token();
          Rng rng(seedOf(paths[i]));
          startSlots[i] = clock.elapsed();
          if (rng.below(4) == 0) {
            cancelSlots[i] = rng.between(0, 150);
            std::lock_guard<std::mutex> lock(cancelLock);
            cancels.append({startSlots[i] + cancelSlots[i], t});
          }
          slots[i] = direct(paths[i], t);
        });
      for (auto &f : futures)
        f.waitForFinished();
    }
    stop.store(true);
    toggler.join();
    checker.join();
    canceller.join();
    QVector<qint64> times, cancelled;
    QMap<QString, int> outcomes;
    for (qsizetype i = 0; i < paths.size(); ++i) {
      times << results[i].ms;
      ++outcomes[results[i].image ? QString("thumbnail")
                                  : results[i].error.left(40)];
      check(results[i].ms <= scaled(perFileBoundMs),
            QString("16 threads: %1 ended in %2 ms")
                .arg(QFileInfo(paths[i]).fileName())
                .arg(results[i].ms));
      if (cancelAt[i] >= 0) {
        if (results[i].ms >= cancelAt[i]) // still running when cancelled
          cancelled << results[i].ms - cancelAt[i];
        check(results[i].ms <= cancelAt[i] + scaled(1000),
              QString("16 threads: %1 cancelled at %2 ms, ended at %3 ms")
                  .arg(QFileInfo(paths[i]).fileName())
                  .arg(cancelAt[i])
                  .arg(results[i].ms));
      }
    }
    note(QString("16 threads: %1 calls in %2 ms, per call %3; after a cancel "
                 "%4; %5 tool swaps, %6 check rounds meanwhile")
             .arg(paths.size())
             .arg(clock.elapsed())
             .arg(spread(times))
             .arg(spread(cancelled))
             .arg(toggles.load())
             .arg(checks.load()));
    QStringList histogram;
    for (auto it = outcomes.begin(); it != outcomes.end(); ++it)
      histogram << QString("%1: %2").arg(it.key()).arg(it.value());
    note("   outcomes: " + histogram.join("; "));
    VideoSource::setTools(ffmpeg, ffprobe);
  }
  expectNoTools("16 threads");

  // ------------------------------------- 4. failures that come back ---
  if (wanted("again")) {
    watchdog.phase("failures that cost again", fullScale() ? 1200 : 120);
    const QByteArray clip = readFile(clipOf("h264-aac.mp4"));
    // Photo opens (pauses) every 0.5 s must not cancel the running video
    // job: cancelled, a hanging file would start again after each one, never
    // be recorded as failed, and the good video behind it would never come.
    VideoSource::setTools(selectFfmpeg, selectFfprobe);
    clearFiles(spawns);
    writeFile(special("hang-paused.mp4"), clip);
    writeFile(special("good-after-paused.mp4"), clip);
    {
      auto cache = std::make_unique<ThumbnailCache>();
      Library lib(*cache,
                  {media(special("hang-paused.mp4")),
                   media(special("good-after-paused.mp4"))},
                  400, 2);
      QElapsedTimer clock;
      clock.start();
      qint64 arrived = -1;
      auto wait = [&](int ms) {
        QElapsedTimer step;
        step.start();
        while (step.elapsed() < ms) {
          spin(5);
          if (arrived < 0 && lib.done[1])
            arrived = clock.elapsed();
        }
      };
      while (arrived < 0 && clock.elapsed() < scaled(perFileBoundMs + 5000)) {
        wait(400);
        lib.pause(true);
        wait(100);
        lib.pause(false);
      }
      const int hangStarts = countFiles(spawns, "hang.*");
      note(QString("hanging file then a good one, a photo open every 0.5 s: "
                   "the hanging file started %1 time(s); the good video %2")
               .arg(hangStarts)
               .arg(arrived >= 0 ? QString("arrived after %1 ms").arg(arrived)
                                 : QString("never arrived")));
      check(hangStarts == 1, "photo opens do not restart a running video job");
      check(arrived >= 0, "the video behind a hanging one arrives while photos open");
      check(destroyTimed(cache) < scaled(1000), "paused cache closed");
    }
    VideoSource::setTools(ffmpeg, ffprobe);
    // A new session (a new cache) meets a file again that the last one
    // found broken at the probe's time limit: the full time again.
    if (QFileInfo::exists(special("sparse-header.mkv"))) {
      auto cache = std::make_unique<ThumbnailCache>();
      Batch batch;
      batch.cache = cache.get();
      batch.salt = 2; // the key the special-file caches used
      batch.items << media(special("sparse-header.mkv"));
      QElapsedTimer clock;
      clock.start();
      settle({&batch}, scaled(perFileBoundMs + 5000));
      note(QString("a new session asked again for sparse-header.mkv (broken at "
                   "the time limit before): %1 after %2 ms")
               .arg(batch.out.value(0).image ? "thumbnail" : "failure")
               .arg(clock.elapsed()));
      destroyTimed(cache);
    }
    // N hanging files ahead of one good video in the single video lane,
    // then a new session meets the first ones again (large run).
    VideoSource::setTools(selectFfmpeg, selectFfprobe);
    clearFiles(spawns);
    const int stuck = 50, again = 5;
    QVector<Media> queueItems;
    for (int i = 0; i < stuck; ++i) {
      const QString path = special(QString("hang-%1.mp4").arg(i, 2, 10, QChar('0')));
      writeFile(path, clip);
      queueItems << media(path);
    }
    writeFile(special("after-the-hanging.mp4"), clip);
    queueItems << media(special("after-the-hanging.mp4"));
    if (fullScale()) {
      qint64 firstSession = -1;
      {
        auto cache = std::make_unique<ThumbnailCache>();
        Library lib(*cache, queueItems, 401, int(queueItems.size()));
        QElapsedTimer clock;
        clock.start();
        while (!lib.done[stuck] &&
               clock.elapsed() <
                   scaled(qint64(stuck) * (probeLimitMs + 2000) + 20000))
          spin(10);
        firstSession = lib.done[stuck] ? clock.elapsed() : -1;
        check(lib.done[stuck], "the good video arrives after the hanging ones");
        destroyTimed(cache);
      }
      const int firstStarts = countFiles(spawns, "hang.*");
      clearFiles(spawns);
      qint64 secondSession = -1;
      {
        auto cache = std::make_unique<ThumbnailCache>();
        Batch batch;
        batch.cache = cache.get();
        batch.salt = 401;
        batch.items = queueItems.mid(0, again);
        QElapsedTimer clock;
        clock.start();
        settle({&batch}, scaled(qint64(again) * (probeLimitMs + 2000) + 10000));
        secondSession = clock.elapsed();
        destroyTimed(cache);
      }
      note(QString("%1 hanging files ahead of a good video: it arrived after "
                   "%2 ms (%3 ms per hanging file, %4 tool starts); a new "
                   "session spent %5 ms on the first %6 again (%7 tool starts)")
               .arg(stuck)
               .arg(firstSession)
               .arg(firstSession >= 0 ? firstSession / stuck : -1)
               .arg(firstStarts)
               .arg(secondSession)
               .arg(again)
               .arg(countFiles(spawns, "hang.*")));
    }
    // The longest one file can hold the lane (large run): a probe just
    // under its limit, a frame at the seek point that comes back empty just
    // under its limit, then the retry at the start hanging until its limit.
    if (fullScale()) {
      const QString slowProbe = script(
          bin, "probe-slow", "sleep 4.7\nexec " + quoted(ffprobe) + " \"$@\"");
      const QString emptyThenHang =
          script(bin, "frame-empty-then-hang",
                 "case \"$*\" in *-ss*) sleep 7.7; exit 0;; esac\nexec sleep " +
                     sleepMark);
      VideoSource::setTools(emptyThenHang, slowProbe);
      const auto r = direct(special("after-the-hanging.mp4"));
      note(QString("worst case for one file (slow probe, empty frame, hanging "
                   "retry): %1 after %2 ms (%3)")
               .arg(word(r.image))
               .arg(r.ms)
               .arg(r.error));
      check(!r.image && r.ms >= 19000 && r.ms <= scaled(perFileBoundMs),
            QString("worst case for one file within the bound (%1 ms)").arg(r.ms));
      // Probe fine, the frame hangs: the frame's own limit.
      VideoSource::setTools(hang, ffprobe);
      const auto f = direct(special("after-the-hanging.mp4"));
      note(QString("frame tool hangs: %1 after %2 ms").arg(word(f.image)).arg(f.ms));
      check(!f.image && f.ms <= scaled(9500), "hanging frame stopped at its limit");
      VideoSource::setTools(selectFfmpeg, selectFfprobe);
    }
    // Scrolling away does not stop a running job: a good video that comes
    // into view waits for the hanging one to reach its time limit.
    if (fullScale()) {
      clearFiles(spawns);
      auto cache = std::make_unique<ThumbnailCache>();
      Library lib(*cache, {queueItems[0], queueItems.last()}, 402, 1);
      spin(300);
      lib.scrollTo(1);
      QElapsedTimer clock;
      clock.start();
      while (!lib.done[1] && clock.elapsed() < scaled(15000))
        spin(10);
      note(QString("scrolled from a hanging file to a good one: it waited %1 ms")
               .arg(lib.done[1] ? clock.elapsed() : -1));
      destroyTimed(cache);
    }
    VideoSource::setTools(ffmpeg, ffprobe);
  }
  expectNoTools("failures that cost again");

  // More failing files than the failure memory holds (1024): asking for all
  // of them again starts the evicted ones again.
  if (wanted("memory")) {
    watchdog.phase("failure memory", 300);
    const int count = 1100;
    QVector<Media> broken;
    QDir().mkpath(dir + "/broken");
    for (int i = 0; i < count; ++i) {
      const QString path = dir + QString("/broken/b%1.mp4").arg(i, 5, 10, QChar('0'));
      writeFile(path, "not a video\n");
      broken << media(path);
    }
    auto cache = std::make_unique<ThumbnailCache>();
    // Scrolled through twice, 100 cells at a time, as the library asks.
    auto pass = [&] {
      const quint64 before = cache->taskStarts();
      for (int from = 0; from < count; from += 100) {
        Batch batch;
        batch.cache = cache.get();
        batch.salt = 500;
        batch.items = broken.mid(from, 100);
        check(settle({&batch}, scaled(30000)),
              QString("failing files %1+: every request ended").arg(from));
        cache->discardRequests();
      }
      return cache->taskStarts() - before;
    };
    const quint64 firstRound = pass(), secondRound = pass();
    // All of them bound at once and asked again on every change: more
    // than the memory holds, so the evicted ones keep running.
    Batch everything;
    everything.cache = cache.get();
    everything.salt = 501;
    everything.items = broken;
    const quint64 before = cache->taskStarts();
    QElapsedTimer clock;
    clock.start();
    const bool ended = settle({&everything}, 2000);
    const quint64 jobs = cache->taskStarts() - before;
    note(QString("failure memory: %1 failing files scrolled through: %2 jobs, "
                 "the second time %3 again; all %1 asked at once: %4 after "
                 "%5 ms with %6 jobs")
             .arg(count)
             .arg(firstRound)
             .arg(secondRound)
             .arg(ended ? "settled" : "still running")
             .arg(clock.elapsed())
             .arg(jobs));
    destroyTimed(cache);
  }

  // ----------------------------------------------------------- the end ---
  watchdog.phase("source files untouched", 60);
  {
    int changed = 0;
    for (auto it = stamps.begin(); it != stamps.end(); ++it) {
      const QFileInfo info(it.key());
      if (info.size() != it.value().first ||
          info.lastModified().toMSecsSinceEpoch() != it.value().second) {
        ++changed;
        check(false, it.key() + ": changed by a thumbnail job");
      }
    }
    note(QString("source files: %1 checked, %2 changed").arg(stamps.size()).arg(changed));
    QFile::setPermissions(special("locked.mp4"),
                          QFile::ReadOwner | QFile::WriteOwner);
  }
  expectNoTools("the end");
  if (!skipped.isEmpty())
    note("Pominięto: " + skipped.join(", "));
  note(QString("total %1 s").arg(total.elapsed() / 1000.0, 0, 'f', 1));
  if (failures)
    std::fprintf(stderr, "%d failure(s)\n", failures);
  else
    std::puts("video_stress: OK");
  return failures ? 1 : 0;
}

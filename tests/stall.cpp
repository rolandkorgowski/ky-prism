// A disk that does not answer: questions from the interface thread give up
// after a moment, and the program still ends. A FIFO without a writer stands
// in for the disk: open() on it waits for ever, as a read on a stalled one.
// Also the signal for letting go of memory, on given /proc/meminfo texts.
#include "exit_deadline.h"
#include "folder_job.h"
#include "path_probe.h"
#include "system_memory.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QThreadPool>
#include <atomic>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
int failures = 0;
bool blocks(const QByteArray &fifo);
void check(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}
// Folders are listed one after another; those named "zaciety…" are on a disk
// that does not answer until somebody writes to the FIFO.
void folders(const QByteArray &fifo) {
  FolderJob<QString> job;
  std::atomic_int inside{0}, entered{0};
  QStringList answers;
  job.answered = [&](const QString &folder, const QString &text) {
    check(folder == text, "the answer belongs to its folder");
    answers.append(text);
  };
  const auto ask = [&](const QString &folder) {
    job.ask(folder, [&](const QString &about, const std::atomic_bool &) {
      if (about.contains("zaciety")) {
        ++entered;
        ++inside;
        blocks(fifo);
        --inside;
      }
      return about;
    });
  };
  const auto until = [](const std::function<bool()> &done, int ms = 5000) {
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < ms) {
      QCoreApplication::processEvents();
      ::usleep(1000);
    }
    return done();
  };
  ask("a");
  check(job.asking() && until([&] { return !job.asking(); }) &&
            answers == QStringList{"a"},
        "a healthy folder is listed");
  ask("b");
  ask("c");
  check(until([&] { return !job.asking(); }) && answers.last() == "c" &&
            !answers.contains("b"),
        "only the newest folder is answered");
  ask("zaciety");
  check(until([&] { return inside == 1; }), "a listing waits for its disk");
  ask("d");
  check(until([&] { return !job.asking(); }) && answers.last() == "d" &&
            inside == 1,
        "another folder does not wait for it");
  // Back to the stuck folder, twice: no second thread waits for that disk.
  ask("zaciety");
  ask("zaciety");
  check(!until([&] { return entered > 1 || !job.asking(); }, 200),
        "a stuck folder is not asked about twice");
  ask("e");
  check(until([&] { return !job.asking(); }) && answers.last() == "e",
        "and the others still open");
  // Left by the user, then asked for again: one answer, when the disk is back.
  ask("zaciety");
  job.cancel();
  check(!job.asking(), "a listing that waits can be left at once");
  const auto left = answers;
  ask("zaciety");
  check(job.asking() && !until([&] { return entered > 1; }, 100) &&
            answers == left,
        "and asked for again without a second thread");
  // A server that fell silent takes none of the threads of the disks.
  for (int i = 1; i < 8; ++i) {
    ask(SftpPlaces::root() + QString("/nas/zaciety%1").arg(i));
    until([&] { return inside == 1 + std::min(i, 5); }, 1000);
    job.cancel();
  }
  check(inside == 6, "the number of threads for servers is limited too");
  ask("lokalny");
  check(until([&] { return !job.asking(); }) && answers.last() == "lokalny",
        "folders on disks open while a server is silent");
  {
    const int server = ::open(fifo.constData(), O_RDWR | O_CLOEXEC);
    check(until([&] { return inside == 0; }), "everything answers again");
    ::close(server);
  }
  entered = 0;
  ask("zaciety");
  check(until([&] { return inside == 1; }), "stuck once more");
  // Five stuck folders take every thread; none is started beyond that.
  for (int i = 2; i < 8; ++i) {
    ask(QString("zaciety%1").arg(i));
    until([&] { return inside == std::min(i, 5); }, 1000);
  }
  check(!until([&] { return inside > 5; }, 100) && inside == 5 && !job.idle(),
        "the number of stuck threads is limited");
  ask("f");
  check(!until([&] { return !job.asking(); }, 100), "then folders wait");
  // The disk is back.
  const int writer = ::open(fifo.constData(), O_RDWR | O_CLOEXEC);
  check(until([&] { return !job.asking(); }) && answers.last() == "f",
        "folders open again with the disk");
  ask("zaciety");
  check(until([&] { return !job.asking(); }) && answers.last() == "zaciety",
        "and so does the stuck one");
  check(until([&] { return job.idle(); }), "every thread is free again");
  ask("g");
  job.stop();
  const auto before = answers;
  ask("h");
  until([] { return false; }, 50);
  check(answers == before && !job.asking(), "nothing comes after the end");
  ::close(writer);
}
bool blocks(const QByteArray &fifo) {
  const int fd = ::open(fifo.constData(), O_RDONLY | O_CLOEXEC);
  if (fd >= 0)
    ::close(fd);
  return fd >= 0;
}
} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (argc == 4 && QByteArray(argv[1]) == "--child") {
    // As main() of the program: the deadline, then a pool that never drains.
    const QByteArray fifo(argv[2]), mark(argv[3]);
    QThreadPool pool;
    pool.start([fifo] { blocks(fifo); });
    armExitDeadline(700, 7, [mark] {
      QFile file(QFile::decodeName(mark));
      if (file.open(QIODevice::WriteOnly))
        file.write("x");
    });
    pool.waitForDone();
    return 0;
  }
  QTemporaryDir dir;
  const QByteArray fifo = QFile::encodeName(dir.filePath("disk"));
  check(::mkfifo(fifo.constData(), 0600) == 0, "FIFO created");

  using PathProbe::Answer;
  check(PathProbe::isDir(dir.path()) == Answer::Yes, "a folder is a folder");
  check(PathProbe::isFile(dir.path()) == Answer::No, "a folder is no file");
  check(PathProbe::isFile(dir.filePath("missing")) == Answer::No,
        "a missing file is no file");
  const QString link = dir.filePath("link");
  check(PathProbe::isTaken(link) == Answer::No, "a free name");
  check(QFile::link(dir.filePath("missing"), link) &&
            PathProbe::isTaken(link) == Answer::Yes,
        "a broken link takes its name");
  bool steady = true;
  for (int i = 0; i < 2000; ++i)
    steady = steady && PathProbe::isDir(dir.path()) == Answer::Yes;
  check(steady, "a healthy disk always gets an answer");
  QElapsedTimer clock;
  clock.start();
  check(PathProbe::ask([fifo] { return blocks(fifo); }, 100) == Answer::Unknown,
        "a stalled disk: no answer");
  check(clock.elapsed() < 1000, "a stalled disk holds the caller for a moment");
  check(PathProbe::isDir(dir.path()) == Answer::Yes,
        "other disks still answer meanwhile");
  for (int i = 0; i < 3; ++i)
    PathProbe::ask([fifo] { return blocks(fifo); }, 20);
  clock.start();
  for (int i = 0; i < 50; ++i)
    PathProbe::ask([fifo] { return blocks(fifo); }, 1000);
  check(clock.elapsed() < 500, "with every thread stuck nobody waits again");
  // A writer appears: the disk answers and the threads are free again.
  const int writer = ::open(fifo.constData(), O_RDWR | O_CLOEXEC);
  bool back = false;
  for (int i = 0; i < 200 && !back; ++i) {
    back = PathProbe::isDir(dir.path()) == Answer::Yes;
    if (!back)
      ::usleep(10000);
  }
  check(back, "answers come back with the disk");
  ::close(writer);

  folders(fifo);

  QProcess child;
  const QString mark = dir.filePath("mark");
  clock.start();
  child.start(QCoreApplication::applicationFilePath(),
              {"--child", dir.filePath("disk"), mark});
  const bool ended = child.waitForFinished(10000);
  if (!ended) {
    child.kill();
    child.waitForFinished(3000);
  }
  check(ended && child.exitStatus() == QProcess::NormalExit &&
            child.exitCode() == 7,
        "a program with a stuck worker still ends");
  check(clock.elapsed() >= 700, "but not before its time");
  check(QFile::exists(mark), "the last step ran");

  const auto text = [](qint64 total, qint64 left) {
    return QByteArray("MemTotal:       ") + QByteArray::number(total) +
           " kB\nMemFree:  1 kB\nMemAvailable:   " + QByteArray::number(left) +
           " kB\n";
  };
  const qint64 gib = 1024 * 1024;
  check(!SystemMemory::parse(text(64 * gib, 3 * gib)).low(), "64 GiB: 3 left");
  check(SystemMemory::parse(text(64 * gib, 3 * gib / 2)).low(), "64 GiB: 1.5 left");
  check(!SystemMemory::parse(text(64 * gib, 5 * gib / 2)).recovered(),
        "64 GiB: 2.5 left is not enough to call it over");
  check(SystemMemory::parse(text(64 * gib, 4 * gib)).recovered(), "64 GiB: 4 left");
  check(!SystemMemory::parse(text(4 * gib, gib)).low(), "4 GiB: 1 left");
  check(SystemMemory::parse(text(4 * gib, gib / 3)).low(), "4 GiB: 0.33 left");
  // How many thumbnails stay in memory: more only with plenty of it.
  const auto fits = [&](qint64 total, qint64 left, qint64 held) {
    return SystemMemory::parse(text(total, left)).cacheKiB(held, gib / 4);
  };
  check(fits(8 * gib, 7 * gib, 0) == gib / 4, "8 GiB: the usual cache");
  check(fits(16 * gib, 15 * gib, 0) == gib / 4, "16 GB: the usual cache");
  check(fits(23 * gib, 18 * gib, 0) == 23 * gib / 4, "24 GB: a quarter of it");
  check(fits(62 * gib, 54 * gib, 0) == 62 * gib / 4, "64 GB: a quarter of it");
  check(fits(256 * gib, 200 * gib, 0) == 16 * gib, "256 GB: 16 GiB at most");
  check(fits(60 * gib, 13 * gib, 2 * gib) == 3 * gib,
        "only what is free above a fifth is used");
  check(fits(60 * gib, 11 * gib, 4 * gib) == 3 * gib,
        "below a fifth: as much is given back as is missing");
  check(fits(60 * gib, 2 * gib, 4 * gib) == gib / 4, "never below the usual cache");
  check(SystemMemory::parse("nonsense").cacheKiB(gib, gib / 4) == gib / 4,
        "unknown memory: the usual cache");
  check(!SystemMemory::parse("nonsense").low() &&
            SystemMemory::parse("nonsense").recovered(),
        "unknown is never low");
#ifdef __linux__
  check(SystemMemory::now().totalKiB > 0 && SystemMemory::now().availableKiB > 0,
        "this computer's memory");
#endif
  if (failures)
    return 1;
  std::puts("stall: all checks passed");
  return 0;
}

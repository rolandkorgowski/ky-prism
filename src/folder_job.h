#pragma once
#include "sftp_place.h"
#include <QFutureWatcher>
#include <QThreadPool>
#include <QtConcurrent>
#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <vector>
// One question at a time about a folder (its files, its free space), answered
// off the interface thread. Only the newest question gets an answer. It does
// not wait for the ones before it: inside a call to a disk that stopped
// answering a thread stays for minutes, and folders on other disks must open
// meanwhile. The number of such threads is limited, for folders on servers
// apart: a server that fell silent never takes the threads of the disks.
template <typename Result> class FolderJob {
public:
  using Stopped = std::atomic_bool; // looked at between two calls to the disk
  using Work = std::function<Result(const QString &folder, const Stopped &)>;
  // On the thread that asked.
  std::function<void(const QString &folder, Result result)> answered;

  FolderJob() {
    for (auto *threads : {&pool, &servers}) {
      threads->setMaxThreadCount(1 + spare);
      threads->setThreadPriority(QThread::LowPriority);
    }
  }
  ~FolderJob() {
    stop();
    wait();
  }
  FolderJob(const FolderJob &) = delete;
  FolderJob &operator=(const FolderJob &) = delete;
  // Takes the place of the question before it, also about the same folder.
  void ask(const QString &about, Work how) {
    if (stopped)
      return;
    abandon();
    folder = about;
    work = std::move(how);
    open = true;
    start();
  }
  // The newest question gets no answer; another one may be asked. A thread
  // inside a call stays there until the disk answers.
  void cancel() {
    open = false;
    abandon();
  }
  // The newest question has no answer yet.
  bool asking() const { return open; }
  // No answer comes any more.
  void stop() {
    stopped = true;
    cancel();
  }
  // No thread is busy; destroying this object then never waits.
  bool idle() const {
    return !pool.activeThreadCount() && !servers.activeThreadCount();
  }
  void wait() {
    pool.waitForDone();
    servers.waitForDone();
  }

private:
  static constexpr int spare = 4;
  struct Run {
    QString folder;
    std::shared_ptr<Stopped> token;
  };
  QThreadPool pool, servers;
  QObject context; // owns the watchers
  std::vector<Run> running;
  QString folder;
  Work work;
  bool open = false, stopped = false;

  void abandon() {
    for (const auto &run : running)
      run.token->store(true);
  }
  void start() {
    // A second thread in the same folder would only wait for the same disk:
    // the question is asked again when the first one comes back.
    for (const auto &run : running)
      if (run.folder == folder)
        return;
    const auto token = std::make_shared<Stopped>(false);
    running.push_back({folder, token});
    auto *watcher = new QFutureWatcher<Result>(&context);
    QObject::connect(watcher, &QFutureWatcher<Result>::finished, &context,
                     [this, watcher, token, about = folder] {
                       watcher->deleteLater();
                       std::erase_if(running, [&](const Run &run) {
                         return run.token == token;
                       });
                       if (!open)
                         return;
                       if (token->load()) {
                         start();
                         return;
                       }
                       open = false;
                       if (answered)
                         answered(about, watcher->result());
                     });
    auto *threads = SftpPlaces::contains(folder) ? &servers : &pool;
    watcher->setFuture(QtConcurrent::run(threads, [work = work, about = folder, token] {
      return token->load() ? Result() : work(about, *token);
    }));
  }
};

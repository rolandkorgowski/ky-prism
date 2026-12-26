#include "path_probe.h"
#include <QFileInfo>
#include <QThreadPool>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
namespace PathProbe {
namespace {
constexpr int threads = 4;
std::atomic_int stuck{0}; // questions given up on and still unanswered
// Never destroyed: a thread stuck in the kernel must not hold up the exit.
QThreadPool &pool() {
  static auto *value = [] {
    auto *p = new QThreadPool;
    p->setMaxThreadCount(threads);
    return p;
  }();
  return *value;
}
struct Reply {
  std::mutex mutex;
  std::condition_variable ready;
  bool done = false, yes = false, abandoned = false;
};
} // namespace
Answer ask(std::function<bool()> question, int waitMs) {
  // Every thread is stuck already: do not make the window wait once more.
  if (stuck.load() >= threads)
    return Answer::Unknown;
  auto reply = std::make_shared<Reply>();
  pool().start([reply, question = std::move(question)] {
    const bool yes = question();
    std::lock_guard lock(reply->mutex);
    reply->yes = yes;
    reply->done = true;
    if (reply->abandoned)
      --stuck;
    reply->ready.notify_all();
  });
  std::unique_lock lock(reply->mutex);
  if (!reply->ready.wait_for(lock, std::chrono::milliseconds(waitMs),
                             [&] { return reply->done; })) {
    reply->abandoned = true;
    ++stuck;
    return Answer::Unknown;
  }
  return reply->yes ? Answer::Yes : Answer::No;
}
Answer isFile(const QString &path, int waitMs) {
  return ask([path] { return QFileInfo(path).isFile(); }, waitMs);
}
Answer isDir(const QString &path, int waitMs) {
  return ask([path] { return QFileInfo(path).isDir(); }, waitMs);
}
Answer isTaken(const QString &path, int waitMs) {
  return ask(
      [path] {
        const QFileInfo info(path);
        return info.exists() || info.isSymLink();
      },
      waitMs);
}
} // namespace PathProbe

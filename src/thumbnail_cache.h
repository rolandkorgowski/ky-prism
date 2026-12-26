#pragma once
// Toolkit-independent thumbnail decoder and cache (QtCore/QtGui only).
#include <QCache>
#include <QDeadlineTimer>
#include <QFileInfo>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QString>
#include <QThreadPool>
#include <QTimer>
#include <atomic>
#include <memory>
#include <vector>
struct SystemMemory;
struct ThumbResult {
  QString key;
  QImage image;
  QString error;
  qint64 durationMs = -1; // videos
  bool cancelled = false, diskHit = false, decoded = false, needsFull = false;
};
QImage decodeThumbnail(const QString &, int,
                       const std::shared_ptr<std::atomic_bool> &,
                       bool embeddedOnly = false);
class ThumbnailCache final : public QObject {
  Q_OBJECT
  struct Job {
    QString key, path;
    int edge = 128;
    bool previewOnly = true, video = false;
    quint64 generation = 0;
  };
  struct Entry {
    QImage image;
    bool complete = false;
    qint64 durationMs = -1;
    // Where the pixels go when the entry is dropped: see limitCache().
    std::vector<QImage> *const *dropped = nullptr;
    ~Entry() {
      if (dropped && *dropped)
        (*dropped)->push_back(std::move(image));
    }
  };
  // A job a thread is busy with.
  struct Run {
    std::shared_ptr<std::atomic_bool> token;
    bool video = false;
    // From the moment it is cancelled: how long it may take to notice.
    QDeadlineTimer patience{QDeadlineTimer::Forever};
  };
  std::vector<QImage> *dropping = nullptr;
  // Videos have their own queue and worker: a slow or hanging ffmpeg child
  // never holds up photo thumbnails.
  QThreadPool pool, videoPool;
  QCache<QString, Entry> cache{256 * 1024};
  // Files without a thumbnail. A disk that was away cannot be told from a
  // broken file, so each is tried again: after a minute, then after two, and
  // so on up to an hour (a broken file must not keep a disk awake).
  struct Failure {
    int restMs = 0;
    QDeadlineTimer until;
  };
  QCache<QString, Failure> failed{1024};
  QQueue<Job> queue, videoQueue;
  QSet<QString> queued;
  QHash<QString, Run> running;
  QTimer pumpDelay, changeDelay, gpuIdle, patienceDelay, retryDelay;
  QString diskDirectory;
  int workers = 1, photoWorkers = 1, videoWorkers = 1, retryAfter = 60000,
      patience = 2000;
  int budgetKiB = 0; // the usual cache; fitMemory() may allow more
  bool fixedBudget = false, memoryLow = false;
  quint64 starts = 0, hits = 0, sourceReads = 0, previews = 0;
  quint64 generation = 0;
  bool active = false, paused = false;
  int working(bool video) const;
  void pump();
  void start(const Job &);
  void notify();
  void limitCache(qint64 maxKiB);
  // keepVideos: running video jobs finish (they end at their own time limit).
  void clearRequests(bool cancelRunning, bool keepVideos = false);

public:
  explicit ThumbnailCache(QObject *parent = nullptr);
  ~ThumbnailCache() override;
  QImage request(const QFileInfo &, int edge);
  // Same request for callers that already hold the directory entry's size
  // and modification time: no extra stat() on the interface thread.
  // Videos also report their duration (ms, -1 until known). complete: the
  // returned image is the final thumbnail; nothing more will be decoded.
  QImage request(const QString &absolutePath, qint64 size, qint64 modifiedMs,
                 qint64 *durationMs = nullptr, bool *complete = nullptr);
  void setActive(bool);
  void setPaused(bool);
  void discardRequests();
  // Another folder is shown: what the last one still loads is not wanted any
  // more, and files that failed are tried again.
  void startOver();
  // For tests: how long (ms) a cancelled job may take before others get its
  // place, and how long a file is left alone after its first failure.
  void setPatience(int ms) { patience = ms; }
  void setRetryAfter(int ms) { retryAfter = ms; }
  // The computer runs short of memory: the oldest thumbnails go, a quarter of
  // the usual cache stays, and photos are decoded one at a time (four 48 Mpx
  // photos at once take gigabytes).
  void setMemoryLow(bool);
  // Keeps thumbnails in memory while the computer has plenty of it, and lets
  // the oldest go again (to the disk cache) when less than a fifth is left.
  // To be called regularly.
  void fitMemory(const SystemMemory &);
  // No worker is running any more; destroying the cache then never waits.
  bool idle() const {
    return !pool.activeThreadCount() && !videoPool.activeThreadCount();
  }
  int cachedKiB() const { return int(cache.totalCost()); }
  int limitKiB() const { return int(cache.maxCost()); }
  int pendingCount() const {
    return queue.size() + videoQueue.size() + running.size();
  }
  int workerCount() const { return workers; }
  quint64 taskStarts() const { return starts; }
  quint64 diskHits() const { return hits; }
  quint64 sourceDecodes() const { return sourceReads; }
  quint64 cameraPreviews() const { return previews; }
  int videoWorkerCount() const { return videoWorkers; }
  bool busy() const {
    return !running.isEmpty() || !queue.isEmpty() || !videoQueue.isEmpty();
  }

Q_SIGNALS:
  void changed();
};
// What one library cell shows. GTK keeps cells bound far beyond the visible
// rows, and together they may need more than the RAM cache holds. A cell
// that kept asking after its final thumbnail would evict another cell's
// entry, which reloads from disk and evicts the next one, without end; so a
// complete slot stops asking, and a miss never takes back a known duration.
struct ThumbnailSlot {
  enum Change { Nothing = 0, Image = 1, Duration = 2 };
  QImage image;
  qint64 durationMs = -1;
  bool complete = false;
  // Asks the cache unless the slot is complete; returns a Change mask.
  int refresh(ThumbnailCache &, const QString &absolutePath, qint64 size,
              qint64 modifiedMs);
};

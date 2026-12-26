// Toolkit-independent thumbnail decoder and cache (QtCore/QtGui only).
#include "thumbnail_cache.h"
#include "system_memory.h"
#include "local_path.h"
#include "nvjpeg_backend.h"
#include "pixel_simd.h"
#include "exif_orientation.h"
#include "raster_source.h"
#include "thumbnail_disk.h"
#include "media_types.h"
#include "video_source.h"
#include <QDateTime>
#include <QFile>
#include <QFutureWatcher>
#include <QSet>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QtConcurrent>
#include <cstring>
#include <libraw/libraw.h>
#include <stdexcept>
#include <unistd.h>
#include <vips/vips8>
using vips::VImage;
namespace {
// libvips renamed thumbnail's export_profile to output_profile (8.16). Ask the
// installed library which name it knows: Ubuntu 24.04 ships 8.15.
// Without lcms2 there is no colour management: returns nullptr, which ends
// the option list (callers pass the profile option last).
const char *thumbnailProfileOption() {
  static const char *const name = []() -> const char * {
    if (!vips_icc_present())
      return nullptr;
    const char *found = "output_profile";
    if (VipsOperation *op = vips_operation_new("thumbnail_source")) {
      GParamSpec *spec = nullptr;
      VipsArgumentClass *argumentClass = nullptr;
      VipsArgumentInstance *argument = nullptr;
      if (vips_object_get_argument(VIPS_OBJECT(op), "output_profile", &spec,
                                   &argumentClass, &argument)) {
        vips_error_clear();
        found = "export_profile";
      }
      g_object_unref(op);
    }
    return found;
  }();
  return name;
}
// Without an embedded profile RGB and grey pixels already are sRGB. Asked for
// an sRGB output all the same, vips_thumbnail takes them through Lab and
// back: the same picture for 25 ms instead of 5. So the profile is only named
// for pictures that have one of their own, and for CMYK, Lab and the like.
const char *profileOptionFor(const VImage &header) {
  switch (header.interpretation()) {
  case VIPS_INTERPRETATION_sRGB:
  case VIPS_INTERPRETATION_RGB:
  case VIPS_INTERPRETATION_RGB16:
  case VIPS_INTERPRETATION_B_W:
  case VIPS_INTERPRETATION_GREY16:
    if (!header.get_typeof(VIPS_META_ICC_NAME))
      return nullptr;
    break;
  default:
    break;
  }
  return thumbnailProfileOption();
}
void cancelled(const std::shared_ptr<std::atomic_bool> &t) {
  if (t->load())
    throw std::runtime_error("Anulowano miniaturę");
}
QImage output(VImage image, const std::shared_ptr<std::atomic_bool> &token) {
  cancelled(token);
  image = image.colourspace(VIPS_INTERPRETATION_sRGB).cast(VIPS_FORMAT_UCHAR);
  const int bands = image.bands();
  if (bands != 3 && bands != 4)
    throw std::runtime_error("Nieobsługiwane kanały miniatury");
  vips_image_set_progress(image.get_image(), true);
  auto owner = new std::shared_ptr<std::atomic_bool>(token);
  g_signal_connect_data(
      image.get_image(), "eval",
      G_CALLBACK(+[](VipsImage *im, VipsProgress *, void *p) {
        if ((*static_cast<std::shared_ptr<std::atomic_bool> *>(p))->load())
          vips_image_set_kill(im, true);
      }),
      owner,
      +[](void *p, GClosure *) {
        delete static_cast<std::shared_ptr<std::atomic_bool> *>(p);
      },
      GConnectFlags(0));
  size_t bytes = 0;
  std::unique_ptr<void, decltype(&g_free)> allocation(
      image.write_to_memory(&bytes), &g_free);
  cancelled(token);
  if (bands == 3) {
    if (bytes != size_t(image.width()) * image.height() * 3)
      throw std::runtime_error("Nieprawidłowy bufor RGB miniatury");
    QImage rgba(image.width(), image.height(), QImage::Format_RGBA8888);
    if (rgba.isNull())
      throw std::bad_alloc();
    PixelSimd::rgbToRgba(static_cast<const unsigned char *>(allocation.get()),
                         rgba.bits(), size_t(image.width()) * image.height());
    return rgba;
  }
  auto data = allocation.release();
  return QImage(
      static_cast<uchar *>(data), image.width(), image.height(),
      image.width() * 4, QImage::Format_RGBA8888, [](void *p) { g_free(p); },
      data);
}
VImage memoryThumb(void *data, size_t length, int edge, int orientation = 1) {
  if (length < 2 || static_cast<unsigned char *>(data)[0] != 0xff ||
      static_cast<unsigned char *>(data)[1] != 0xd8)
    throw std::runtime_error("Nieprawidłowy JPEG miniatury");
  VipsImage *header = nullptr;
  if (vips_jpegload_buffer(data, length, &header, "fail_on", VIPS_FAIL_ON_ERROR,
                           nullptr))
    throw vips::VError();
  VImage check(header);
  if (quint64(check.width()) * check.height() > 32000000ULL)
    throw std::runtime_error("Osadzona miniatura przekracza limit");
  VipsImage *p = nullptr;
  if (vips_thumbnail_buffer(data, length, &p, edge, "height", edge, "size",
                            VIPS_SIZE_DOWN, "fail_on", VIPS_FAIL_ON_ERROR,
                            "no_rotate", true, profileOptionFor(check), "srgb",
                            nullptr))
    throw vips::VError();
  VImage result(p);
  result = result.copy();
  result.set(VIPS_META_ORIENTATION, orientation);
  return result.autorot();
}
} // namespace
QImage decodeThumbnail(const QString &path, int edge,
                       const std::shared_ptr<std::atomic_bool> &token,
                       bool embeddedOnly) {
  if (!validLocalPath(path) || edge < 16 || edge > 512 || !token)
    throw std::runtime_error("Nieprawidłowa miniatura");
  cancelled(token);
  if (embeddedOnly &&
      !QStringList{"jpg", "jpeg"}.contains(QFileInfo(path).suffix().toLower()))
    return {};
  const QSet<QString> raws = {"raw", "cr2", "cr3", "nef", "nrw", "arw",
                              "dng", "raf", "rw2", "orf", "pef", "srw",
                              "3fr", "fff", "iiq", "kdc", "mos"};
  QFileInfo fi(path);
  if (!fi.isFile() || !fi.isReadable())
    throw std::runtime_error("Nie można odczytać zdjęcia");
  std::unique_ptr<LibRaw> rawDecoder;
  std::unique_ptr<RasterSource> raster;
  if (raws.contains(fi.suffix().toLower())) {
    rawDecoder = std::make_unique<LibRaw>();
    []<typename D>(D &d) {
      if constexpr (requires { d.imgdata.rawparams.max_raw_memory_mb; })
        d.imgdata.rawparams.max_raw_memory_mb = 2048;
    }(*rawDecoder);
    rawDecoder->set_progress_handler(
        [](void *p, enum LibRaw_progress, int, int) {
          return static_cast<std::atomic_bool *>(p)->load() ? 1 : 0;
        },
        token.get());
    auto rc = rawDecoder->open_file(QFile::encodeName(path).constData());
    if (rc == LIBRAW_FILE_UNSUPPORTED) {
      raster = std::make_unique<RasterSource>(path, token);
      if (raster->rgbPreview)
        rawDecoder.reset();
      else
        throw std::runtime_error(libraw_strerror(rc));
    } else if (rc != LIBRAW_SUCCESS)
      throw std::runtime_error(libraw_strerror(rc));
  }
  if (rawDecoder) {
    auto &raw = *rawDecoder;
    raw.set_progress_handler(
        [](void *p, enum LibRaw_progress, int, int) {
          return static_cast<std::atomic_bool *>(p)->load() ? 1 : 0;
        },
        token.get());
    []<typename D>(D &d) {
      if constexpr (requires { d.imgdata.rawparams.max_raw_memory_mb; })
        d.imgdata.rawparams.max_raw_memory_mb = 2048;
    }(raw);
    auto check = [](int rc) {
      if (rc != LIBRAW_SUCCESS)
        throw std::runtime_error(libraw_strerror(rc));
    };

    if (quint64(raw.imgdata.sizes.raw_width) * raw.imgdata.sizes.raw_height >
        160000000ULL)
      throw std::runtime_error("RAW przekracza limit geometrii");
    if (raw.imgdata.thumbnail.tlength <= 32 * 1024 * 1024 &&
        raw.unpack_thumb() == LIBRAW_SUCCESS) {
      int rc = 0;
      std::unique_ptr<libraw_processed_image_t,
                      decltype(&LibRaw::dcraw_clear_mem)>
          mem(raw.dcraw_make_mem_thumb(&rc), &LibRaw::dcraw_clear_mem);
      if (rc == LIBRAW_SUCCESS && mem && mem->type == LIBRAW_IMAGE_JPEG &&
          mem->data_size <= 32 * 1024 * 1024)
        return output(memoryThumb(mem->data, mem->data_size, edge,
                                  raw.imgdata.sizes.flip == 3   ? 3
                                  : raw.imgdata.sizes.flip == 5 ? 8
                                  : raw.imgdata.sizes.flip == 6 ? 6
                                                                : 1),
                      token);
      if (rc == LIBRAW_SUCCESS && mem && mem->type == LIBRAW_IMAGE_BITMAP &&
          mem->bits == 8 && mem->colors == 3 &&
          quint64(mem->width) * mem->height <= 32000000ULL) {
        auto image =
            VImage::new_from_memory(mem->data, mem->data_size, mem->width,
                                    mem->height, 3, VIPS_FORMAT_UCHAR)
                .copy(VImage::option()->set("interpretation",
                                            VIPS_INTERPRETATION_sRGB));
        return output(
            image.thumbnail_image(edge, VImage::option()
                                            ->set("height", edge)
                                            ->set("size", VIPS_SIZE_DOWN)),
            token);
      }
    }
    cancelled(token);
    raw.imgdata.params.half_size = 1;
    raw.imgdata.params.output_bps = 8;
    raw.imgdata.params.output_color = 1;
    raw.imgdata.params.use_camera_wb = 1;
    raw.imgdata.params.no_auto_bright = 1;
    raw.imgdata.params.user_qual = 0;
    check(raw.unpack());
    check(raw.dcraw_process());
    int rc = 0;
    std::unique_ptr<libraw_processed_image_t,
                    decltype(&LibRaw::dcraw_clear_mem)>
        mem(raw.dcraw_make_mem_image(&rc), &LibRaw::dcraw_clear_mem);
    check(rc);
    if (!mem || mem->type != LIBRAW_IMAGE_BITMAP || mem->bits != 8 ||
        mem->colors != 3)
      throw std::runtime_error("Nieobsługiwany podgląd RAW");
    auto image = VImage::new_from_memory(mem->data, mem->data_size, mem->width,
                                         mem->height, 3, VIPS_FORMAT_UCHAR)
                     .copy(VImage::option()->set("interpretation",
                                                 VIPS_INTERPRETATION_sRGB));
    return output(
        image.thumbnail_image(
            edge,
            VImage::option()->set("height", edge)->set("size", VIPS_SIZE_DOWN)),
        token);
  }
  if (!raster)
    raster = std::make_unique<RasterSource>(path, token);
  const char *loader = vips_foreign_find_load_source(raster->get());
  if (!supportedLoader(loader))
    throw std::runtime_error("Nieobsługiwany format miniatury");
  if (embeddedOnly && !strstr(loader, "LoadJpeg"))
    return {};
  VipsImage *header = nullptr;
  if (vips_call(loader, raster->get(), &header, "access",
                VIPS_ACCESS_SEQUENTIAL, "fail_on", VIPS_FAIL_ON_ERROR, nullptr))
    throw vips::VError();
  VImage image(header);
  if (quint64(image.width()) * image.height() > 2500000000ULL ||
      image.width() > 1000000 || image.height() > 1000000 || image.bands() > 5)
    throw std::runtime_error("Miniatura przekracza limit geometrii");
  if (!embeddedOnly && strstr(loader, "LoadJpeg")) {
    auto gpu = NvjpegBackend::thumbnail(path, image, edge, token);
    if (gpu.get_image())
      return output(gpu, token);
  }
  if (strstr(loader, "LoadJpeg") && image.get_typeof("jpeg-thumbnail-data")) {
    const void *data = nullptr;
    size_t n = 0;
    if (!vips_image_get_blob(image.get_image(), "jpeg-thumbnail-data", &data,
                             &n) &&
        n && n <= 2 * 1024 * 1024) {
      try {
        auto embedded = memoryThumb(const_cast<void *>(data), n, edge,
                                    exifOrientation(image));
        if (embeddedOnly ||
            std::max(embedded.width(), embedded.height()) >=
                std::min(edge, std::max(image.width(), image.height())))
          return output(embedded, token);
      } catch (const std::exception &) {
        vips_error_clear();
      }
    }
  }
  if (embeddedOnly)
    return {};
  // libheif decodes the whole picture in one step that cannot be stopped.
  cancelled(token);
  // A source object keeps square brackets and shell metacharacters literal.
  auto source = raster->get();
  if (vips_source_rewind(source))
    throw vips::VError();
  VipsImage *thumb = nullptr;
  int rc = vips_thumbnail_source(source, &thumb, edge, "height", edge, "size",
                                 VIPS_SIZE_DOWN, "fail_on", VIPS_FAIL_ON_ERROR,
                                 profileOptionFor(image), "srgb", nullptr);

  if (rc)
    throw vips::VError();
  VImage result(thumb);
  // libvips without libexif cannot turn the thumbnail upright by itself.
  // HEIC/AVIF arrive upright from libheif; their EXIF orientation is stale.
  if (!heifLoader(loader) && !image.get_typeof(VIPS_META_ORIENTATION)) {
    const int orientation = exifOrientation(image);
    if (orientation > 1) {
      result = result.copy();
      result.set(VIPS_META_ORIENTATION, orientation);
      result = result.autorot();
    }
  }
  if (!heifLoader(loader))
    return output(result, token);
  // A missing libheif codec plugin only shows when the pixels are read.
  try {
    return output(result, token);
  } catch (const vips::VError &e) {
    if (!heifDecoderMissing(e.what()))
      throw;
    vips_error_clear();
    throw std::runtime_error(heifDecoderMissingText().toStdString());
  }
}
// See working(). libheif cannot be stopped while it decodes a photo, which
// takes up to about two seconds and says nothing about the disk.
constexpr int spareWorkers = 4;
ThumbnailCache::ThumbnailCache(QObject *parent)
    : QObject(parent), diskDirectory(ThumbnailDisk::root()) {
  const auto pages = sysconf(_SC_PHYS_PAGES), pageSize = sysconf(_SC_PAGESIZE);
  const quint64 memory = pages > 0 && pageSize > 0
                             ? quint64(pages) * quint64(pageSize)
                             : 8ULL * 1024 * 1024 * 1024;
  bool overridden = false;
  const int configured =
      qEnvironmentVariableIntValue("PRISM_THUMB_RAM_MIB", &overridden);
  budgetKiB = overridden
                  ? std::clamp(configured, 128, 16384) * 1024
                  : int(std::clamp<quint64>(memory / 32 / 1024, 128 * 1024,
                                            1024 * 1024));
  fixedBudget = overridden;
  cache.setMaxCost(budgetKiB);
  workers = photoWorkers = std::clamp(QThread::idealThreadCount() / 2, 1, 4);
  pool.setMaxThreadCount(workers + spareWorkers);
  pool.setThreadPriority(QThread::LowPriority);
  // Each video job is a single-threaded ffmpeg child; two at most, and only
  // on machines with many cores.
  videoWorkers = std::clamp(QThread::idealThreadCount() / 8, 1, 2);
  videoPool.setMaxThreadCount(videoWorkers + spareWorkers);
  videoPool.setThreadPriority(QThread::LowPriority);
  pumpDelay.setSingleShot(true);
  changeDelay.setSingleShot(true);
  changeDelay.setInterval(16);
  // The decoders on the graphics card hold up to a few GiB of its memory.
  gpuIdle.setSingleShot(true);
  gpuIdle.setInterval(15000);
  patienceDelay.setSingleShot(true);
  connect(&patienceDelay, &QTimer::timeout, this, &ThumbnailCache::pump);
  retryDelay.setSingleShot(true);
  connect(&retryDelay, &QTimer::timeout, this, &ThumbnailCache::notify);
  connect(&gpuIdle, &QTimer::timeout, this, [this] {
    if (!working(false) && !working(true))
      QThreadPool::globalInstance()->start([] { NvjpegBackend::trim(); });
  });
  connect(&pumpDelay, &QTimer::timeout, this, &ThumbnailCache::pump);
  connect(&changeDelay, &QTimer::timeout, this, &ThumbnailCache::changed);
}
ThumbnailCache::~ThumbnailCache() {
  clearRequests(true);
  for (auto watcher : findChildren<QFutureWatcherBase *>())
    watcher->disconnect(this);
  // Cancelled children are killed within a polling interval (25 ms).
  pool.waitForDone();
  videoPool.waitForDone();
}
void ThumbnailCache::notify() {
  if (active && !changeDelay.isActive())
    changeDelay.start();
}
void ThumbnailCache::clearRequests(bool cancelRunning, bool keepVideos) {
  ++generation;
  pumpDelay.stop();
  queue.clear();
  videoQueue.clear();
  queued.clear();
  for (auto it = running.begin(); it != running.end(); ++it) {
    queued.insert(it.key());
    if (!cancelRunning || (keepVideos && it->video) || it->token->load())
      continue;
    it->token->store(true);
    it->patience.setRemainingTime(patience);
    patienceDelay.start(patience + 20);
  }
}
void ThumbnailCache::discardRequests() { clearRequests(false); }
void ThumbnailCache::startOver() {
  clearRequests(true);
  failed.clear();
  retryDelay.stop();
  notify(); // the same folder again: what is shown asks once more
}
// Freeing gigabytes takes a while (about 50 ms each), so the pixels that no
// longer fit are freed on another thread.
void ThumbnailCache::limitCache(qint64 maxKiB) {
  std::vector<QImage> pixels;
  dropping = &pixels;
  cache.setMaxCost(maxKiB);
  dropping = nullptr;
  if (!pixels.empty())
    QThreadPool::globalInstance()->start([pixels = std::move(pixels)]() mutable {
      pixels.clear();
      SystemMemory::giveBack();
    });
}
void ThumbnailCache::setMemoryLow(bool low) {
  memoryLow = low;
  limitCache(low ? budgetKiB / 4 : budgetKiB);
  workers = low ? 1 : photoWorkers;
  if (low)
    QThreadPool::globalInstance()->start([] { NvjpegBackend::trim(); });
  pump();
}
void ThumbnailCache::fitMemory(const SystemMemory &memory) {
  if (!fixedBudget && !memoryLow)
    limitCache(memory.cacheKiB(cache.totalCost(), budgetKiB));
}
void ThumbnailCache::setActive(bool value) {
  if (active == value)
    return;
  active = value;
  if (!active) {
    clearRequests(true);
    changeDelay.stop();
  } else {
    notify();
    pump();
  }
}
void ThumbnailCache::setPaused(bool value) {
  if (paused == value)
    return;
  paused = value;
  // A photo opening pauses the photo decoders. A running video job goes on:
  // it is one low-priority, single-threaded ffmpeg with its own pool and
  // time limit. Cancelled on every photo open, a hanging file would start
  // again after each one, never be recorded as failed, and hold up every
  // video behind it.
  if (value)
    clearRequests(true, true);
  else {
    notify();
    pump();
  }
}
QImage ThumbnailCache::request(const QFileInfo &file, int edge) {
  Q_UNUSED(edge);
  if (file.isDir())
    return {};
  return request(file.absoluteFilePath(), file.size(),
                 file.lastModified().toMSecsSinceEpoch());
}
QImage ThumbnailCache::request(const QString &absolutePath, qint64 size,
                               qint64 modifiedMs, qint64 *durationMs,
                               bool *complete) {
  const bool video = MediaTypes::isVideo(absolutePath);
  if (durationMs)
    *durationMs = -1;
  if (complete)
    *complete = false;
  const QString key = absolutePath + "\n" + QString::number(size) + "/" +
                      QString::number(modifiedMs) + "/512-v4";
  auto hit = cache.object(key);
  const auto ready = hit ? hit->image : QImage{};
  if (hit && durationMs)
    *durationMs = hit->durationMs;
  if (hit && hit->complete) {
    if (complete)
      *complete = true;
    return ready;
  }
  // Without ffmpeg a video keeps its glyph; nothing is queued or retried.
  // Each lane has its own limit: videos waiting for a slow or hanging tool
  // never take the places of photos.
  auto &lane = video ? videoQueue : queue;
  if (!active || paused || queued.contains(key) || lane.size() >= 192 ||
      (video && !VideoSource::available()))
    return ready;
  if (const auto *failure = failed.object(key);
      failure && !failure->until.hasExpired()) {
    // Still on screen: `changed` makes it ask again when the rest is over.
    const int left = int(failure->until.remainingTime()) + 1;
    if (!retryDelay.isActive() || retryDelay.remainingTime() > left)
      retryDelay.start(left);
    return ready;
  }
  lane.enqueue({key, absolutePath, 512, !hit, video, generation});
  queued.insert(key);
  if (!pumpDelay.isActive())
    pumpDelay.start(0);
  return ready;
}
int ThumbnailSlot::refresh(ThumbnailCache &cache, const QString &absolutePath,
                           qint64 size, qint64 modifiedMs) {
  if (complete)
    return Nothing;
  qint64 duration = -1;
  bool done = false;
  const auto fresh =
      cache.request(absolutePath, size, modifiedMs, &duration, &done);
  int change = Nothing;
  if (duration >= 0 && duration != durationMs) {
    durationMs = duration;
    change |= Duration;
  }
  if (!fresh.isNull() && fresh.cacheKey() != image.cacheKey()) {
    image = fresh;
    change |= Image;
  }
  complete = done && !image.isNull();
  return change;
}
// The jobs that take up a worker. A cancelled job ends within milliseconds,
// unless it is inside a read that its disk does not answer: that can last for
// minutes and cannot be interrupted. Such jobs leave their places to others
// (a healthy disk must not wait for a broken one), but only a few of them:
// each keeps a thread and what it has read so far.
int ThumbnailCache::working(bool video) const {
  int count = 0, stuck = 0;
  for (const auto &run : running)
    if (run.video == video)
      ++(run.patience.hasExpired() ? stuck : count);
  return count + std::max(0, stuck - (memoryLow ? 1 : spareWorkers));
}
void ThumbnailCache::pump() {
  while (active && !paused) {
    bool started = false;
    if (!queue.isEmpty() && working(false) < workers) {
      start(queue.dequeue());
      started = true;
    }
    if (!videoQueue.isEmpty() && working(true) < videoWorkers) {
      start(videoQueue.dequeue());
      started = true;
    }
    if (!started)
      break;
  }
}
void ThumbnailCache::start(const Job &job) {
  const auto disk = diskDirectory;
  auto token = std::make_shared<std::atomic_bool>(false);
  auto watcher = new QFutureWatcher<ThumbResult>(this);
  running.insert(job.key, {token, job.video});
  connect(
      watcher, &QFutureWatcher<ThumbResult>::finished, this,
      [this, watcher, job, key = job.key] {
        auto result = watcher->result();
        if (result.decoded)
          ++sourceReads;
        running.remove(key);
        queued.remove(key);
        watcher->deleteLater();
        gpuIdle.start(); // counts from the last thumbnail
        if (!result.cancelled && !result.image.isNull()) {
          failed.remove(key);
          if (result.needsFull)
            ++previews;
          // A video is finished after its single pass.
          cache.insert(
              key,
              new Entry{result.image, job.video || !result.needsFull,
                        result.durationMs, &dropping},
              int((result.image.sizeInBytes() + key.size() * 2 + 512) / 1024 +
                  1));
          if (result.diskHit)
            ++hits;
        } else if (!result.cancelled && !result.needsFull) {
          const auto *before = failed.object(key);
          const int rest = before ? std::min(before->restMs * 2, 3600000)
                                  : retryAfter;
          failed.insert(key, new Failure{rest, QDeadlineTimer(rest)});
        }
        if (result.needsFull && !result.cancelled && active && !paused &&
            job.generation == generation) {
          auto detailed = job;
          detailed.previewOnly = false;
          queue.enqueue(detailed);
          queued.insert(key);
        }
        notify();
        pump();
      });
  ++starts;
  if (job.video) {
    watcher->setFuture(QtConcurrent::run(&videoPool, [job, token, disk] {
      ThumbResult result;
      result.key = job.key;
      try {
        cancelled(token);
        result.image = ThumbnailDisk::readVideo(disk, job.key, &result.durationMs);
        if (!result.image.isNull())
          result.diskHit = true;
        else {
          // A file these tools already failed on is not tried again: no
          // second time limit in a later session or another window.
          const auto tools = VideoSource::toolIdentity();
          if (ThumbnailDisk::videoFailed(disk, job.key, tools))
            throw std::runtime_error("remembered failure");
          result.decoded = true;
          try {
            auto thumb = VideoSource::thumbnail(job.path, job.edge, token);
            cancelled(token);
            result.image = std::move(thumb.image);
            result.durationMs = thumb.durationMs;
          } catch (const VideoSource::Error &e) {
            if (!token->load() && e.kind != VideoSource::Failure::Other)
              ThumbnailDisk::recordVideoFailure(
                  disk, job.key, tools, e.kind == VideoSource::Failure::Slow);
            throw;
          }
          ThumbnailDisk::writeVideo(disk, job.key, result.image,
                                    result.durationMs);
          ThumbnailDisk::forgetVideoFailure(disk, job.key);
        }
      } catch (const std::exception &e) {
        result.image = {};
        result.error = QString::fromUtf8(e.what()).left(200);
      }
      result.cancelled = token->load();
      return result;
    }));
    return;
  }
  watcher->setFuture(QtConcurrent::run(&pool, [job, token, disk] {
    ThumbResult result;
    result.key = job.key;
    try {
      cancelled(token);
      if (job.previewOnly)
        result.image = ThumbnailDisk::read(disk, job.key);
      if (!result.image.isNull())
        result.diskHit = true;
      else if (job.previewOnly) {
        // Finish quick camera previews for visible entries before spending
        // worker slots decoding their high-resolution JPEG sources.
        result.needsFull = true;
        result.image = decodeThumbnail(job.path, job.edge, token, true);
        if (!result.image.isNull() &&
            std::max(result.image.width(), result.image.height()) >=
                job.edge) {
          result.needsFull = false;
          ThumbnailDisk::write(disk, job.key, result.image);
        }
      } else {
        result.decoded = true;
        result.image = decodeThumbnail(job.path, job.edge, token);
        cancelled(token);
        ThumbnailDisk::write(disk, job.key, result.image);
      }
    } catch (const std::exception &e) {
      result.error = QString::fromUtf8(e.what()).left(200);
      vips_error_clear();
    }
    result.cancelled = token->load();
    return result;
  }));
}

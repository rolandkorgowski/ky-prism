#include "gtkbase.h"
#include "video_player.h"

void VideoPlayer::applyDecoderRanks() {
  // GStreamer already prefers NVDEC for H.264/H.265/AV1, not for VP9 (WebM),
  // VP8 or MPEG-2/4. Decoders the GPU or the system lacks are simply absent.
  static bool applied = false;
  if (applied || qgetenv("PRISM_VIDEO_GPU") == "0")
    return;
  applied = true;
  QByteArray ranks = "nvh264dec:300,nvh265dec:300,nvav1dec:300,nvvp9dec:300,"
                     "nvvp8dec:300,nvmpeg2videodec:300,nvmpeg4videodec:300,"
                     "nvmpegvideodec:300";
  const auto own = qgetenv("GST_PLUGIN_FEATURE_RANK");
  if (!own.isEmpty())
    ranks += "," + own;
  qputenv("GST_PLUGIN_FEATURE_RANK", ranks);
}

#ifndef PRISM_HAVE_GSTREAMER

struct VideoPlayer::Impl {};
VideoPlayer::VideoPlayer() : d(new Impl) {}
VideoPlayer::~VideoPlayer() = default;
bool VideoPlayer::available() { return false; }
QString VideoPlayer::unavailableReason() {
  return QStringLiteral("Ta wersja ky-prism nie ma odtwarzacza filmów: "
                        "zbudowano ją bez GStreamera.");
}
bool VideoPlayer::drain(int) { return true; }
int VideoPlayer::livePipelines() { return 0; }
int VideoPlayer::stuckPipelines() { return 0; }
quint64 VideoPlayer::seeksDone() { return 0; }
bool VideoPlayer::cudaConversion() { return false; }
QString VideoPlayer::pipelineInfo() const { return {}; }
bool VideoPlayer::open(const QString &, const Options &) { return false; }
void VideoPlayer::close() {}
bool VideoPlayer::isOpen() const { return false; }
void VideoPlayer::play() {}
void VideoPlayer::pause() {}
bool VideoPlayer::playing() const { return false; }
bool VideoPlayer::isPrepared() const { return false; }
bool VideoPlayer::isEnded() const { return false; }
bool VideoPlayer::seekable() const { return false; }
qint64 VideoPlayer::durationUs() const { return -1; }
qint64 VideoPlayer::positionUs() const { return -1; }
void VideoPlayer::seek(qint64, bool) {}
void VideoPlayer::setMuted(bool) {}
bool VideoPlayer::muted() const { return false; }
void VideoPlayer::setViewSize(int, int) {}

#else

#include <QFile>
#include <QStringList>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
// GTK converts NV12 itself (on the GPU) from 4.20 on; older GTK gets BGRx.
constexpr bool gtkTakesNv12 = GTK_CHECK_VERSION(4, 20, 0);
#if GTK_CHECK_VERSION(4, 14, 0)
constexpr const char *rgbFormat = "BGRx";
#else
constexpr const char *rgbFormat = "BGRA";
#endif
// A file that never gets ready (a decoder waiting forever) is reported.
constexpr gint64 prepareLimitUs = 20 * G_USEC_PER_SEC;
// A new picture size waits this long, so dragging the window's edge does not
// renegotiate the pipeline at every step.
constexpr gint64 viewSettleUs = 200 * 1000;

// What the frames may be at most: the picture's size on screen. The scaler
// fills these ranges keeping the proportions (GStreamer's caps fixation takes
// the largest size of the right shape, the source size itself when it fits,
// so nothing is scaled up). 0 × 0: anything. On the CUDA path the limit sits
// between cudaconvertscale and cudadownload, in GPU memory: after
// cudadownload, which cannot scale, a frame still on its way in the old size
// made renegotiation fail ("not-negotiated") and stopped the video.
GstCaps *fitCaps(int width, int height, bool cuda) {
  if (width <= 0 || height <= 0)
    return gst_caps_new_any();
  GstCaps *caps = gst_caps_new_simple("video/x-raw", "width", GST_TYPE_INT_RANGE, 2,
                                      width, "height", GST_TYPE_INT_RANGE, 2, height,
                                      nullptr);
  if (cuda)
    gst_caps_set_features(caps, 0, gst_caps_features_new("memory:CUDAMemory", nullptr));
  return caps;
}

std::atomic_int alive{0};
std::atomic<quint64> seekCount{0};

// Opening, playing, pausing and seeking can block: GStreamer opens the file
// inside the state change, and a flushing seek waits until the streaming
// thread returns from its current read. On a slow disk the window would
// stand still for as long, on a stalled one for ever. So these calls run on
// a thread of their own, one at a time and always the latest wish: dragging
// the slider asks for hundreds of positions, and the pipeline gets the next
// one only when it has shown the frame of the one before.
struct Control {
  struct Seek {
    qint64 us;
    GstSeekFlags flags;
  };
  std::mutex m;
  std::condition_variable idle;
  GstElement *pipe; // the reaper frees it, after finish()
  bool running = false, closed = false, restart = false;
  std::optional<GstState> state;
  std::optional<Seek> seek, current;
  std::atomic_bool refused{false}; // the last seek was not accepted
  explicit Control(GstElement *owned) : pipe(owned) {}
  static void set(const std::shared_ptr<Control> &self, GstState wanted,
                  bool throughPaused = false) {
    std::lock_guard lock(self->m);
    self->state = wanted;
    self->restart = throughPaused;
    wake(self);
  }
  static void go(const std::shared_ptr<Control> &self, Seek wanted) {
    std::lock_guard lock(self->m);
    self->seek = wanted;
    wake(self);
  }
  // Where a seek that has not been carried out yet is going.
  std::optional<qint64> target() {
    std::lock_guard lock(m);
    if (seek)
      return seek->us;
    if (current)
      return current->us;
    return {};
  }
  void close() {
    std::lock_guard lock(m);
    closed = true;
  }
  void finish() {
    std::unique_lock lock(m);
    idle.wait(lock, [this] { return !running; });
  }

private:
  // With `m` held.
  static void wake(const std::shared_ptr<Control> &self) {
    if (self->running || self->closed)
      return;
    self->running = true;
    try {
      std::thread([self] { self->run(); }).detach();
    } catch (const std::system_error &) {
      self->running = false; // no thread to be had: the next wish tries again
    }
  }
  void run() {
    std::unique_lock lock(m);
    while (!closed && (state || seek)) {
      if (state) {
        const GstState wanted = *std::exchange(state, std::nullopt);
        const bool first = std::exchange(restart, false);
        lock.unlock();
        if (first)
          gst_element_set_state(pipe, GST_STATE_PAUSED);
        gst_element_set_state(pipe, wanted);
        lock.lock();
        continue;
      }
      // Still on its way to the previous frame (2 s at most: a damaged file
      // may have none there). A wish that arrives meanwhile replaces this one.
      const gint64 since = g_get_monotonic_time();
      bool settled = false;
      while (!settled && !closed && !state &&
             g_get_monotonic_time() - since < 2 * G_USEC_PER_SEC) {
        lock.unlock();
        settled = gst_element_get_state(pipe, nullptr, nullptr,
                                        20 * GST_MSECOND) != GST_STATE_CHANGE_ASYNC;
        lock.lock();
      }
      if (closed || state)
        continue;
      current = std::exchange(seek, std::nullopt);
      const Seek now = *current;
      lock.unlock();
      const bool ok = gst_element_seek_simple(pipe, GST_FORMAT_TIME, now.flags,
                                              gint64(now.us) * 1000);
      ++seekCount;
      refused.store(!ok);
      lock.lock();
      current.reset();
    }
    running = false;
    idle.notify_all();
  }
};
using ControlRef = std::shared_ptr<Control>;

// A pipeline that has not stopped after this long counts as stuck.
constexpr gint64 stuckAfterUs = 5 * G_USEC_PER_SEC;

// Closed pipelines are stopped and freed on background threads, one per
// pipeline: set_state(NULL) waits for the streaming threads, and one stuck
// inside a decoder or a driver would otherwise hold up the window, or every
// later video behind it. A stuck pipeline is left behind (a thread cannot be
// killed) and counted. Never destroyed: its threads may still be busy when
// main() ends.
struct Reaper {
  struct Stop {
    quint64 id;
    gint64 since;
  };
  std::mutex m;
  std::condition_variable idle;
  std::vector<Stop> running;
  quint64 next = 0;
  void push(GstElement *pipe, ControlRef control) {
    quint64 id;
    {
      std::lock_guard lock(m);
      id = ++next;
      running.push_back({id, g_get_monotonic_time()});
    }
    auto stop = [this, pipe, id, control = std::move(control)] {
      control->finish(); // nothing may start the pipeline again after NULL
      gst_element_set_state(pipe, GST_STATE_NULL);
      gst_object_unref(pipe);
      std::lock_guard lock(m);
      std::erase_if(running, [id](const Stop &s) { return s.id == id; });
      if (running.empty())
        idle.notify_all();
    };
    try {
      std::thread(stop).detach();
    } catch (const std::system_error &) {
      stop(); // no thread to be had: stop it here rather than leak it
    }
  }
  int stuck() {
    std::lock_guard lock(m);
    const gint64 now = g_get_monotonic_time();
    return int(std::count_if(running.begin(), running.end(), [now](const Stop &s) {
      return now - s.since > stuckAfterUs;
    }));
  }
  bool drain(int ms) {
    std::unique_lock lock(m);
    return idle.wait_for(lock, std::chrono::milliseconds(std::max(0, ms)),
                         [this] { return running.empty(); });
  }
};
Reaper &reaper() {
  static auto *instance = new Reaper;
  return *instance;
}

struct Setup {
  bool ok = false, deinterlace = false, cuda = false;
  QString why;
};

bool videoDecoder(GstElementFactory *factory) {
  const gchar *klass =
      factory ? gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS)
              : nullptr;
  return klass && strstr(klass, "Decoder") && strstr(klass, "Video");
}
bool hardwareVideoDecoder(GstElementFactory *factory) {
  return videoDecoder(factory) &&
         strstr(gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS),
                "Hardware");
}

// NVIDIA's CUDA elements (gst-plugins-bad, nvcodec) exist and a CUDA context
// can be made: one throwaway element taken to READY.
bool cudaWorks() {
  for (const char *name : {"cudaupload", "cudaconvertscale", "cudadownload"}) {
    GstElementFactory *factory = gst_element_factory_find(name);
    if (!factory)
      return false;
    gst_object_unref(factory);
  }
  GstElement *probe = gst_element_factory_make("cudaupload", nullptr);
  if (!probe)
    return false;
  gst_object_ref_sink(probe);
  const bool ok = gst_element_set_state(probe, GST_STATE_READY) == GST_STATE_CHANGE_SUCCESS;
  gst_element_set_state(probe, GST_STATE_NULL);
  gst_object_unref(probe);
  return ok;
}
// GStreamer's hardware decoders of video (NVDEC, VA-API of AMD and Intel,
// V4L2), off or on again. A new pipeline reads the ranks when it finds out
// what is in the file. Main thread.
void allowHardware(bool allowed) {
  static std::vector<std::pair<GstPluginFeature *, guint>> lowered;
  if (allowed) {
    for (const auto &[feature, rank] : lowered) {
      gst_plugin_feature_set_rank(feature, rank);
      gst_object_unref(feature);
    }
    lowered.clear();
    return;
  }
  if (!lowered.empty())
    return;
  GList *all = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_DECODER,
                                                     GST_RANK_MARGINAL);
  for (GList *it = all; it; it = it->next) {
    auto *feature = GST_PLUGIN_FEATURE(it->data);
    if (!hardwareVideoDecoder(GST_ELEMENT_FACTORY(it->data)))
      continue;
    lowered.emplace_back(GST_PLUGIN_FEATURE(gst_object_ref(feature)),
                         gst_plugin_feature_get_rank(feature));
    gst_plugin_feature_set_rank(feature, GST_RANK_NONE);
  }
  gst_plugin_feature_list_free(all);
}

const Setup &setup() {
  static const Setup result = [] {
    Setup s;
    GError *error = nullptr;
    if (!gst_init_check(nullptr, nullptr, &error)) {
      s.why = QStringLiteral("Nie można uruchomić GStreamera: %1")
                  .arg(error ? QString::fromUtf8(error->message) : QString());
      g_clear_error(&error);
      return s;
    }
    QStringList missing;
    for (const char *name :
         {"playbin", "appsink", "videoconvert", "videoscale", "videoflip"}) {
      if (GstElementFactory *factory = gst_element_factory_find(name))
        gst_object_unref(factory);
      else
        missing << QString::fromLatin1(name);
    }
    if (!missing.isEmpty()) {
      s.why = QStringLiteral("Brak elementów GStreamera: %1")
                  .arg(missing.join(QStringLiteral(", ")));
      return s;
    }
    if (GstElementFactory *factory = gst_element_factory_find("deinterlace")) {
      s.deinterlace = true;
      gst_object_unref(factory);
    }
    s.cuda = qgetenv("PRISM_VIDEO_GPU") != "0" && cudaWorks();
    s.ok = true;
    return s;
  }();
  return result;
}

// One decoded frame, copied out of GStreamer's buffer: holding GStreamer's
// own buffer in a texture could starve the decoder's buffer pool while GTK
// keeps the texture, and stall the video.
struct Picture {
  GBytes *bytes = nullptr;
  int width = 0, height = 0;
  bool nv12 = false, fullRange = false;
  int primaries = 1, transfer = 1, matrix = 1; // ISO/IEC 23091-4 (CICP)
  qint64 positionUs = -1;
};

bool copyFrame(GstSample *sample, Picture &out) {
  GstCaps *caps = gst_sample_get_caps(sample);
  GstBuffer *buffer = gst_sample_get_buffer(sample);
  GstVideoInfo info;
  if (!caps || !buffer || !gst_video_info_from_caps(&info, caps))
    return false;
  GstVideoFrame frame;
  if (!gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ))
    return false;
  const bool nv12 = GST_VIDEO_INFO_FORMAT(&info) == GST_VIDEO_FORMAT_NV12;
  // 4:2:0 needs even sizes: an odd last column or row is left out.
  const int width = GST_VIDEO_INFO_WIDTH(&info) & (nv12 ? ~1 : ~0);
  const int height = GST_VIDEO_INFO_HEIGHT(&info) & (nv12 ? ~1 : ~0);
  if (width < 2 || height < 2 || width > 16384 || height > 16384) {
    gst_video_frame_unmap(&frame);
    return false;
  }
  const gsize row = nv12 ? gsize(width) : gsize(width) * 4;
  const gsize size = nv12 ? row * height + row * (height / 2) : row * height;
  auto *data = static_cast<guint8 *>(g_try_malloc(size));
  if (!data) {
    gst_video_frame_unmap(&frame);
    return false;
  }
  auto copyPlane = [&](guint plane, int rows, guint8 *to) {
    const auto *from =
        static_cast<const guint8 *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, plane));
    const gsize stride = gsize(GST_VIDEO_FRAME_PLANE_STRIDE(&frame, plane));
    for (int y = 0; y < rows; ++y)
      std::memcpy(to + row * gsize(y), from + stride * gsize(y), row);
  };
  copyPlane(0, height, data);
  if (nv12)
    copyPlane(1, height / 2, data + row * gsize(height));
  gst_video_frame_unmap(&frame);

  out.bytes = g_bytes_new_take(data, size);
  out.width = width;
  out.height = height;
  out.nv12 = nv12;
  const GstVideoColorimetry &c = info.colorimetry;
  out.fullRange = c.range == GST_VIDEO_COLOR_RANGE_0_255;
  out.matrix = int(gst_video_color_matrix_to_iso(c.matrix));
  out.transfer = int(gst_video_transfer_function_to_iso(c.transfer));
  out.primaries = int(gst_video_color_primaries_to_iso(c.primaries));
  const GstSegment *segment = gst_sample_get_segment(sample);
  const GstClockTime pts = GST_BUFFER_PTS(buffer);
  if (segment && GST_CLOCK_TIME_IS_VALID(pts)) {
    const guint64 time =
        gst_segment_to_stream_time(segment, GST_FORMAT_TIME, pts);
    if (GST_CLOCK_TIME_IS_VALID(time))
      out.positionUs = qint64(time / 1000);
  }
  return true;
}

#if GTK_CHECK_VERSION(4, 20, 0)
GdkColorState *yuvState(const Picture &p) {
  GdkCicpParams *params = gdk_cicp_params_new();
  auto build = [&](int primaries, int transfer, int matrix) {
    gdk_cicp_params_set_color_primaries(params, guint(primaries));
    gdk_cicp_params_set_transfer_function(params, guint(transfer));
    gdk_cicp_params_set_matrix_coefficients(params, guint(matrix));
    gdk_cicp_params_set_range(params, p.fullRange ? GDK_CICP_RANGE_FULL
                                                  : GDK_CICP_RANGE_NARROW);
    return gdk_cicp_params_build_color_state(params, nullptr);
  };
  // SDR video: only the file's YUV matrix, the result taken as sRGB, as
  // GStreamer's videoconvert and ffmpeg show it (no primaries or transfer
  // conversion, which would tint saturated colours). HDR (PQ, HLG) keeps its
  // own description so GTK maps it to the screen.
  const bool hdr = p.transfer == 16 || p.transfer == 18;
  GdkColorState *state = build(hdr ? p.primaries : 1, hdr ? p.transfer : 13,
                               p.matrix);
  if (!state)
    state = build(1, 13, p.matrix);
  if (!state)
    state = build(1, 13, 1);
  g_object_unref(params);
  return state;
}
#endif

GdkTexture *makeTexture(const Picture &p) {
#if GTK_CHECK_VERSION(4, 20, 0)
  if (p.nv12) {
    GdkMemoryTextureBuilder *builder = gdk_memory_texture_builder_new();
    gdk_memory_texture_builder_set_bytes(builder, p.bytes);
    gdk_memory_texture_builder_set_width(builder, p.width);
    gdk_memory_texture_builder_set_height(builder, p.height);
    gdk_memory_texture_builder_set_format(builder, GDK_MEMORY_G8_B8R8_420);
    gdk_memory_texture_builder_set_stride_for_plane(builder, 0, gsize(p.width));
    gdk_memory_texture_builder_set_stride_for_plane(builder, 1, gsize(p.width));
    gdk_memory_texture_builder_set_offset(builder, 0, 0);
    gdk_memory_texture_builder_set_offset(builder, 1,
                                          gsize(p.width) * gsize(p.height));
    if (GdkColorState *state = yuvState(p)) {
      gdk_memory_texture_builder_set_color_state(builder, state);
      gdk_color_state_unref(state);
    }
    GdkTexture *texture = gdk_memory_texture_builder_build(builder);
    g_object_unref(builder);
    return texture;
  }
#endif
#if GTK_CHECK_VERSION(4, 14, 0)
  constexpr GdkMemoryFormat format = GDK_MEMORY_B8G8R8X8;
#else
  constexpr GdkMemoryFormat format = GDK_MEMORY_B8G8R8A8;
#endif
  return gdk_memory_texture_new(p.width, p.height, format, p.bytes,
                                gsize(p.width) * 4);
}
} // namespace

// The only state GStreamer's streaming threads touch. Shared by reference
// count, so nothing of the player is ever finalized on such a thread.
struct VideoSlot {
  std::mutex m;
  bool closed = false, queued = false;
  std::optional<Picture> pending;
  VideoPlayer::Impl *owner = nullptr; // main thread only, valid until closed
  // The frames' size limit, from the picture's size (main thread) and the
  // video's own size (its caps, streaming thread).
  GstElement *fit = nullptr; // the capsfilter (a reference), until closed
  bool cuda = false;
  int viewWidth = 0, viewHeight = 0, longSide = 0;
  int limitWidth = -1, limitHeight = -1; // in `fit` now
  ~VideoSlot() {
    if (pending)
      g_bytes_unref(pending->bytes);
    if (fit)
      gst_object_unref(fit);
  }
  // With `m` held. cudaconvertscale samples bilinearly (one texture fetch per
  // pixel, no mipmaps): scaled down more than 2× it skips pixels and fine
  // detail shimmers. So CUDA scales down at most 2× (the limit is never below
  // half the video's longer side, whatever the rotation) and GTK scales the
  // rest while drawing, with mipmaps. videoscale's bilinear2 widens its
  // filter instead and takes the whole way. True when the limit changed.
  bool updateLimit() {
    if (closed || !fit)
      return false;
    int width = viewWidth, height = viewHeight;
    if (width > 0 && cuda && longSide > 0) {
      const int half = std::min((longSide + 1) / 2, 16384);
      width = std::max(width, half);
      height = std::max(height, half);
    }
    if (width == limitWidth && height == limitHeight)
      return false;
    limitWidth = width;
    limitHeight = height;
    GstCaps *caps = fitCaps(width, height, cuda);
    g_object_set(fit, "caps", caps, nullptr); // tells the scaler to renegotiate
    gst_caps_unref(caps);
    return true;
  }
};
using SlotRef = std::shared_ptr<VideoSlot>;

struct VideoPlayer::Impl {
  VideoPlayer *q;
  GstElement *pipe = nullptr;
  GstBus *bus = nullptr;
  ControlRef control;
  bool endedBeforeSeek = false;
  SlotRef slot;
  guint tick = 0;
  bool wantPlaying = false, prepared = false, ended = false, canSeek = false,
       mute = false;
  qint64 duration = -1, lastFrameUs = -1;
  gint64 openedAt = 0;
  QString missingVideoDecoder; // GStreamer's name for the codec, if any
  QString info;                // pipelineInfo()
  GstElement *videoBin = nullptr; // owned by pipe
  int viewWidth = 0, viewHeight = 0; // setViewSize()
  gint64 viewSince = 0;
  int lastWidth = 0, lastHeight = 0; // the last frame shown
  // The film once more without the card, when its driver fails: it may be
  // broken, lack this kind of film, or lose the card after a suspend.
  QString path;
  Options options;
  bool software = false;  // this time without hardware decoders and CUDA
  bool announced = false; // prepared() was called for this film
  bool sawFrame = false;  // since the pipeline was made
  bool wasBlind = false;  // the hardware failed before its first frame
  qint64 resumeAt = -1;
  // Films in a row that only the processor could open. Two: the driver is
  // broken, and every later film would only start later because of it.
  static inline int brokenHardware = 0;

  explicit Impl(VideoPlayer *owner) : q(owner) {}
  void show(const Picture &p) {
    GdkTexture *texture = makeTexture(p);
    if (!texture)
      return;
    if (p.positionUs >= 0)
      lastFrameUs = p.positionUs;
    lastWidth = p.width;
    lastHeight = p.height;
    sawFrame = true;
    if (q->frame)
      q->frame(texture, p.positionUs);
    g_object_unref(texture);
  }
  void queryDuration() {
    gint64 value = -1;
    duration = pipe && gst_element_query_duration(pipe, GST_FORMAT_TIME, &value) &&
                       value > 0
                   ? value / 1000
                   : -1;
  }
  void querySeekable() {
    canSeek = false;
    GstQuery *query = gst_query_new_seeking(GST_FORMAT_TIME);
    if (gst_element_query(pipe, query)) {
      gboolean seekable = FALSE;
      gst_query_parse_seeking(query, nullptr, &seekable, nullptr, nullptr);
      canSeek = seekable;
    }
    gst_query_unref(query);
  }
  struct Decoder {
    QString name;
    bool hardware = false;
  };
  // The video decoder playbin chose.
  static Decoder decoderOf(GstElement *own) {
    Decoder decoder;
    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(own));
    GValue item = G_VALUE_INIT;
    bool done = false;
    while (!done) {
      switch (gst_iterator_next(it, &item)) {
      case GST_ITERATOR_OK: {
        auto *element = GST_ELEMENT(g_value_get_object(&item));
        GstElementFactory *factory = gst_element_get_factory(element);
        if (videoDecoder(factory))
          decoder = {QString::fromUtf8(GST_OBJECT_NAME(factory)),
                     hardwareVideoDecoder(factory)};
        g_value_reset(&item);
        break;
      }
      case GST_ITERATOR_RESYNC:
        gst_iterator_resync(it);
        break;
      default:
        done = true;
      }
    }
    g_value_unset(&item);
    gst_iterator_free(it);
    return decoder;
  }
  // The decoder and the caps reaching our video bin.
  void describe(GstElement *own) {
    const QString decoder = decoderOf(own).name;
    QString input;
    if (videoBin) {
      if (GstPad *pad = gst_element_get_static_pad(videoBin, "sink")) {
        if (GstCaps *caps = gst_pad_get_current_caps(pad)) {
          if (gst_caps_get_size(caps)) {
            GstCapsFeatures *features = gst_caps_get_features(caps, 0);
            const GstStructure *st = gst_caps_get_structure(caps, 0);
            gchar *f = features && !gst_caps_features_is_any(features)
                           ? gst_caps_features_to_string(features)
                           : nullptr;
            const gchar *format = gst_structure_get_string(st, "format");
            input = QStringLiteral("%1%2, %3")
                        .arg(QString::fromUtf8(gst_structure_get_name(st)),
                             f && *f ? QStringLiteral("(%1)").arg(QString::fromUtf8(f))
                                     : QString(),
                             QString::fromUtf8(format ? format : "?"));
            g_free(f);
          }
          gst_caps_unref(caps);
        }
        gst_object_unref(pad);
      }
    }
    info = QStringLiteral("%1 → %2").arg(decoder.isEmpty() ? QStringLiteral("?") : decoder,
                                         input.isEmpty() ? QStringLiteral("?") : input);
  }
  // After an error of a pipeline that used the card: the same film from the
  // same place, decoded by the processor. Once per film.
  bool goOnWithoutCard(GstElement *own) {
    if (software)
      return false;
    const Decoder decoder = decoderOf(own);
    if (!decoder.hardware && !(setup().cuda && !decoder.name.isEmpty()))
      return false;
    const bool play = wantPlaying, blind = !sawFrame;
    const qint64 at = blind ? -1 : lastFrameUs;
    software = true;
    if (!start())
      return false;
    wasBlind = blind && decoder.hardware;
    resumeAt = at;
    if (play)
      q->play();
    return true;
  }
  bool start();
  void handle(GstMessage *message, GstElement *own) {
    switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_ERROR: {
      GError *error = nullptr;
      gchar *debug = nullptr;
      gst_message_parse_error(message, &error, &debug);
      const QString text =
          error ? QString::fromUtf8(error->message).left(300) : QString();
      g_clear_error(&error);
      g_free(debug);
      if (!goOnWithoutCard(own) && q->failed)
        q->failed(text);
      break;
    }
    case GST_MESSAGE_EOS:
      ended = true;
      if (q->ended)
        q->ended();
      break;
    case GST_MESSAGE_ELEMENT: {
      // playbin skips a stream it has no decoder for and plays the rest:
      // remember a missing video decoder, so sound alone is not taken for a
      // working video.
      const GstStructure *st = gst_message_get_structure(message);
      const GstCaps *caps = nullptr;
      if (st && gst_structure_has_name(st, "missing-plugin") &&
          !g_strcmp0(gst_structure_get_string(st, "type"), "decoder") &&
          gst_structure_get(st, "detail", GST_TYPE_CAPS, &caps, nullptr) && caps) {
        const GstStructure *media =
            gst_caps_get_size(caps) ? gst_caps_get_structure(caps, 0) : nullptr;
        if (media && g_str_has_prefix(gst_structure_get_name(media), "video/") &&
            missingVideoDecoder.isEmpty()) {
          const gchar *name = gst_structure_get_string(st, "name");
          missingVideoDecoder = QString::fromUtf8(name ? name : gst_structure_get_name(media));
        }
        gst_caps_unref(const_cast<GstCaps *>(caps));
      }
      break;
    }
    case GST_MESSAGE_ASYNC_DONE:
      if (GST_MESSAGE_SRC(message) == GST_OBJECT(own) && !prepared) {
        prepared = true;
        if (!software) {
          if (decoderOf(own).hardware)
            brokenHardware = 0;
        } else if (std::exchange(wasBlind, false))
          ++brokenHardware;
        if (brokenHardware < 2)
          allowHardware(true);
        gint videos = 0;
        g_object_get(own, "n-video", &videos, nullptr);
        if (videos == 0) {
          if (q->failed)
            q->failed(missingVideoDecoder.isEmpty()
                          ? QStringLiteral("Ten plik nie ma ścieżki obrazu.")
                          : QStringLiteral("Brak dekodera obrazu: %1").arg(missingVideoDecoder));
          break;
        }
        queryDuration();
        querySeekable();
        describe(own);
        if (resumeAt > 0)
          q->seek(std::exchange(resumeAt, -1));
        if (!std::exchange(announced, true) && q->prepared)
          q->prepared();
      }
      break;
    case GST_MESSAGE_DURATION_CHANGED:
      queryDuration();
      break;
    case GST_MESSAGE_LATENCY:
      gst_bin_recalculate_latency(GST_BIN(own));
      break;
    case GST_MESSAGE_CLOCK_LOST:
      if (wantPlaying && !ended)
        Control::set(control, GST_STATE_PLAYING, true);
      break;
    default:
      break;
    }
  }
  // A picture size that has held for a moment goes to the pipeline. A video
  // that is paused, or at its end, shows its frame again when the limit grew
  // and that frame was smaller than the video.
  void applyViewSize() {
    if (!slot || g_get_monotonic_time() - viewSince < viewSettleUs)
      return;
    bool larger = false, scaledDown = false;
    {
      std::lock_guard lock(slot->m);
      if (viewWidth == slot->viewWidth && viewHeight == slot->viewHeight)
        return;
      const int oldWidth = slot->limitWidth, oldHeight = slot->limitHeight;
      slot->viewWidth = viewWidth;
      slot->viewHeight = viewHeight;
      if (!slot->updateLimit())
        return;
      larger = oldWidth > 0 && (slot->limitWidth == 0 || slot->limitWidth > oldWidth ||
                                slot->limitHeight > oldHeight);
      scaledDown = slot->longSide <= 0 || std::max(lastWidth, lastHeight) < slot->longSide - 1;
    }
    if (larger && scaledDown && prepared && (!wantPlaying || ended))
      refresh();
  }
  // The current frame decoded again (it then passes the new size limit),
  // without playing on: a flushing, exact seek to it. At the end, the
  // pipeline pauses first, so it does not reach the end a second time;
  // play() still starts again from the beginning.
  void refresh() {
    if (ended) {
      wantPlaying = false;
      Control::set(control, GST_STATE_PAUSED);
    }
    const qint64 at = ended ? lastFrameUs : q->positionUs();
    endedBeforeSeek = false;
    if (at >= 0)
      Control::go(control, {at, GstSeekFlags(GST_SEEK_FLAG_FLUSH |
                                              GST_SEEK_FLAG_ACCURATE)});
  }
  // Every 100 ms while a file is open: GStreamer's messages, then progress.
  void poll() {
    // A callback may close the player (or open the next file): keep our own
    // references and stop as soon as the pipeline is no longer ours.
    GstElement *own = GST_ELEMENT(gst_object_ref(pipe));
    GstBus *messages = GST_BUS(gst_object_ref(bus));
    while (pipe == own) {
      GstMessage *message = gst_bus_pop(messages);
      if (!message)
        break;
      handle(message, own);
      gst_message_unref(message);
    }
    // A seek away from the end that the pipeline did not take.
    if (pipe == own && control->refused.exchange(false) && endedBeforeSeek)
      ended = true;
    if (pipe == own && !prepared &&
        g_get_monotonic_time() - openedAt > prepareLimitUs) {
      openedAt = G_MAXINT64 / 2; // once
      if (!goOnWithoutCard(own) && q->failed)
        q->failed(QStringLiteral("Film nie jest gotowy po 20 s."));
    }
    if (pipe == own && q->progress)
      q->progress(); // the view passes its size on from here
    if (pipe == own)
      applyViewSize();
    gst_object_unref(messages);
    gst_object_unref(own);
  }
};

namespace {
GstFlowReturn deliver(GstAppSink *sink, bool preroll, gpointer data) {
  const SlotRef &slot = *static_cast<SlotRef *>(data);
  GstSample *sample = preroll ? gst_app_sink_try_pull_preroll(sink, 0)
                              : gst_app_sink_try_pull_sample(sink, 0);
  if (!sample)
    return GST_FLOW_OK;
  {
    std::lock_guard lock(slot->m);
    if (slot->closed) {
      gst_sample_unref(sample);
      return GST_FLOW_OK;
    }
  }
  Picture picture;
  const bool copied = copyFrame(sample, picture);
  gst_sample_unref(sample);
  if (!copied)
    return GST_FLOW_OK;
  bool schedule = false;
  {
    std::lock_guard lock(slot->m);
    if (slot->closed) {
      g_bytes_unref(picture.bytes);
      return GST_FLOW_OK;
    }
    if (slot->pending)
      g_bytes_unref(slot->pending->bytes); // only the newest frame counts
    slot->pending = picture;
    schedule = !std::exchange(slot->queued, true);
  }
  if (schedule)
    g_idle_add_full(
        G_PRIORITY_DEFAULT,
        +[](gpointer data) -> gboolean {
          const SlotRef &slot = *static_cast<SlotRef *>(data);
          std::optional<Picture> picture;
          VideoPlayer::Impl *owner = nullptr;
          {
            std::lock_guard lock(slot->m);
            slot->queued = false;
            if (slot->closed)
              return G_SOURCE_REMOVE;
            picture.swap(slot->pending);
            owner = slot->owner;
          }
          if (picture) {
            owner->show(*picture);
            g_bytes_unref(picture->bytes);
          }
          return G_SOURCE_REMOVE;
        },
        new SlotRef(slot),
        +[](gpointer data) { delete static_cast<SlotRef *>(data); });
  return GST_FLOW_OK;
}
} // namespace

VideoPlayer::VideoPlayer() : d(new Impl(this)) {}
VideoPlayer::~VideoPlayer() { close(); }
bool VideoPlayer::available() { return setup().ok; }
QString VideoPlayer::unavailableReason() { return setup().why; }
bool VideoPlayer::drain(int timeoutMs) { return reaper().drain(timeoutMs); }
int VideoPlayer::livePipelines() { return alive.load(); }
int VideoPlayer::stuckPipelines() { return reaper().stuck(); }
quint64 VideoPlayer::seeksDone() { return seekCount.load(); }
bool VideoPlayer::cudaConversion() { return setup().cuda; }

bool VideoPlayer::open(const QString &path, const Options &options) {
  close();
  if (!available())
    return false;
  d->path = path;
  d->options = options;
  d->software = d->announced = d->wasBlind = false;
  d->resumeAt = -1;
  return d->start();
}
bool VideoPlayer::Impl::start() {
  Impl *const d = this;
  q->close();
  if (software)
    allowHardware(false);
  GError *error = nullptr;
  gchar *uri = gst_filename_to_uri(QFile::encodeName(path).constData(), &error);
  g_clear_error(&error);
  if (!uri)
    return false;
  // Rotation from the file's orientation tag (phones), square pixels, and the
  // one pixel format GTK takes best. With CUDA all of that happens on the GPU:
  // NVDEC's frames never leave it until cudadownload copies the finished 8-bit
  // frame out, and a software decoder's frames are uploaded once. Without
  // CUDA the processor does it; every step passes through untouched when the
  // decoder already delivers that.
  //
  // Without CUDA, playbin adds no converter of its own ("native video"): its
  // videoscale, before our videoflip, fixed the size before the rotation was
  // known, and a phone video came out too small. The deinterlacer playbin
  // would add then comes first in our own chain (it passes progressive video
  // through untouched). With CUDA, playbin's deinterlacer stays; for a file
  // with fields our chain takes system memory only, so NVDEC hands its frames
  // over there and the deinterlacer can read them (Options::interlaced).
  const bool cuda = setup().cuda && !software;
  const QByteArray description =
      cuda ? QByteArray(options.interlaced ? "capsfilter caps=video/x-raw ! " : "") +
                 "cudaupload ! cudaconvertscale video-direction=auto ! "
                 "capsfilter name=fit ! cudadownload ! appsink name=frames"
           : QByteArray(setup().deinterlace ? "deinterlace ! " : "") +
                 "videoconvert n-threads=4 ! videoflip video-direction=auto ! "
                 "videoscale method=bilinear2 ! capsfilter name=fit ! "
                 "appsink name=frames";
  GstElement *video = gst_parse_bin_from_description(description.constData(), TRUE, &error);
  g_clear_error(&error);
  // Classic playbin (decodebin2), not playbin3: GStreamer 1.28's decodebin3
  // can deadlock when the pipeline is stopped while a file is still exposing
  // its streams (decodebin3's reset holds its selection lock while waiting
  // for a multiqueue thread that waits for that lock), i.e. exactly when
  // arrows switch videos quickly. ky-prism needs none of playbin3's extras.
  GstElement *pipe = gst_element_factory_make("playbin", nullptr);
  if (!video || !pipe) {
    g_free(uri);
    if (video)
      gst_object_unref(gst_object_ref_sink(video));
    if (pipe)
      gst_object_unref(gst_object_ref_sink(pipe));
    return false;
  }
  gst_object_ref_sink(pipe);
  GstElement *sink = gst_bin_get_by_name(GST_BIN(video), "frames");
  GstCaps *caps = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING,
      gtkTakesNv12 && !options.rgb ? "NV12" : rgbFormat, "pixel-aspect-ratio",
      GST_TYPE_FRACTION, 1, 1, nullptr);
  g_object_set(sink, "caps", caps, "sync", TRUE, "max-buffers", 2u, "drop",
               TRUE, "enable-last-sample", FALSE, "qos", TRUE, nullptr);
  gst_caps_unref(caps);
  auto slot = std::make_shared<VideoSlot>();
  slot->owner = d;
  slot->fit = gst_bin_get_by_name(GST_BIN(video), "fit");
  slot->cuda = cuda;
  slot->viewWidth = d->viewWidth;
  slot->viewHeight = d->viewHeight;
  {
    std::lock_guard lock(slot->m);
    slot->updateLimit();
  }
  {
    // The video's size, as it reaches the bin: the 2× floor of the CUDA limit
    // is set before the first frame is scaled (no renegotiation afterwards),
    // and a paused video is not decoded again for a frame already whole.
    GstPad *input = gst_element_get_static_pad(video, "sink");
    gst_pad_add_probe(
        input, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
        +[](GstPad *, GstPadProbeInfo *info, gpointer data) -> GstPadProbeReturn {
          GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
          GstCaps *caps = nullptr;
          if (GST_EVENT_TYPE(event) != GST_EVENT_CAPS)
            return GST_PAD_PROBE_OK;
          gst_event_parse_caps(event, &caps);
          const GstStructure *st =
              caps && gst_caps_get_size(caps) ? gst_caps_get_structure(caps, 0) : nullptr;
          int width = 0, height = 0, parN = 1, parD = 1;
          if (!st || !gst_structure_get_int(st, "width", &width) ||
              !gst_structure_get_int(st, "height", &height) || width <= 0 || height <= 0)
            return GST_PAD_PROBE_OK;
          if (!gst_structure_get_fraction(st, "pixel-aspect-ratio", &parN, &parD) ||
              parN <= 0 || parD <= 0)
            parN = parD = 1;
          const int shown = int(std::clamp<gint64>(gint64(width) * parN / parD, 1, 65536));
          const SlotRef &slot = *static_cast<SlotRef *>(data);
          std::lock_guard lock(slot->m);
          slot->longSide = std::max(shown, height);
          slot->updateLimit();
          return GST_PAD_PROBE_OK;
        },
        new SlotRef(slot), +[](gpointer data) { delete static_cast<SlotRef *>(data); });
    gst_object_unref(input);
  }
  GstAppSinkCallbacks callbacks{};
  callbacks.new_preroll = +[](GstAppSink *s, gpointer data) {
    return deliver(s, true, data);
  };
  callbacks.new_sample = +[](GstAppSink *s, gpointer data) {
    return deliver(s, false, data);
  };
  gst_app_sink_set_callbacks(
      GST_APP_SINK(sink), &callbacks, new SlotRef(slot),
      +[](gpointer data) { delete static_cast<SlotRef *>(data); });
  gst_object_unref(sink);
  // Video, audio and software volume; subtitles are not drawn. Deinterlaced
  // by playbin on the CUDA path, by our chain otherwise (native video).
  const guint flags = 0x1 | 0x2 | 0x10 |
                      (cuda ? (setup().deinterlace ? 0x200 : 0) : 0x40);
  g_object_set(pipe, "uri", uri, "video-sink", video, "flags", flags, "mute",
               gboolean(d->mute), nullptr);
  g_free(uri);
  if (options.silentAudio) {
    GstElement *audio = gst_element_factory_make("fakesink", nullptr);
    g_object_set(audio, "sync", TRUE, nullptr);
    g_object_set(pipe, "audio-sink", audio, nullptr);
  }
  ++alive;
  g_object_weak_ref(
      G_OBJECT(pipe), +[](gpointer, GObject *) { --alive; }, nullptr);
  d->pipe = pipe;
  d->bus = gst_element_get_bus(pipe);
  d->control = std::make_shared<Control>(pipe);
  d->endedBeforeSeek = false;
  d->slot = std::move(slot);
  d->wantPlaying = d->prepared = d->ended = d->canSeek = false;
  d->missingVideoDecoder.clear();
  d->info.clear();
  d->videoBin = video;
  d->lastWidth = d->lastHeight = 0;
  d->duration = d->lastFrameUs = -1;
  d->openedAt = g_get_monotonic_time();
  d->tick = g_timeout_add(
      100,
      +[](gpointer data) -> gboolean {
        static_cast<Impl *>(data)->poll();
        return G_SOURCE_CONTINUE;
      },
      d);
  // A failure arrives as an error message on the bus.
  Control::set(d->control, GST_STATE_PAUSED);
  return true;
}

void VideoPlayer::close() {
  if (!d->pipe)
    return;
  g_source_remove(d->tick);
  d->tick = 0;
  {
    std::lock_guard lock(d->slot->m);
    d->slot->closed = true;
    if (d->slot->pending) {
      g_bytes_unref(d->slot->pending->bytes);
      d->slot->pending.reset();
    }
    if (d->slot->fit)
      gst_object_unref(std::exchange(d->slot->fit, nullptr));
  }
  d->slot.reset();
  gst_object_unref(d->bus);
  d->bus = nullptr;
  d->control->close();
  reaper().push(std::exchange(d->pipe, nullptr), std::exchange(d->control, nullptr));
  d->wantPlaying = d->prepared = d->ended = d->canSeek = false;
  d->missingVideoDecoder.clear();
  d->info.clear();
  d->videoBin = nullptr;
  d->sawFrame = false;
  d->duration = d->lastFrameUs = -1;
  if (d->brokenHardware < 2)
    allowHardware(true);
}

bool VideoPlayer::isOpen() const { return d->pipe; }
void VideoPlayer::play() {
  if (!d->pipe)
    return;
  d->wantPlaying = true;
  Control::set(d->control, GST_STATE_PLAYING);
  if (d->ended)
    seek(0);
}
void VideoPlayer::pause() {
  if (!d->pipe)
    return;
  d->wantPlaying = false;
  Control::set(d->control, GST_STATE_PAUSED);
}
bool VideoPlayer::playing() const {
  return d->pipe && d->wantPlaying && !d->ended;
}
bool VideoPlayer::isPrepared() const { return d->prepared; }
bool VideoPlayer::isEnded() const { return d->ended; }
bool VideoPlayer::seekable() const { return d->canSeek; }
qint64 VideoPlayer::durationUs() const { return d->duration; }
qint64 VideoPlayer::positionUs() const {
  if (d->pipe)
    if (const auto target = d->control->target())
      return *target;
  gint64 value = -1;
  if (d->pipe && gst_element_query_position(d->pipe, GST_FORMAT_TIME, &value) &&
      value >= 0)
    return value / 1000;
  return d->lastFrameUs;
}
void VideoPlayer::seek(qint64 us, bool exact) {
  if (!d->pipe || !d->prepared)
    return;
  us = std::max<qint64>(0, us);
  if (d->duration > 0)
    us = std::min(us, d->duration);
  const auto flags = GstSeekFlags(
      GST_SEEK_FLAG_FLUSH |
      (exact ? GST_SEEK_FLAG_ACCURATE
             : GST_SEEK_FLAG_KEY_UNIT | GST_SEEK_FLAG_SNAP_NEAREST));
  d->endedBeforeSeek = d->ended;
  d->ended = false;
  Control::go(d->control, {us, flags});
}
void VideoPlayer::setMuted(bool muted) {
  d->mute = muted;
  if (d->pipe)
    g_object_set(d->pipe, "mute", gboolean(muted), nullptr);
}
bool VideoPlayer::muted() const { return d->mute; }
void VideoPlayer::setViewSize(int width, int height) {
  if (width <= 0 || height <= 0)
    width = height = 0;
  width = std::min(width, 16384);
  height = std::min(height, 16384);
  if (width && height) {
    width = std::max(width, 16);
    height = std::max(height, 16);
  }
  if (width == d->viewWidth && height == d->viewHeight)
    return;
  d->viewWidth = width;
  d->viewHeight = height;
  d->viewSince = g_get_monotonic_time();
}
QString VideoPlayer::pipelineInfo() const { return d->info; }

#endif

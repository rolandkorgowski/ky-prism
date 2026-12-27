// The video player without a window. Frames arrive as textures with the
// colours and the orientation ffmpeg itself decodes; on GTK 4.20+ they stay
// NV12, so GTK converts them on the GPU. A seek while paused shows the new
// frame, the end and broken files are reported, and many fast open/close
// cycles with random pauses (as when holding an arrow key) leave no pipeline,
// thread or file descriptor behind and never start an OpenGL thread.
// Fixtures are written with ffmpeg; without ffmpeg or GStreamer: skip (77).
// PRISM_VIDEO_CYCLES sets the number of cycles (default 24); with
// PRISM_VIDEO_REAL_AUDIO=1 the cycles use the system audio output, muted.
#include "gtkbase.h"
#include "video_player.h"
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <functional>
#include <map>
#include <random>
#include <tuple>
#include <vector>
#ifdef PRISM_HAVE_GSTREAMER
#include <gst/gst.h>
#endif

namespace {
// Whether GStreamer has a decoder it would pick for `caps` (codecs are
// optional packages: a missing one is a skip, never a failed installation).
bool decodes(const char *caps) {
#ifdef PRISM_HAVE_GSTREAMER
  GList *all = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_DECODER,
                                                     GST_RANK_MARGINAL);
  GstCaps *wanted = gst_caps_from_string(caps);
  GList *usable = gst_element_factory_list_filter(all, wanted, GST_PAD_SINK, FALSE);
  const bool found = usable != nullptr;
  gst_plugin_feature_list_free(usable);
  gst_plugin_feature_list_free(all);
  gst_caps_unref(wanted);
  return found;
#else
  (void)caps;
  return false;
#endif
}
#ifdef PRISM_HAVE_GSTREAMER
// A card with a broken driver: GStreamer prefers this decoder of H.264, it
// shows `goodFrames` grey frames and then fails.
std::atomic_int goodFrames{0}, brokenUses{0};
struct Broken {
  GstElement parent;
  GstPad *out;
  int frames;
};
struct BrokenClass {
  GstElementClass parent;
};
G_DEFINE_TYPE(Broken, broken, GST_TYPE_ELEMENT)
GstFlowReturn brokenChain(GstPad *, GstObject *parent, GstBuffer *buffer) {
  auto *self = reinterpret_cast<Broken *>(parent);
  const GstClockTime pts = GST_BUFFER_PTS(buffer), length = GST_BUFFER_DURATION(buffer);
  gst_buffer_unref(buffer);
  if (!self->frames)
    ++brokenUses;
  if (self->frames++ >= goodFrames) {
    GST_ELEMENT_ERROR(self, STREAM, DECODE, ("broken driver"), (nullptr));
    return GST_FLOW_ERROR;
  }
  constexpr gsize size = 320 * 180 * 3 / 2;
  GstBuffer *grey = gst_buffer_new_allocate(nullptr, size, nullptr);
  gst_buffer_memset(grey, 0, 128, size);
  GST_BUFFER_PTS(grey) = pts;
  GST_BUFFER_DURATION(grey) = length;
  return gst_pad_push(self->out, grey);
}
gboolean brokenEvent(GstPad *pad, GstObject *parent, GstEvent *event) {
  if (GST_EVENT_TYPE(event) != GST_EVENT_CAPS)
    return gst_pad_event_default(pad, parent, event);
  gst_event_unref(event);
  GstCaps *caps = gst_caps_from_string("video/x-raw,format=NV12,width=320,height=180,"
                                       "framerate=30/1,pixel-aspect-ratio=1/1");
  const gboolean ok = gst_pad_push_event(reinterpret_cast<Broken *>(parent)->out,
                                         gst_event_new_caps(caps));
  gst_caps_unref(caps);
  return ok;
}
void broken_init(Broken *self) {
  auto *klass = GST_ELEMENT_GET_CLASS(self);
  GstPad *in = gst_pad_new_from_template(gst_element_class_get_pad_template(klass, "sink"),
                                         "sink");
  gst_pad_set_chain_function(in, brokenChain);
  gst_pad_set_event_function(in, brokenEvent);
  gst_element_add_pad(GST_ELEMENT(self), in);
  self->out = gst_pad_new_from_template(gst_element_class_get_pad_template(klass, "src"),
                                        "src");
  gst_element_add_pad(GST_ELEMENT(self), self->out);
  self->frames = 0;
}
void broken_class_init(BrokenClass *klass) {
  auto *element = GST_ELEMENT_CLASS(klass);
  gst_element_class_set_static_metadata(element, "Broken", "Codec/Decoder/Video/Hardware",
                                        "Fails", "ky-prism");
  for (const auto &[name, direction, text] :
       {std::tuple{"sink", GST_PAD_SINK, "video/x-h264"},
        std::tuple{"src", GST_PAD_SRC, "video/x-raw,format=NV12"}}) {
    GstCaps *caps = gst_caps_from_string(text);
    gst_element_class_add_pad_template(
        element, gst_pad_template_new(name, direction, GST_PAD_ALWAYS, caps));
    gst_caps_unref(caps);
  }
}
#endif
int failures = 0;
void check(bool ok, const QString &what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.toUtf8().constData());
    ++failures;
  }
}
QString ffmpeg;
bool encode(const QStringList &arguments) {
  QProcess p;
  p.setProcessChannelMode(QProcess::ForwardedErrorChannel);
  p.start(ffmpeg, QStringList{"-nostdin", "-v", "error", "-y"} + arguments);
  return p.waitForFinished(120000) && p.exitStatus() == QProcess::NormalExit &&
         p.exitCode() == 0;
}
// The first frame as ffmpeg shows it (display rotation applied), RGB24.
QByteArray reference(const QString &file, int &width, int &height) {
  QProcess p;
  p.start(ffmpeg, {"-nostdin", "-v", "error", "-i", file, "-frames:v", "1",
                   "-f", "rawvideo", "-pix_fmt", "rgb24", "-"});
  if (!p.waitForFinished(60000) || p.exitCode() != 0)
    return {};
  QProcess probe;
  probe.start(ffmpeg, {"-nostdin", "-v", "info", "-i", file, "-frames:v", "1",
                       "-vf", "showinfo", "-f", "null", "-"});
  probe.waitForFinished(60000);
  const QString info = QString::fromUtf8(probe.readAllStandardError());
  const auto size = info.section(" s:", 1, 1).section(' ', 0, 0);
  width = size.section('x', 0, 0).toInt();
  height = size.section('x', 1, 1).toInt();
  return p.readAllStandardOutput();
}
bool pump(int ms, const std::function<bool()> &done = {}) {
  const gint64 end = g_get_monotonic_time() + gint64(ms) * 1000;
  while (g_get_monotonic_time() < end) {
    if (done && done())
      return true;
    if (!g_main_context_iteration(nullptr, FALSE))
      g_usleep(2000);
  }
  return done ? done() : true;
}
std::map<QString, int> threads() {
  std::map<QString, int> names;
  const auto tasks = QDir("/proc/self/task").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
  for (const auto &task : tasks) {
    QFile comm("/proc/self/task/" + task + "/comm");
    if (!comm.open(QIODevice::ReadOnly))
      continue;
    QString name = QString::fromUtf8(comm.readAll()).trimmed().section(':', 0, 0);
    while (!name.isEmpty() && name.back().isDigit())
      name.chop(1);
    ++names[name];
  }
  return names;
}
int total(const std::map<QString, int> &names) {
  int sum = 0;
  for (const auto &[name, count] : names)
    sum += count;
  return sum;
}
int descriptors() {
  return int(QDir("/proc/self/fd").entryList(QDir::NoDotAndDotDot | QDir::System |
                                             QDir::Files | QDir::Dirs)
                 .size());
}

struct Watch {
  int frames = 0;
  qint64 position = -1;
  bool prepared = false, ended = false;
  QString error;
  GdkTexture *last = nullptr;
  explicit Watch(VideoPlayer &p) {
    p.frame = [this](GdkTexture *t, qint64 us) {
      ++frames;
      position = us;
      g_set_object(&last, t);
    };
    p.prepared = [this] { prepared = true; };
    p.ended = [this] { ended = true; };
    p.failed = [this](const QString &text) { error = text; };
  }
  ~Watch() { g_clear_object(&last); }
};

// The size the player gives a `w`×`h` video in a `bw`×`bh` picture: fitted
// keeping its proportions, never larger, and on the CUDA path scaled down at
// most 2× (bilinear, see VideoSlot::updateLimit; GTK draws the rest).
std::pair<int, int> fitted(int w, int h, int bw, int bh) {
  if (bw <= 0 || bh <= 0)
    return {w, h};
  if (VideoPlayer::cudaConversion()) {
    const int half = (std::max(w, h) + 1) / 2;
    bw = std::max(bw, half);
    bh = std::max(bh, half);
  }
  if (w <= bw && h <= bh)
    return {w, h};
  const double scale = std::min(double(bw) / w, double(bh) / h);
  return {int(std::lround(w * scale)), int(std::lround(h * scale))};
}

std::vector<guchar> rgb(GdkTexture *texture) {
  const int w = gdk_texture_get_width(texture),
            h = gdk_texture_get_height(texture);
  std::vector<guchar> data(size_t(w) * size_t(h) * 3);
  GdkTextureDownloader *downloader = gdk_texture_downloader_new(texture);
  gdk_texture_downloader_set_format(downloader, GDK_MEMORY_R8G8B8);
  gdk_texture_downloader_download_into(downloader, data.data(), size_t(w) * 3);
  gdk_texture_downloader_free(downloader);
  return data;
}

// How combed a frame looks: the mean vertical second difference of green in
// its middle. The two fields of a moving picture woven into one frame give a
// large value (about 6 for the fixture below), deinterlaced or progressive
// frames a small one (below 2).
double comb(GdkTexture *texture) {
  const int w = gdk_texture_get_width(texture), h = gdk_texture_get_height(texture);
  const auto px = rgb(texture);
  auto green = [&](int x, int y) { return int(px[(size_t(y) * w + x) * 3 + 1]); };
  double sum = 0;
  int n = 0;
  for (int y = h / 4; y < 3 * h / 4; y += 2)
    for (int x = w / 4; x < 3 * w / 4; x += 4, ++n)
      sum += std::abs(2 * green(x, y) - green(x, y - 1) - green(x, y + 1));
  return n ? sum / n : 0;
}

// Plays `file` until the first frame and compares the centres of its four
// quadrants with ffmpeg's own decode; with a `box`, the frame scaled down to
// fit it.
void colours(const QString &file, const QString &label, bool forceRgb,
             int boxWidth = 0, int boxHeight = 0) {
  int w = 0, h = 0;
  const QByteArray expected = reference(file, w, h);
  if (expected.size() != qsizetype(w) * h * 3 || w <= 0) {
    check(false, label + ": ffmpeg reference frame");
    return;
  }
  VideoPlayer player;
  Watch watch(player);
  VideoPlayer::Options options;
  options.rgb = forceRgb;
  options.silentAudio = true;
  player.setViewSize(boxWidth, boxHeight);
  check(player.open(file, options), label + ": opens");
  player.play();
  if (!pump(15000, [&] { return watch.last || !watch.error.isEmpty(); })) {
    check(false, label + ": a frame within 15 s");
    return;
  }
  if (!watch.error.isEmpty()) {
    check(false, label + ": plays (" + watch.error + ")");
    return;
  }
  pump(2000, [&] { return player.isPrepared(); });
  std::printf("%s: %s\n", label.toUtf8().constData(), player.pipelineInfo().toUtf8().constData());
  if (VideoPlayer::cudaConversion() && player.pipelineInfo().startsWith("nv"))
    check(player.pipelineInfo().contains("CUDAMemory"),
          label + ": NVDEC frames stay on the GPU for the conversion (" +
              player.pipelineInfo() + ")");
  GdkTexture *t = watch.last;
  // The size expected: ffmpeg's, fitted into the box.
  const auto [fw, fh] = fitted(w, h, boxWidth, boxHeight);
  const int tw = gdk_texture_get_width(t), th = gdk_texture_get_height(t);
  check(std::abs(tw - fw) <= 1 && std::abs(th - fh) <= 1,
        QString("%1: size %2×%3 as ffmpeg shows it (fitted), got %4×%5")
            .arg(label)
            .arg(fw)
            .arg(fh)
            .arg(tw)
            .arg(th));
#if GTK_CHECK_VERSION(4, 20, 0)
  if (!forceRgb)
    check(gdk_texture_get_format(t) == GDK_MEMORY_G8_B8R8_420,
          label + ": NV12 texture (GTK converts on the GPU)");
#endif
  if (std::abs(tw - fw) > 1 || std::abs(th - fh) > 1)
    return;
  const auto got = rgb(t);
  for (const auto &[fx, fy] : std::array<std::pair<double, double>, 4>{
           {{0.25, 0.25}, {0.75, 0.25}, {0.25, 0.75}, {0.75, 0.75}}}) {
    const int x = int(fx * w), y = int(fy * h);
    const size_t at = (size_t(y) * w + x) * 3;
    const size_t shown = (size_t(fy * th) * tw + size_t(fx * tw)) * 3;
    int worst = 0;
    for (int c = 0; c < 3; ++c)
      worst = std::max(worst, std::abs(int(got[shown + c]) -
                                       int(guchar(expected[qsizetype(at) + c]))));
    check(worst <= 24, QString("%1: colour at (%2, %3) off by %4: got %5,%6,%7 "
                               "want %8,%9,%10")
                           .arg(label)
                           .arg(x)
                           .arg(y)
                           .arg(worst)
                           .arg(got[shown])
                           .arg(got[shown + 1])
                           .arg(got[shown + 2])
                           .arg(guchar(expected[qsizetype(at)]))
                           .arg(guchar(expected[qsizetype(at) + 1]))
                           .arg(guchar(expected[qsizetype(at) + 2])));
  }
}
} // namespace

int main() {
  VideoPlayer::applyDecoderRanks();
  ffmpeg = QStandardPaths::findExecutable("ffmpeg");
  if (ffmpeg.isEmpty()) {
    std::puts("SKIP: no ffmpeg for the fixtures");
    return 77;
  }
  if (!VideoPlayer::available()) {
    std::printf("SKIP: %s\n", VideoPlayer::unavailableReason().toUtf8().constData());
    return 77;
  }
  if (qEnvironmentVariableIsSet("PRISM_VIDEO_BENCH")) {
    // By hand: PRISM_VIDEO_BENCH=film.mp4 prints the frames delivered per
    // second; PRISM_VIDEO_BOX=1920x1080 limits them to that picture size.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    const QString box = qEnvironmentVariable("PRISM_VIDEO_BOX");
    player.setViewSize(box.section('x', 0, 0).toInt(), box.section('x', 1, 1).toInt());
    player.open(qEnvironmentVariable("PRISM_VIDEO_BENCH"), options);
    player.play();
    if (!pump(15000, [&] { return watch.frames > 0 || !watch.error.isEmpty(); }) ||
        !watch.error.isEmpty()) {
      std::printf("bench: no frame (%s)\n", watch.error.toUtf8().constData());
      return 1;
    }
    pump(1000);
    const int startFrames = watch.frames;
    const qint64 startPos = watch.position;
    pump(5000);
    std::printf("bench: %d×%d, %.1f frames/s shown, %.2f s of video in 5 s\n",
                gdk_texture_get_width(watch.last), gdk_texture_get_height(watch.last),
                (watch.frames - startFrames) / 5.0, (watch.position - startPos) / 1e6);
    return 0;
  }
  std::printf("conversion: %s\n", VideoPlayer::cudaConversion() ? "CUDA (GPU)" : "processor");
  if (!decodes("video/x-h264, stream-format=byte-stream, alignment=au") &&
      !decodes("video/x-h264, stream-format=avc, alignment=au")) {
    std::puts("SKIP: GStreamer has no H.264 decoder (gstreamer1.0-libav)");
    return 77;
  }
  QTemporaryDir dir;
  const QString quad = dir.filePath("quad.mp4"), moving = dir.filePath("moving.mp4"),
                rotated = dir.filePath("rotated.mp4"), hevc = dir.filePath("hevc10.mkv"),
                vp9 = dir.filePath("vp9.webm"), shortClip = dir.filePath("short.mp4"),
                broken = dir.filePath("broken.mp4");
  const QStringList quadSource{
      "-f", "lavfi", "-i", "color=c=red:s=160x120:d=2:r=25",
      "-f", "lavfi", "-i", "color=c=0x00ff00:s=160x120:d=2:r=25",
      "-f", "lavfi", "-i", "color=c=blue:s=160x120:d=2:r=25",
      "-f", "lavfi", "-i", "color=c=white:s=160x120:d=2:r=25",
      "-f", "lavfi", "-i", "sine=d=2",
      "-filter_complex", "[0][1]hstack[t];[2][3]hstack[b];[t][b]vstack[v]",
      "-map", "[v]", "-map", "4"};
  if (!encode(quadSource + QStringList{"-c:v", "libx264", "-pix_fmt", "yuv420p",
                                       "-c:a", "aac", quad}) ||
      !encode({"-f", "lavfi", "-i", "testsrc2=s=640x360:r=25:d=4", "-f", "lavfi",
               "-i", "sine=d=4", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-g",
               "25", "-c:a", "aac", moving}) ||
      !encode({"-display_rotation", "90", "-i", quad, "-c", "copy", rotated}) ||
      !encode({"-f", "lavfi", "-i", "testsrc2=s=320x240:r=25:d=0.5", "-c:v",
               "libx264", "-pix_fmt", "yuv420p", shortClip})) {
    std::puts("SKIP: ffmpeg cannot write H.264 fixtures");
    return 77;
  }
  const bool haveHevc = decodes("video/x-h265") && encode(quadSource + QStringList{"-c:v", "libx265", "-pix_fmt",
                                                        "yuv420p10le", "-x265-params",
                                                        "log-level=error", "-c:a",
                                                        "aac", hevc});
  const bool haveVp9 = decodes("video/x-vp9, codec-alpha=(boolean)false") && encode(quadSource + QStringList{"-c:v", "libvpx-vp9", "-b:v",
                                                       "300k", "-c:a", "libopus", vp9});
  {
    QFile file(broken);
    check(file.open(QIODevice::WriteOnly) &&
              file.write(QByteArray("not a video\n").repeated(64)) > 0,
          "broken fixture");
  }

  // Colours and orientation against ffmpeg's own decode.
  colours(quad, "H.264", false);
  colours(quad, "H.264 BGRx", true);
  colours(rotated, "H.264 rotated 90°", false);
  if (haveHevc)
    colours(hevc, "HEVC 10-bit", false);
  if (haveVp9)
    colours(vp9, "VP9", false);
  // Fitted to the picture on screen (2× and 1.6× smaller): same colours, same
  // orientation, the proportions kept.
  colours(quad, "H.264 fitted into 160×160", false, 160, 160);
  colours(rotated, "H.264 rotated 90°, fitted into 200×200", false, 200, 200);
  colours(rotated, "H.264 rotated 90°, fitted into 150×777", false, 150, 777);
  if (haveHevc)
    colours(hevc, "HEVC 10-bit fitted into 160×160", false, 160, 160);
  // MP4 as phones write it (GStreamer 1.28 loses the HLG transfer of an MKV
  // on the way to NVDEC; software decoders read it from the stream).
#ifdef PRISM_HAVE_GSTREAMER
  if (haveVp9 && VideoPlayer::cudaConversion()) {
    // A software decoder on an NVIDIA machine: its frames are uploaded once
    // and converted with CUDA like NVDEC's.
    std::vector<std::pair<GstPluginFeature *, guint>> ranks;
    GList *all = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_DECODER,
                                                       GST_RANK_NONE);
    for (GList *l = all; l; l = l->next) {
      auto *feature = GST_PLUGIN_FEATURE(l->data);
      const QByteArray name = gst_plugin_feature_get_name(feature);
      if (name.startsWith("nv") || name.startsWith("vulkan") || name.startsWith("va")) {
        ranks.emplace_back(feature, gst_plugin_feature_get_rank(feature));
        gst_plugin_feature_set_rank(feature, GST_RANK_NONE);
      }
    }
    colours(vp9, "VP9 software decoder", false);
    colours(rotated, "H.264 rotated 90°, software decoder, fitted into 150×777", false,
            150, 777);
    for (const auto &[feature, rank] : ranks)
      gst_plugin_feature_set_rank(feature, rank);
    gst_plugin_feature_list_free(all);
  }
#endif
  const QString hlg = dir.filePath("hlg.mp4");
  if (haveHevc &&
      encode(quadSource + QStringList{"-c:v", "libx265", "-pix_fmt", "yuv420p10le",
                                      "-color_primaries", "bt2020", "-color_trc",
                                      "arib-std-b67", "-colorspace", "bt2020nc",
                                      "-x265-params",
                                      "log-level=error:colorprim=bt2020:"
                                      "transfer=arib-std-b67:colormatrix=bt2020nc",
                                      "-c:a", "aac", hlg})) {
    // HDR (HLG, as phones record): GTK gets the file's colour description
    // and maps it to the screen itself; red stays red.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    player.open(hlg, options);
    player.play();
    check(pump(15000, [&] { return watch.last || !watch.error.isEmpty(); }) &&
              watch.error.isEmpty(),
          "HLG: plays (" + watch.error + ")");
    if (watch.last) {
#if GTK_CHECK_VERSION(4, 16, 0)
      GdkCicpParams *cicp =
          gdk_color_state_create_cicp_params(gdk_texture_get_color_state(watch.last));
      check(cicp && gdk_cicp_params_get_transfer_function(cicp) == 18,
            QString("HLG: texture keeps the HLG transfer (got %1)")
                .arg(cicp ? int(gdk_cicp_params_get_transfer_function(cicp)) : -1));
      g_clear_object(&cicp);
#endif
      const int w = gdk_texture_get_width(watch.last), h = gdk_texture_get_height(watch.last);
      const auto got = rgb(watch.last);
      const size_t at = (size_t(h / 4) * w + w / 4) * 3; // the red quadrant
      check(got[at] > got[at + 1] + 80 && got[at] > got[at + 2] + 80,
            QString("HLG: red quadrant shown as %1,%2,%3")
                .arg(got[at]).arg(got[at + 1]).arg(got[at + 2]));
    }
  }
#ifdef PRISM_HAVE_GSTREAMER
  if (haveVp9) {
    // No decoder for the picture (sound alone would play): an error that
    // names the codec, not a silent black page.
    GList *all = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_DECODER,
                                                       GST_RANK_NONE);
    GstCaps *caps = gst_caps_from_string("video/x-vp9");
    GList *vp9Decoders = gst_element_factory_list_filter(all, caps, GST_PAD_SINK, FALSE);
    std::vector<std::pair<GstPluginFeature *, guint>> ranks;
    for (GList *l = vp9Decoders; l; l = l->next) {
      auto *feature = GST_PLUGIN_FEATURE(l->data);
      ranks.emplace_back(feature, gst_plugin_feature_get_rank(feature));
      gst_plugin_feature_set_rank(feature, GST_RANK_NONE);
    }
    {
      VideoPlayer player;
      Watch watch(player);
      VideoPlayer::Options options;
      options.silentAudio = true;
      player.open(vp9, options);
      player.play();
      check(pump(15000, [&] { return !watch.error.isEmpty(); }) &&
                watch.error.contains("VP9") && watch.frames == 0,
            "VP9 without a decoder: error naming the codec, got \"" + watch.error + "\"");
    }
    for (const auto &[feature, rank] : ranks)
      gst_plugin_feature_set_rank(feature, rank);
    gst_plugin_feature_list_free(vp9Decoders);
    gst_plugin_feature_list_free(all);
    gst_caps_unref(caps);
  }
#endif

  { // Seek while paused: the frame at the new time is shown.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    const gint64 started = g_get_monotonic_time();
    player.open(moving, options);
    player.play();
    check(pump(15000, [&] { return watch.prepared && watch.frames > 0; }),
          "moving: prepared with a frame");
    std::printf("first frame after %lld ms\n",
                (long long)(g_get_monotonic_time() - started) / 1000);
    check(player.durationUs() > 3800000 && player.durationUs() < 4300000,
          QString("moving: duration %1 µs").arg(player.durationUs()));
    check(player.seekable(), "moving: seekable");
    player.pause();
    pump(200);
    check(!player.playing(), "moving: paused");
    player.seek(2000000);
    check(pump(5000, [&] { return std::abs(watch.position - 2000000) <= 50000; }),
          QString("moving: paused seek shows 2.00 s, last frame at %1 µs")
              .arg(watch.position));
    player.setMuted(true);
    check(player.muted(), "moving: muted");
    player.play();
    check(pump(3000, [&] { return watch.position > 2300000; }),
          "moving: plays on after the seek");
  }
  { // Autoplay off (the default in the window): opened without play(), the
    // video waits on its first frame; a larger picture shows that frame again,
    // sharp, and play() starts it.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    player.setViewSize(320, 320);
    player.open(moving, options);
    check(pump(15000, [&] { return watch.prepared && watch.frames > 0; }),
          "no autoplay: prepared with the first frame");
    pump(500);
    const auto [fw, fh] = fitted(640, 360, 320, 320);
    check(!player.playing() && watch.frames <= 2 && watch.position <= 50000,
          QString("no autoplay: still on the first frame (%1 frames, at %2 µs)")
              .arg(watch.frames)
              .arg(watch.position));
    check(watch.last && gdk_texture_get_width(watch.last) == fw &&
              gdk_texture_get_height(watch.last) == fh,
          QString("no autoplay: first frame fitted to %1×%2").arg(fw).arg(fh));
    player.setViewSize(0, 0);
    check(pump(3000, [&] { return watch.last && gdk_texture_get_width(watch.last) == 640; }),
          "no autoplay: a larger picture shows the first frame at 640×360");
    check(!player.playing() && watch.position <= 50000,
          "no autoplay: still paused at the start");
    player.play();
    check(pump(3000, [&] { return watch.position > 500000; }),
          "no autoplay: play() starts it");
  }
  { // Quick clicks on the picture (or a held Space): play and pause many times
    // in a row, 0–60 ms apart, while the video opens, while it plays and at
    // its end (where play() seeks back to the start). The video never stops
    // with an error and plays normally afterwards.
    std::mt19937 random(11);
    VideoPlayer player;
    Watch watch(player);
    auto toggles = [&](int count) {
      for (int i = 0; i < count && watch.error.isEmpty(); ++i) {
        if (player.playing())
          player.pause();
        else
          player.play();
        pump(int(random() % 61));
      }
    };
    VideoPlayer::Options options;
    options.silentAudio = true;
    player.open(moving, options);
    toggles(15); // before the first frame
    check(pump(15000, [&] { return watch.prepared && watch.frames > 0; }) &&
              watch.error.isEmpty(),
          "quick toggles while opening: prepared, no error (" + watch.error + ")");
    toggles(60);
    check(watch.error.isEmpty(), "quick toggles while playing: no error (" + watch.error + ")");
    player.seek(3700000);
    player.play();
    check(pump(5000, [&] { return player.isEnded(); }), "quick toggles: played to the end");
    toggles(15);
    check(watch.error.isEmpty(), "quick toggles at the end: no error (" + watch.error + ")");
    player.pause();
    pump(300);
    const qint64 at = watch.position;
    pump(400);
    check(!player.playing() && watch.position == at,
          QString("quick toggles: paused stays paused (%1 → %2 µs)").arg(at).arg(watch.position));
    watch.frames = 0;
    player.play();
    check(pump(5000, [&] { return watch.frames > 5; }) && watch.error.isEmpty(),
          "quick toggles: plays normally afterwards");
  }
  { // The picture's size changes: the frames follow it, never larger than
    // the video itself, and a paused video shows its frame again, sharp, when
    // the picture grows. Many quick changes never stop the video.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    auto size = [&] {
      return watch.last ? QString("%1×%2")
                              .arg(gdk_texture_get_width(watch.last))
                              .arg(gdk_texture_get_height(watch.last))
                        : QString("none");
    };
    auto fits = [&](int bw, int bh) {
      const auto [w, h] = fitted(640, 360, bw, bh);
      return watch.last && std::abs(gdk_texture_get_width(watch.last) - w) <= 1 &&
             std::abs(gdk_texture_get_height(watch.last) - h) <= 1;
    };
    auto expect = [&](int bw, int bh) {
      const auto [w, h] = fitted(640, 360, bw, bh);
      return QString("%1×%2").arg(w).arg(h);
    };
    player.setViewSize(320, 320);
    player.open(moving, options);
    player.play();
    check(pump(15000, [&] { return fits(320, 320); }),
          "fit: 640×360 in 320×320 gives 320×180, got " + size());
    player.setViewSize(400, 100);
    check(pump(3000, [&] { return fits(400, 100); }),
          "fit: then in 400×100 gives " + expect(400, 100) + ", got " + size());
    player.setViewSize(5000, 5000);
    check(pump(3000, [&] { return fits(5000, 5000); }),
          "fit: never larger than the video (640×360), got " + size());
    player.setViewSize(160, 160); // 4×: the CUDA path stops at 2× (320×180)
    check(pump(3000, [&] { return fits(160, 160); }),
          "fit: in 160×160 gives " + expect(160, 160) + ", got " + size());
    const std::array<std::pair<int, int>, 6> boxes{
        {{1280, 720}, {333, 777}, {0, 0}, {201, 113}, {640, 360}, {97, 61}}};
    for (int i = 0; i < 24 && watch.error.isEmpty(); ++i) {
      const auto [bw, bh] = boxes[size_t(i) % boxes.size()];
      player.setViewSize(bw, bh);
      pump(230 + (i % 3) * 40);
      if (player.isEnded())
        player.seek(0);
    }
    check(watch.error.isEmpty(), "fit: 24 quick size changes, no error (" + watch.error + ")");
    player.setViewSize(320, 320);
    check(pump(3000, [&] { return fits(320, 320); }),
          "fit: smaller again, got " + size());
    player.pause();
    pump(300);
    const qint64 at = watch.position;
    player.setViewSize(0, 0);
    check(pump(3000, [&] { return size() == "640×360"; }),
          "fit: paused, the frame shown again at 640×360, got " + size());
    check(!player.playing() && std::abs(watch.position - at) <= 50000,
          QString("fit: still paused at the same frame (%1 → %2 µs)")
              .arg(at)
              .arg(watch.position));
  }
  { // At the end, a larger picture shows the last frame again, sharp; the
    // video stays at its end and play() starts it from the beginning.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    player.setViewSize(80, 80);
    player.open(shortClip, options);
    player.play();
    check(pump(10000, [&] { return watch.ended; }), "fit at the end: end reported");
    const auto [sw, sh] = fitted(320, 240, 80, 80);
    check(watch.last && gdk_texture_get_width(watch.last) == sw,
          QString("fit at the end: %1 px wide before").arg(sw));
    watch.ended = false;
    player.setViewSize(0, 0);
    check(pump(3000, [&] { return watch.last && gdk_texture_get_width(watch.last) == 320; }),
          "fit at the end: the last frame shown again at 320×240");
    pump(300);
    check(player.isEnded() && !player.playing() && !watch.ended,
          "fit at the end: still at the end, not played again");
    watch.frames = 0;
    player.play();
    check(pump(5000, [&] { return watch.frames > 3 && !player.isEnded(); }),
          "fit at the end: plays again from the beginning");
  }
  { // A file with fields (camcorders, TV) is deinterlaced on both paths: on
    // the CUDA path NVDEC's frames go through system memory for it.
    const QString fields = dir.filePath("interlaced.mp4");
    if (encode({"-f", "lavfi", "-i", "testsrc2=s=720x576:r=50:d=2", "-vf",
                "tinterlace=interleave_top,fieldorder=tff", "-flags", "+ildct+ilme",
                "-c:v", "libx264", "-pix_fmt", "yuv420p", fields})) {
      VideoPlayer player;
      Watch watch(player);
      VideoPlayer::Options options;
      options.silentAudio = true;
      options.interlaced = true; // as VideoSource::probe reports it
      player.open(fields, options);
      player.play();
      check(pump(15000, [&] { return watch.frames >= 4 || !watch.error.isEmpty(); }) &&
                watch.error.isEmpty(),
            "interlaced: plays (" + watch.error + ")");
      double worst = 0;
      for (int i = 0; i < 6 && watch.last; ++i) {
        worst = std::max(worst, comb(watch.last));
        pump(70);
      }
      std::printf("interlaced: %s, comb %.1f\n", player.pipelineInfo().toUtf8().constData(),
                  worst);
      check(watch.last && worst < 3.0,
            QString("interlaced: deinterlaced (comb %1, woven about 6)").arg(worst, 0, 'f', 1));
    }
  }
  { // Dragging the slider: hundreds of requests never hold the caller, few
    // of them reach the pipeline, and the last one is where it ends up.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    player.open(moving, options);
    check(pump(15000, [&] { return watch.prepared && watch.frames > 0; }),
          "drag: prepared");
    const auto before = VideoPlayer::seeksDone();
    const gint64 started = g_get_monotonic_time();
    for (int i = 0; i < 400; ++i)
      player.seek(i % 2 ? 3000000 : 500000 + i * 5000, false);
    player.seek(1500000);
    const gint64 took = g_get_monotonic_time() - started;
    check(player.positionUs() == 1500000 || VideoPlayer::seeksDone() > before,
          "drag: the position asked for is reported at once");
    check(took < 100000, QString("drag: 401 requests took %1 µs").arg(took));
    check(pump(8000, [&] { return std::abs(watch.position - 1500000) <= 50000; }),
          QString("drag: ends at 1.50 s, last frame at %1 µs").arg(watch.position));
    pump(300);
    const auto done = VideoPlayer::seeksDone() - before;
    check(done >= 1 && done < 100,
          QString("drag: 401 requests, %1 seeks").arg(done));
    std::printf("drag: 401 requests in %lld us, %llu seeks\n",
                (long long)took, (unsigned long long)done);
  }
  { // A disk that does not answer (a FIFO without a writer: open() waits for
    // ever). Opening, playing and closing still return at once.
    const QString stalled = dir.filePath("stalled.mp4");
    check(::mkfifo(QFile::encodeName(stalled).constData(), 0600) == 0,
          "stalled: FIFO created");
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    const gint64 started = g_get_monotonic_time();
    player.open(stalled, options);
    player.play();
    player.pause();
    pump(300);
    player.play();
    player.close();
    const gint64 took = g_get_monotonic_time() - started;
    check(took < 2000000, QString("stalled: held the caller for %1 µs").arg(took));
    // The disk answers again, with the end of the file: a writer that opens
    // and closes the FIFO. The pipeline left behind can stop now.
    bool stopped = false;
    for (int i = 0; i < 200 && !stopped; ++i) {
      const int writer = ::open(QFile::encodeName(stalled).constData(),
                                O_WRONLY | O_NONBLOCK | O_CLOEXEC);
      if (writer >= 0)
        ::close(writer);
      stopped = VideoPlayer::drain(50);
    }
    check(stopped, "stalled: stops once the disk answers");
  }
  { // The end is reported; play() starts again from the beginning.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    player.open(shortClip, options);
    player.play();
    check(pump(10000, [&] { return watch.ended; }), "short: end reported");
    check(player.isEnded() && !player.playing(), "short: not playing at the end");
    watch.frames = 0;
    player.play();
    check(pump(5000, [&] { return watch.frames > 3 && !player.isEnded(); }),
          "short: plays again after the end");
  }
  { // Not a video: an error, no crash, nothing left open.
    VideoPlayer player;
    Watch watch(player);
    VideoPlayer::Options options;
    options.silentAudio = true;
    player.open(broken, options);
    player.play();
    check(pump(10000, [&] { return !watch.error.isEmpty(); }),
          "broken: error reported");
    player.close();
    check(!player.isOpen(), "broken: closed");
  }
  check(VideoPlayer::drain(10000), "single videos stop within 10 s");
  pump(2000, [] { return VideoPlayer::livePipelines() == 0; });
  check(VideoPlayer::livePipelines() == 0,
        QString("single videos: %1 pipeline(s) left").arg(VideoPlayer::livePipelines()));

  // Fast switching, as when holding an arrow key over a folder of videos.
  const int cycles = qEnvironmentVariableIsSet("PRISM_VIDEO_CYCLES")
                         ? qEnvironmentVariableIntValue("PRISM_VIDEO_CYCLES")
                         : 24;
  QStringList files{moving, rotated, quad};
  if (haveHevc)
    files << hevc;
  if (haveVp9)
    files << vp9;
  VideoPlayer::Options options;
  options.silentAudio = qgetenv("PRISM_VIDEO_REAL_AUDIO") != "1";
  VideoPlayer player;
  player.setMuted(true);
  Watch watch(player);
  player.open(moving, options); // warm-up: plug-ins, CUDA, audio
  player.play();
  pump(1000, [&] { return watch.frames > 0; });
  player.close();
  VideoPlayer::drain(10000);
  pump(300);
  const auto before = threads();
  const int fdsBefore = descriptors();
  std::mt19937 random(7);
  std::uniform_int_distribution<int> dwell(0, 300);
  // Picture sizes, changed at random too: frames renegotiate their size
  // while files start and stop.
  const std::array<std::pair<int, int>, 5> boxes{
      {{0, 0}, {320, 180}, {1280, 720}, {200, 400}, {97, 61}}};
  std::uniform_int_distribution<int> anyBox(0, int(boxes.size()) - 1);
  int shown = 0, longDwells = 0;
  for (int i = 0; i < cycles; ++i) {
    watch.frames = 0;
    const auto [bw, bh] = boxes[size_t(anyBox(random))];
    player.setViewSize(bw, bh);
    player.open(files[i % files.size()], options);
    player.play();
    int ms = dwell(random);
    if (i % 8 == 7) { // long enough for a new size to take effect
      pump(100);
      const auto [nw, nh] = boxes[size_t(anyBox(random))];
      player.setViewSize(nw, nh);
      ms = 500;
    }
    pump(ms);
    if (ms >= 250) {
      ++longDwells;
      shown += watch.frames > 0;
    }
    player.close();
  }
  const bool drained = VideoPlayer::drain(20000);
  check(drained, QString("%1 cycles: every pipeline stopped within 20 s").arg(cycles));
  pump(500);
  const auto after = threads();
  check(VideoPlayer::livePipelines() == 0,
        QString("%1 cycles: %2 pipeline(s) left").arg(cycles).arg(VideoPlayer::livePipelines()));
  check(after.count("gstglcontext") == 0, "no OpenGL context thread");
  check(total(after) <= total(before) + 6,
        QString("%1 cycles: threads %2 → %3").arg(cycles).arg(total(before)).arg(total(after)));
  check(descriptors() <= fdsBefore + 2,
        QString("%1 cycles: descriptors %2 → %3").arg(cycles).arg(fdsBefore).arg(descriptors()));
  check(VideoPlayer::stuckPipelines() == 0, "no pipeline stuck while stopping");
  std::printf("%d cycles, threads %d → %d, descriptors %d → %d, frames in %d of %d\n",
              cycles, total(before), total(after), fdsBefore, descriptors(), shown,
              longDwells);
#ifdef PRISM_HAVE_GSTREAMER
  { // The card's driver fails: the processor goes on with the film.
    check(gst_element_register(nullptr, "prismbrokendec", 1000, broken_get_type()),
          "broken driver: registered");
    VideoPlayer::Options silent;
    silent.silentAudio = true;
    // Plays or pauses `moving`; returns how many times it met the driver.
    const auto film = [&](const char *what, int good, bool play, qint64 past) {
      goodFrames = good;
      const int before = brokenUses;
      VideoPlayer broken;
      int frames = 0, prepared = 0;
      qint64 position = -1;
      QString error;
      broken.frame = [&](GdkTexture *, qint64 us) {
        ++frames;
        position = us;
      };
      broken.prepared = [&] { ++prepared; };
      broken.failed = [&](const QString &text) { error = text; };
      broken.open(moving, silent);
      if (play)
        broken.play();
      const QString name = QString("broken driver, %1: ").arg(what);
      check(pump(15000, [&] {
              return !error.isEmpty() || (broken.isPrepared() && frames > 0 && position >= past &&
                                          !broken.pipelineInfo().contains("prismbroken"));
            }) && error.isEmpty(),
            name + "goes on (" + error + QString("; %1 µs)").arg(position));
      check(prepared == 1, name + QString("announced %1 times").arg(prepared));
      check(broken.playing() == play, name + "plays or stays paused as before");
      check(broken.durationUs() > 3800000 && broken.seekable(), name + "length and seeking");
      if (play) {
        broken.seek(3000000);
        check(pump(5000, [&] { return position >= 3000000; }) && error.isEmpty(),
              name + "seeks afterwards");
      }
      return brokenUses - before;
    };
    check(film("at once", 0, true, 300000) == 1, "broken driver: tried once per film");
    check(film("in the middle", 25, true, 1500000) == 1, "broken driver: once in the middle");
    check(film("paused", 0, false, 0) == 1, "broken driver: tried again after it had worked");
    check(film("again", 0, true, 300000) == 1, "broken driver: the second film in a row");
    check(film("given up", 0, true, 300000) == 0, "broken driver: later films do not wait for it");
    const bool stopped = VideoPlayer::drain(10000);
    // GStreamer's own threads let go of a stopped pipeline a moment later.
    pump(2000, [] { return VideoPlayer::livePipelines() == 0; });
    check(stopped && VideoPlayer::livePipelines() == 0 && VideoPlayer::stuckPipelines() == 0,
          QString("broken driver: nothing left (stopped %1, %2 alive, %3 stuck)")
              .arg(stopped)
              .arg(VideoPlayer::livePipelines())
              .arg(VideoPlayer::stuckPipelines()));
  }
#endif
  if (failures) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::puts("video player: all checks passed");
  return 0;
}

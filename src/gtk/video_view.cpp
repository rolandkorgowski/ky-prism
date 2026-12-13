#include "gtkbase.h"
#include "video_view.h"
#include "ui_text.h"
#include "video_source.h"
#include <QFileInfo>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QTimer>
#include <QtConcurrent>
#include <algorithm>

namespace {
struct Preflight {
  quint64 generation = 0;
  QString problem;
  VideoSource::Info info;
  bool probed = false;
};
} // namespace

struct VideoView::Impl {
  VideoView *q;
  GtkWindow *window;
  GtkWidget *root = nullptr, *video = nullptr, *notice = nullptr,
            *noticeText = nullptr, *external = nullptr;
  GtkEventController *click = nullptr;
  GtkMediaStream *stream = nullptr;
  QString path, error;
  quint64 generation = 0;
  // Short pause before the checks start: arrowing through a folder never
  // builds and tears down a pipeline per file.
  QTimer dwell;
  QThreadPool pool;
  QFutureWatcher<Preflight> watcher;
  VideoSource::Token cancel = std::make_shared<std::atomic_bool>(false);

  Impl(VideoView *owner, GtkWindow *parent) : q(owner), window(parent) {
    pool.setMaxThreadCount(1);
    dwell.setSingleShot(true);
    dwell.setInterval(150);
    QObject::connect(&dwell, &QTimer::timeout, [this] { check(); });
    QObject::connect(&watcher, &QFutureWatcher<Preflight>::finished,
                     [this] { checked(); });
  }
  ~Impl() {
    dwell.stop();
    cancel->store(true);
    watcher.disconnect();
    if (root) {
      release();
      // Nothing that calls back into this object outlives it: the click
      // handler and the button go; the bare page stays with the window.
      g_object_remove_weak_pointer(G_OBJECT(root),
                                   reinterpret_cast<gpointer *>(&root));
      gtk_widget_remove_controller(root, click);
      gtk_overlay_remove_overlay(GTK_OVERLAY(root), notice);
    } else if (stream) {
      g_signal_handlers_disconnect_by_data(stream, this);
      g_clear_object(&stream);
    }
    pool.waitForDone();
  }
  void say(const QString &text) {
    if (q->status)
      q->status(text);
  }
  void showNotice(const QString &text, bool offerExternal) {
    Ui::text(noticeText, text);
    gtk_widget_set_visible(external, offerExternal);
    gtk_widget_set_visible(notice, !text.isEmpty());
  }
  void release() {
    if (!stream)
      return;
    g_signal_handlers_disconnect_by_data(stream, this);
    gtk_media_stream_pause(stream);
    gtk_video_set_media_stream(GTK_VIDEO(video), nullptr);
    g_clear_object(&stream);
  }
  void check() {
    cancel->store(true);
    cancel = std::make_shared<std::atomic_bool>(false);
    const auto token = cancel;
    const auto file = path;
    const quint64 current = generation;
    watcher.setFuture(QtConcurrent::run(&pool, [file, token, current] {
      Preflight result;
      result.generation = current;
      result.problem = VideoSource::checkFile(file);
      if (!result.problem.isEmpty() || VideoSource::ffprobe().isEmpty())
        return result;
      try {
        result.info = VideoSource::probe(file, token);
        result.probed = true;
      } catch (const std::exception &e) {
        result.problem = QString::fromUtf8(e.what());
      }
      return result;
    }));
  }
  void checked() {
    const auto result = watcher.result();
    if (result.generation != generation || path.isEmpty())
      return;
    if (!result.problem.isEmpty()) {
      error = result.problem;
      showNotice(error, false);
      say(error);
      return;
    }
    describe(result);
    stream = gtk_media_file_new_for_filename(QFile::encodeName(path).constData());
    Gx::connect(
        stream, "notify::error",
        +[](GtkMediaStream *, GParamSpec *, gpointer data) {
          static_cast<Impl *>(data)->failed();
        },
        this);
    Gx::connect(
        stream, "notify::prepared",
        +[](GtkMediaStream *, GParamSpec *, gpointer data) {
          static_cast<Impl *>(data)->prepared();
        },
        this);
    gtk_video_set_media_stream(GTK_VIDEO(video), stream);
    showNotice({}, false);
  }
  void describe(const Preflight &result) {
    if (!q->metadata)
      return;
    const QFileInfo file(path);
    QStringList rows{file.fileName()};
    if (result.probed) {
      if (result.info.width > 0)
        rows << QString("Obraz: %1 × %2").arg(result.info.width).arg(
                    result.info.height);
      if (result.info.durationMs >= 0)
        rows << QString("Czas trwania: %1")
                    .arg(VideoSource::durationText(result.info.durationMs));
      if (!result.info.codec.isEmpty())
        rows << QString("Kodek: %1").arg(result.info.codec);
      if (!result.info.container.isEmpty())
        rows << QString("Kontener: %1").arg(result.info.container);
    }
    rows << QString("Rozmiar: %1 MiB").arg(file.size() / 1048576.0, 0, 'f', 1);
    q->metadata(rows.join('\n'));
  }
  void prepared() {
    if (!stream || !gtk_media_stream_is_prepared(stream))
      return;
    const gint64 duration = gtk_media_stream_get_duration(stream);
    say(duration > 0
            ? QString("Film • %1").arg(VideoSource::durationText(duration / 1000))
            : QString("Film"));
  }
  void failed() {
    if (!stream)
      return;
    const GError *problem = gtk_media_stream_get_error(stream);
    if (!problem)
      return;
    error = QString("Nie można odtworzyć filmu: %1")
                .arg(QString::fromUtf8(problem->message).left(300));
    release();
    showNotice(error, true);
    say(error);
  }
  void openElsewhere() {
    if (path.isEmpty())
      return;
    GFile *file = g_file_new_for_path(QFile::encodeName(path).constData());
    GtkFileLauncher *launcher = gtk_file_launcher_new(file);
    gtk_file_launcher_launch(
        launcher, window, nullptr,
        +[](GObject *source, GAsyncResult *result, gpointer) {
          gtk_file_launcher_launch_finish(GTK_FILE_LAUNCHER(source), result,
                                          nullptr);
        },
        nullptr);
    g_object_unref(launcher);
    g_object_unref(file);
  }
};

VideoView::VideoView(GtkWindow *window) : d(new Impl(this, window)) {
  d->root = gtk_overlay_new();
  gtk_widget_set_hexpand(d->root, TRUE);
  gtk_widget_set_vexpand(d->root, TRUE);
  gtk_widget_set_focusable(d->root, TRUE);
  Gx::addClass(d->root, "prism-video");
  d->video = gtk_video_new();
  gtk_video_set_autoplay(GTK_VIDEO(d->video), TRUE);
  gtk_video_set_loop(GTK_VIDEO(d->video), FALSE);
  gtk_overlay_set_child(GTK_OVERLAY(d->root), d->video);
  d->notice = Gx::vbox(10);
  Gx::addClass(d->notice, "prism-video-notice");
  gtk_widget_set_halign(d->notice, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(d->notice, GTK_ALIGN_CENTER);
  d->noticeText = Ui::label({}, "prism-dim");
  gtk_label_set_wrap(GTK_LABEL(d->noticeText), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(d->noticeText), 60);
  gtk_label_set_justify(GTK_LABEL(d->noticeText), GTK_JUSTIFY_CENTER);
  gtk_box_append(GTK_BOX(d->notice), d->noticeText);
  d->external = Ui::button({}, "Otwórz w innym programie", {},
                           [this] { d->openElsewhere(); });
  gtk_widget_set_halign(d->external, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(d->notice), d->external);
  gtk_widget_set_visible(d->notice, FALSE);
  gtk_overlay_add_overlay(GTK_OVERLAY(d->root), d->notice);
  // A click on the picture takes the keyboard (arrows, Space) like a photo.
  auto *click = gtk_gesture_click_new();
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click),
                                             GTK_PHASE_CAPTURE);
  Gx::on(click, "pressed", [this] { gtk_widget_grab_focus(d->root); });
  d->click = GTK_EVENT_CONTROLLER(click);
  gtk_widget_add_controller(d->root, d->click);
  // Destroyed with the window first (no explicit stop): forget the widgets.
  g_object_add_weak_pointer(G_OBJECT(d->root),
                            reinterpret_cast<gpointer *>(&d->root));
}
VideoView::~VideoView() = default;
GtkWidget *VideoView::widget() const { return d->root; }
GtkWidget *VideoView::focusWidget() const { return d->root; }
void VideoView::open(const QString &path) {
  stop();
  d->path = path;
  d->showNotice("Wczytywanie filmu…", false);
  d->dwell.start();
}
void VideoView::stop() {
  ++d->generation;
  d->dwell.stop();
  d->cancel->store(true);
  d->release();
  d->path.clear();
  d->error.clear();
  d->showNotice({}, false);
}
void VideoView::togglePlay() {
  if (!d->stream)
    return;
  if (gtk_media_stream_get_playing(d->stream))
    gtk_media_stream_pause(d->stream);
  else {
    if (gtk_media_stream_get_ended(d->stream))
      gtk_media_stream_seek(d->stream, 0);
    gtk_media_stream_play(d->stream);
  }
}
void VideoView::seekBy(double seconds) {
  if (!d->stream || !gtk_media_stream_is_seekable(d->stream))
    return;
  const gint64 duration = gtk_media_stream_get_duration(d->stream);
  gint64 target = gtk_media_stream_get_timestamp(d->stream) +
                  gint64(seconds * G_USEC_PER_SEC);
  target = std::max<gint64>(0, target);
  if (duration > 0)
    target = std::min(target, duration);
  gtk_media_stream_seek(d->stream, target);
}
void VideoView::toggleMute() {
  if (d->stream)
    gtk_media_stream_set_muted(d->stream,
                               !gtk_media_stream_get_muted(d->stream));
}
QString VideoView::path() const { return d->path; }
bool VideoView::playing() const {
  return d->stream && gtk_media_stream_get_playing(d->stream);
}
bool VideoView::loaded() const { return d->stream; }
QString VideoView::errorText() const { return d->error; }

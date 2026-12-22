#include "gtkbase.h"
#include "video_view.h"
#include "icons.h"
#include "ui_text.h"
#include "video_player.h"
#include "video_source.h"
#include <QFileInfo>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QTimer>
#include <QtConcurrent>
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
struct Preflight {
  quint64 generation = 0;
  QString problem;
  bool offerExternal = false;
  VideoSource::Info info;
  bool probed = false;
  qint64 bytes = 0;
};
} // namespace

struct VideoView::Impl {
  VideoView *q;
  GtkWindow *window;
  GtkWidget *root = nullptr, *picture = nullptr, *notice = nullptr,
            *noticeText = nullptr, *external = nullptr, *controls = nullptr,
            *playButton = nullptr, *muteButton = nullptr, *timeLabel = nullptr,
            *slider = nullptr, *autoplayBox = nullptr;
  GtkEventController *click = nullptr, *pictureClick = nullptr;
  bool autoplay = false, syncing = false;
  // A press on the picture that is still a click: the first press of a
  // series, not cancelled, never moved beyond the drag threshold.
  bool tapArmed = false;
  double tapX = 0, tapY = 0;
  VideoPlayer player;
  QString path, error;
  quint64 generation = 0;
  gint64 draggedAt = 0; // the slider follows playback again 400 ms later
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
    player.frame = [this](GdkTexture *frame, qint64) {
      if (root)
        gtk_picture_set_paintable(GTK_PICTURE(picture), GDK_PAINTABLE(frame));
    };
    player.prepared = [this] { prepared(); };
    player.progress = [this] { showProgress(); };
    player.ended = [this] { showProgress(); };
    player.failed = [this](const QString &text) { failed(text); };
  }
  ~Impl() {
    dwell.stop();
    cancel->store(true);
    watcher.disconnect();
    player.frame = {};
    player.prepared = player.progress = player.ended = {};
    player.failed = {};
    player.close();
    if (root) {
      // Nothing that calls back into this object outlives it: the click
      // handler, the button and the controls go; the bare page stays with
      // the window.
      g_object_remove_weak_pointer(G_OBJECT(root),
                                   reinterpret_cast<gpointer *>(&root));
      gtk_widget_remove_controller(root, click);
      gtk_widget_remove_controller(picture, pictureClick);
      gtk_overlay_remove_overlay(GTK_OVERLAY(root), notice);
      gtk_overlay_remove_overlay(GTK_OVERLAY(root), controls);
      gtk_picture_set_paintable(GTK_PICTURE(picture), nullptr);
    }
    pool.waitForDone();
  }
  // GTK's own measure of a click: less than gtk-dnd-drag-threshold from the
  // press on both axes.
  bool nearTap(double x, double y) const {
    int threshold = 8;
    if (picture)
      g_object_get(gtk_widget_get_settings(picture), "gtk-dnd-drag-threshold",
                   &threshold, nullptr);
    return std::abs(x - tapX) < threshold && std::abs(y - tapY) < threshold;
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
    player.close();
    if (root) {
      gtk_picture_set_paintable(GTK_PICTURE(picture), nullptr);
      gtk_widget_set_visible(controls, FALSE);
    }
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
      if (!result.problem.isEmpty())
        return result;
      result.bytes = QFileInfo(file).size();
      // The first call starts GStreamer, which may scan its plug-ins for a
      // few seconds after an update: never on the main thread.
      if (!VideoPlayer::available()) {
        result.problem = VideoPlayer::unavailableReason();
        result.offerExternal = true;
        return result;
      }
      if (VideoSource::ffprobe().isEmpty())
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
      showNotice(error, result.offerExternal);
      say(error);
      return;
    }
    describe(result);
    fitToScreen();
    VideoPlayer::Options options;
    options.interlaced = result.info.interlaced;
    if (!player.open(path, options)) {
      error = VideoPlayer::available()
                  ? QString("Nie można otworzyć pliku.")
                  : VideoPlayer::unavailableReason();
      showNotice(error, true);
      say(error);
      return;
    }
    // Without autoplay the paused pipeline shows the first frame.
    if (autoplay)
      player.play();
    showNotice({}, false);
    showControls();
  }
  void describe(const Preflight &result) {
    if (!q->metadata)
      return;
    QStringList rows{QFileInfo(path).fileName()};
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
    rows << QString("Rozmiar: %1 MiB").arg(result.bytes / 1048576.0, 0, 'f', 1);
    q->metadata(rows.join('\n'));
  }
  void prepared() {
    const qint64 duration = player.durationUs();
    const QString text =
        duration > 0
            ? QString("Film • %1").arg(VideoSource::durationText(duration / 1000))
            : QString("Film");
    say(text);
    showControls();
  }
  void failed(const QString &problem) {
    error = QString("Nie można odtworzyć filmu: %1").arg(problem.left(300));
    release();
    showNotice(error, true);
    say(error);
  }
  void showControls() {
    if (!root)
      return;
    gtk_widget_set_visible(controls, player.isOpen());
    showProgress();
  }
  // Frames no larger than the picture on screen (device pixels; fractional
  // scaling counted): the player scales them down on the GPU.
  void fitToScreen() {
    if (!root)
      return;
    const int width = gtk_widget_get_width(picture),
              height = gtk_widget_get_height(picture);
    if (width <= 0 || height <= 0)
      return; // not laid out (another page): keep the last size
    double scale = gtk_widget_get_scale_factor(picture);
#if GTK_CHECK_VERSION(4, 12, 0)
    if (GtkNative *native = gtk_widget_get_native(picture))
      if (GdkSurface *surface = gtk_native_get_surface(native))
        scale = gdk_surface_get_scale(surface);
#endif
    player.setViewSize(int(std::ceil(width * scale)), int(std::ceil(height * scale)));
  }
  void showProgress() {
    if (!root || !player.isOpen())
      return;
    fitToScreen(); // every 100 ms while a video is open
    Icons::rename(Ui::buttonIcon(playButton),
                  player.playing() ? "pause" : "play");
    Icons::rename(Ui::buttonIcon(muteButton),
                  player.muted() ? "muted" : "volume");
    const qint64 duration = player.durationUs();
    qint64 position = std::max<qint64>(0, player.positionUs());
    if (duration > 0)
      position = std::min(position, duration);
    QString shown = VideoSource::durationText(position / 1000);
    if (duration > 0)
      shown += " / " + VideoSource::durationText(duration / 1000);
    Ui::literal(timeLabel, shown);
    gtk_widget_set_sensitive(slider, duration > 0 && player.seekable());
    if (duration > 0 && g_get_monotonic_time() - draggedAt > 400000) {
      gtk_range_set_range(GTK_RANGE(slider), 0, double(duration) / 1e6);
      gtk_range_set_value(GTK_RANGE(slider), double(position) / 1e6);
    }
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
  d->picture = gtk_picture_new();
  gtk_picture_set_content_fit(GTK_PICTURE(d->picture), GTK_CONTENT_FIT_CONTAIN);
  gtk_picture_set_can_shrink(GTK_PICTURE(d->picture), TRUE);
  gtk_widget_set_hexpand(d->picture, TRUE);
  gtk_widget_set_vexpand(d->picture, TRUE);
  gtk_overlay_set_child(GTK_OVERLAY(d->root), d->picture);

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

  // The bar under the picture. Nothing in it takes the keyboard: arrows keep
  // switching files and Space keeps playing, as on the photo page.
  d->controls = Gx::hbox(8);
  Gx::addClass(d->controls, "prism-video-controls");
  gtk_widget_set_valign(d->controls, GTK_ALIGN_END);
  gtk_widget_set_margin_start(d->controls, 18);
  gtk_widget_set_margin_end(d->controls, 18);
  gtk_widget_set_margin_bottom(d->controls, 14);
  d->playButton = Ui::button("pause", {}, "Odtwarzaj / pauza • Spacja",
                             [this] { togglePlay(); });
  d->timeLabel = Ui::label({}, "prism-video-time");
  d->slider = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 1);
  gtk_scale_set_draw_value(GTK_SCALE(d->slider), FALSE);
  gtk_widget_set_hexpand(d->slider, TRUE);
  gtk_widget_set_valign(d->slider, GTK_ALIGN_CENTER);
  Ui::accessible(d->slider, "Pozycja w filmie");
  Gx::connect(
      d->slider, "change-value",
      +[](GtkRange *, GtkScrollType, double value, gpointer data) -> gboolean {
        auto *impl = static_cast<Impl *>(data);
        impl->draggedAt = g_get_monotonic_time();
        impl->player.seek(qint64(value * 1e6), false);
        return FALSE;
      },
      d.get());
  d->muteButton = Ui::button("volume", {}, "Wycisz / włącz dźwięk • M",
                             [this] { toggleMute(); });
  // Off by default; the window loads and saves the choice.
  d->autoplayBox = gtk_check_button_new();
  gtk_check_button_set_child(GTK_CHECK_BUTTON(d->autoplayBox),
                             Ui::label("Autoodtwarzanie"));
  Ui::tip(d->autoplayBox, "Następny otwarty film zacznie się sam");
  Gx::on(d->autoplayBox, "toggled", [this] {
    if (d->syncing)
      return;
    d->autoplay = gtk_check_button_get_active(GTK_CHECK_BUTTON(d->autoplayBox));
    if (autoplayChanged)
      autoplayChanged(d->autoplay);
  });
  for (auto *widget :
       {d->playButton, d->slider, d->muteButton, d->autoplayBox}) {
    gtk_widget_set_focusable(widget, FALSE);
    gtk_widget_set_focus_on_click(widget, FALSE);
  }
  gtk_box_append(GTK_BOX(d->controls), d->playButton);
  gtk_box_append(GTK_BOX(d->controls), d->timeLabel);
  gtk_box_append(GTK_BOX(d->controls), d->slider);
  gtk_box_append(GTK_BOX(d->controls), d->muteButton);
  gtk_box_append(GTK_BOX(d->controls), d->autoplayBox);
  gtk_widget_set_visible(d->controls, FALSE);
  gtk_overlay_add_overlay(GTK_OVERLAY(d->root), d->controls);

  // A click on the picture takes the keyboard (arrows, Space) like a photo.
  auto *click = gtk_gesture_click_new();
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click),
                                             GTK_PHASE_CAPTURE);
  Gx::on(click, "pressed", [this] { gtk_widget_grab_focus(d->root); });
  d->click = GTK_EVENT_CONTROLLER(click);
  gtk_widget_add_controller(d->root, d->click);
  // A click on the picture itself (not on the bar or the notice, which are
  // not inside it) plays or pauses, like Space. Decided on release: the first
  // press of a series, released near where it went down. A drag, a cancelled
  // press or the second press of a double click does nothing, so a double
  // click toggles once. GTK's "stopped" is not used: it also comes
  // gtk-double-click-time after the press while the button is still held,
  // and a slow click must still count.
  auto *tap = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(tap), GDK_BUTTON_PRIMARY);
  Gx::connect(
      tap, "pressed",
      +[](GtkGestureClick *, int presses, double x, double y, gpointer data) {
        auto *impl = static_cast<Impl *>(data);
        impl->tapArmed = presses == 1;
        impl->tapX = x;
        impl->tapY = y;
      },
      d.get());
  Gx::connect(
      tap, "update",
      +[](GtkGesture *gesture, GdkEventSequence *sequence, gpointer data) {
        auto *impl = static_cast<Impl *>(data);
        double x = 0, y = 0;
        if (impl->tapArmed && gtk_gesture_get_point(gesture, sequence, &x, &y) &&
            !impl->nearTap(x, y))
          impl->tapArmed = false; // a drag, even if it comes back
      },
      d.get());
  Gx::connect(
      tap, "cancel",
      +[](GtkGesture *, GdkEventSequence *, gpointer data) {
        static_cast<Impl *>(data)->tapArmed = false;
      },
      d.get());
  Gx::connect(
      tap, "released",
      +[](GtkGestureClick *, int, double x, double y, gpointer data) {
        auto *impl = static_cast<Impl *>(data);
        const bool click = std::exchange(impl->tapArmed, false) && impl->nearTap(x, y);
        if (click)
          impl->q->togglePlay();
      },
      d.get());
  d->pictureClick = GTK_EVENT_CONTROLLER(tap);
  gtk_widget_add_controller(d->picture, d->pictureClick);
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
  if (d->root)
    d->showNotice({}, false);
}
void VideoView::togglePlay() {
  if (!d->player.isOpen())
    return;
  if (d->player.playing())
    d->player.pause();
  else
    d->player.play(); // from the start again after the end
  d->showProgress();
}
void VideoView::seekBy(double seconds) {
  if (!d->player.isOpen() || !d->player.seekable())
    return;
  d->player.seek(std::max<qint64>(0, d->player.positionUs()) +
                 qint64(seconds * 1e6));
  d->showProgress();
}
void VideoView::toggleMute() {
  d->player.setMuted(!d->player.muted());
  d->showProgress();
}
void VideoView::setAutoplay(bool enabled) {
  d->autoplay = enabled;
  if (!d->root)
    return;
  d->syncing = true;
  gtk_check_button_set_active(GTK_CHECK_BUTTON(d->autoplayBox), enabled);
  d->syncing = false;
}
bool VideoView::autoplay() const { return d->autoplay; }
QString VideoView::path() const { return d->path; }
bool VideoView::playing() const { return d->player.playing(); }
bool VideoView::loaded() const { return d->player.isOpen(); }
QString VideoView::errorText() const { return d->error; }

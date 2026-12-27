// GTK front-end behaviour test. Drives the real window through its named
// actions on the session's display; exits 77 (skip) when no display exists.
//   prism-gtk-test                    assertions only
//   prism-gtk-test --screenshots DIR  additionally renders PNGs for review
//   prism-gtk-test --turning          only the turning of photos; with
//                    PRISM_GTK_GL=0 also without OpenGL
//   prism-gtk-test --readme-shot PHOTOS OUT.png  main window for the README
//   prism-gtk-test --stress ROUNDS  memory growth and main-loop stalls while
//                    copying a 24 Mpx photo to the clipboard and exporting it
//   prism-gtk-test --xdotool-drag   real pointer drags from the library on an
//                    X11 display, driven by xdotool. It moves the display's
//                    pointer, so it is not part of ctest: run it only on a
//                    throwaway display (Xvfb in a test machine).
#include "gtkbase.h"
#include "dialogs.h"
#include "duplicates.h"
#include "document.h"
#include "language.h"
#include "library_pane.h"
#include "nvjpeg_backend.h"
#include "photo_view.h"
#include "print_layout.h"
#include "server.h"
#include "settings.h"
#include "stall_fixture.h"
#include "theme.h"
#include "usb_entries.h"
#include "video_player.h"
#include "video_source.h"
#include "video_view.h"
#include "window.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLibraryInfo>
#include <QLocale>
#include <QProcess>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QVersionNumber>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <dirent.h>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#include <dlfcn.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <vips/vips8>
#include <zlib.h>

namespace {
// A folder on a disk that does not answer: opening it waits for the end.
struct StuckFolder {
  std::mutex mutex;
  std::condition_variable changed;
  QByteArray path;
  int waiting = 0;
  void set(const QString &folder) {
    std::lock_guard lock(mutex);
    path = QFile::encodeName(folder);
    changed.notify_all();
  }
  int count() {
    std::lock_guard lock(mutex);
    return waiting;
  }
  void pass(const char *name) {
    std::unique_lock lock(mutex);
    if (path.isEmpty() || path != QByteArrayView(name))
      return;
    ++waiting;
    changed.wait(lock, [this] { return path.isEmpty(); });
    --waiting;
  }
};
StuckFolder &stuckFolder() {
  static auto *value = new StuckFolder; // other threads may outlive main()
  return *value;
}
} // namespace
// Qt lists folders with this one instead of the C library's.
extern "C" __attribute__((visibility("default"))) DIR *opendir(const char *name) {
  static const auto real =
      reinterpret_cast<DIR *(*)(const char *)>(dlsym(RTLD_NEXT, "opendir"));
  stuckFolder().pass(name);
  return real(name);
}

namespace {
QString shots;
void check(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
// A window that nobody can see (covered, another workspace) gets no frames from
// the desktop, so whatever ends with a frame does not end. Somebody uses this
// computer: that time does not count, three minutes in the whole test at most.
bool outOfSight() {
  GList *all = gtk_window_list_toplevels();
  bool hidden = false;
  for (GList *l = all; l && !hidden; l = l->next) {
    auto *surface = gtk_widget_get_mapped(GTK_WIDGET(l->data))
                        ? gtk_native_get_surface(GTK_NATIVE(l->data))
                        : nullptr;
    hidden = surface && GDK_IS_TOPLEVEL(surface) &&
             (gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) &
              GDK_TOPLEVEL_STATE_SUSPENDED);
  }
  g_list_free(all);
  return hidden;
}
qint64 unseenLeft = 180000;
// Runs the main loop until `done` or until `milliseconds` of time in sight.
// Returns the time out of sight.
qint64 run(int milliseconds, const std::function<bool()> &done = {}) {
  QElapsedTimer timer;
  timer.start();
  qint64 unseen = 0, last = 0;
  while (!(done && done()) && timer.elapsed() - unseen < milliseconds) {
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
    g_usleep(2000);
    const qint64 now = timer.elapsed(), step = now - last;
    last = now;
    if (unseenLeft > 0 && outOfSight()) {
      if (!unseen)
        std::cout << "gtk ui: the test window is out of sight, waiting"
                  << std::endl;
      unseen += step;
      unseenLeft -= step;
    }
  }
  return unseen;
}
void pump(int milliseconds) { run(milliseconds); }
void waitFor(const std::function<bool()> &done, const char *what,
             int timeout = 15000) {
  const qint64 unseen = run(timeout, done);
  if (!done())
    throw std::runtime_error(
        std::string("timeout: ") + what +
        (unseen || outOfSight() ? " (the test window was out of sight)" : ""));
}
// Composite a widget exactly as GTK draws it and return the pixels.
QImage render(GtkWidget *widget) {
  const int w = gtk_widget_get_width(widget), h = gtk_widget_get_height(widget);
  auto *native = gtk_widget_get_native(widget);
  if (w <= 0 || h <= 0 || !native)
    return {};
  g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new(widget);
  GtkSnapshot *snapshot = gtk_snapshot_new();
  gdk_paintable_snapshot(paintable, snapshot, w, h);
  GskRenderNode *node = gtk_snapshot_free_to_node(snapshot);
  if (!node)
    return {};
  graphene_rect_t bounds = Gx::rect(0, 0, float(w), float(h));
  g_autoptr(GdkTexture) texture =
      gsk_renderer_render_texture(gtk_native_get_renderer(native), node, &bounds);
  gsk_render_node_unref(node);
  QImage image(gdk_texture_get_width(texture), gdk_texture_get_height(texture),
               QImage::Format_ARGB32_Premultiplied);
  gdk_texture_download(texture, image.bits(), gsize(image.bytesPerLine()));
  return image;
}
void shot(GtkWidget *widget, const QString &name) {
  if (shots.isEmpty())
    return;
  pump(250);
  const auto image = render(widget);
  if (!image.isNull())
    image.save(shots + "/" + name + ".png");
}
GtkWidget *content(GtkWindow *window) { return gtk_window_get_child(window); }
GtkWidget *findType(GtkWidget *root, GType type) {
  if (G_TYPE_CHECK_INSTANCE_TYPE(root, type))
    return root;
  for (auto *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child))
    if (auto *found = findType(child, type))
      return found;
  return nullptr;
}
// Newest visible dialog window other than `main`.
GtkWindow *dialogOf(GtkWindow *main) {
  GtkWindow *found = nullptr;
  GList *all = gtk_window_list_toplevels();
  for (GList *l = all; l; l = l->next) {
    auto *w = GTK_WINDOW(l->data);
    if (w != main && gtk_widget_get_visible(GTK_WIDGET(w)) &&
        gtk_widget_has_css_class(GTK_WIDGET(w), "prism-dialog"))
      found = w;
  }
  g_list_free(all);
  return found;
}
void closeDialog(GtkWindow *dialog) {
  if (dialog)
    gtk_window_close(dialog);
  pump(120);
}
// Clicks the button whose caption is `caption` inside `area`.
bool pressIn(GtkWidget *area, const QString &caption) {
  std::function<GtkWidget *(GtkWidget *)> find = [&](GtkWidget *w) -> GtkWidget * {
    if (GTK_IS_BUTTON(w))
      if (auto *label = findType(w, GTK_TYPE_LABEL);
          label && QString::fromUtf8(gtk_label_get_text(GTK_LABEL(label))) == caption)
        return w;
    for (auto *c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c))
      if (auto *found = find(c))
        return found;
    return nullptr;
  };
  auto *button = area ? find(area) : nullptr;
  if (button)
    g_signal_emit_by_name(button, "clicked");
  pump(150);
  return button;
}
// A key as the widget's own key controller gets it from the keyboard.
bool typeKey(GtkWidget *widget, guint key, GdkModifierType modifiers = {}) {
  GListModel *all = gtk_widget_observe_controllers(widget);
  gboolean handled = FALSE;
  for (guint i = 0; i < g_list_model_get_n_items(all) && !handled; ++i) {
    auto *controller = g_list_model_get_item(all, i);
    if (GTK_IS_EVENT_CONTROLLER_KEY(controller))
      g_signal_emit_by_name(controller, "key-pressed", key, 0u, modifiers,
                            &handled);
    g_object_unref(controller);
  }
  g_object_unref(all);
  pump(60);
  return handled;
}
// The innermost widgets with the style class, in the order on screen.
void withClass(GtkWidget *root, const char *name, QList<GtkWidget *> &found) {
  if (gtk_widget_has_css_class(root, name) && gtk_widget_get_mapped(root))
    found.append(root);
  for (auto *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child))
    withClass(child, name, found);
}
// A size as the window writes it, worked out here once more.
QString sized(qint64 bytes) {
  if (bytes < 1024)
    return QString::number(bytes) + " B";
  if (bytes < 1024 * 1024)
    return QString::number(double(bytes) / 1024, 'f', bytes < 10240 ? 1 : 0) +
           " KiB";
  return QString::number(double(bytes) / 1048576, 'f', 1) + " MiB";
}
// Clicks the dialog button whose caption is `caption`.
bool press(GtkWindow *dialog, const QString &caption) {
  return pressIn(dialog ? GTK_WIDGET(dialog) : nullptr, caption);
}
GtkEventController *controllerOf(GtkWidget *widget, GType type) {
  GListModel *list = gtk_widget_observe_controllers(widget);
  GtkEventController *found = nullptr;
  for (guint i = 0; i < g_list_model_get_n_items(list) && !found; ++i) {
    auto *controller = GTK_EVENT_CONTROLLER(g_list_model_get_item(list, i));
    if (G_TYPE_CHECK_INSTANCE_TYPE(controller, type))
      found = controller;
    g_object_unref(controller);
  }
  g_object_unref(list);
  return found;
}
// The click gesture of `widget` that listens to mouse button `button` only.
GtkGesture *buttonGesture(GtkWidget *widget, guint button) {
  GListModel *list = gtk_widget_observe_controllers(widget);
  GtkGesture *found = nullptr;
  for (guint i = 0; i < g_list_model_get_n_items(list) && !found; ++i) {
    auto *controller = GTK_EVENT_CONTROLLER(g_list_model_get_item(list, i));
    if (GTK_IS_GESTURE_CLICK(controller) &&
        gtk_gesture_single_get_button(GTK_GESTURE_SINGLE(controller)) == button)
      found = GTK_GESTURE(controller);
    g_object_unref(controller);
  }
  g_object_unref(list);
  return found;
}
QStringList filesOf(GdkContentProvider *provider) {
  QStringList paths;
  GValue value = G_VALUE_INIT;
  g_value_init(&value, GDK_TYPE_FILE_LIST);
  if (provider && gdk_content_provider_get_value(provider, &value, nullptr)) {
    GSList *files =
        gdk_file_list_get_files(static_cast<GdkFileList *>(g_value_get_boxed(&value)));
    for (auto *l = files; l; l = l->next) {
      g_autofree char *path = g_file_get_path(G_FILE(l->data));
      if (path)
        paths << QFile::decodeName(path);
    }
    g_slist_free(files);
  }
  g_value_unset(&value);
  return paths;
}
// Centre of the library row/thumbnail of `path`, in the window content's
// coordinates (the drop target's).
bool dropPoint(PrismWindow &window, const QString &path, double *x, double *y) {
  double vx = 0, vy = 0;
  if (!window.library()->pointOf(path, &vx, &vy))
    return false;
  graphene_point_t in = Gx::point(float(vx), float(vy)), out;
  if (!gtk_widget_compute_point(window.library()->focusWidget(),
                                content(window.window()), &in, &out))
    return false;
  *x = out.x;
  *y = out.y;
  return true;
}
QByteArray bytesOf(const QString &path) {
  QFile file(path);
  return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
ino_t inodeOf(const QString &path) {
  struct stat s{};
  return lstat(QFile::encodeName(path).constData(), &s) ? 0 : s.st_ino;
}
// Every label of a dialog, one per line.
QString textOf(GtkWidget *widget) {
  QString out;
  if (GTK_IS_LABEL(widget))
    out += QString::fromUtf8(gtk_label_get_text(GTK_LABEL(widget))) + "\n";
  for (auto *c = gtk_widget_get_first_child(widget); c; c = gtk_widget_get_next_sibling(c))
    out += textOf(c);
  return out;
}
// The unmodified `key` shortcut that `widget` itself handles: activated when
// `activate`, otherwise only looked for.
bool keyShortcut(GtkWidget *widget, guint key, bool activate) {
  GListModel *controllers = gtk_widget_observe_controllers(widget);
  bool found = false;
  for (guint i = 0; i < g_list_model_get_n_items(controllers) && !found; ++i) {
    auto *controller = g_list_model_get_item(controllers, i);
    if (GTK_IS_SHORTCUT_CONTROLLER(controller)) {
      auto *shortcuts = G_LIST_MODEL(controller);
      for (guint j = 0; j < g_list_model_get_n_items(shortcuts) && !found; ++j) {
        auto *shortcut = GTK_SHORTCUT(g_list_model_get_item(shortcuts, j));
        auto *trigger = gtk_shortcut_get_trigger(shortcut);
        if (GTK_IS_KEYVAL_TRIGGER(trigger) &&
            gtk_keyval_trigger_get_keyval(GTK_KEYVAL_TRIGGER(trigger)) == key &&
            gtk_keyval_trigger_get_modifiers(GTK_KEYVAL_TRIGGER(trigger)) == 0)
          found = !activate ||
                  gtk_shortcut_action_activate(gtk_shortcut_get_action(shortcut),
                                               GTK_SHORTCUT_ACTION_EXCLUSIVE,
                                               widget, nullptr);
        g_object_unref(shortcut);
      }
    }
    g_object_unref(controller);
  }
  g_object_unref(controllers);
  return found;
}
// What GTK runs when `key` (with `modifiers`) reaches `widget` unhandled:
// its own bindings, class ones included, with their arguments.
bool boundKey(GtkWidget *widget, guint key,
              GdkModifierType modifiers = GdkModifierType(0)) {
  std::function<bool(GtkShortcutTrigger *)> matches = [&](GtkShortcutTrigger *t) {
    if (GTK_IS_ALTERNATIVE_TRIGGER(t))
      return matches(gtk_alternative_trigger_get_first(GTK_ALTERNATIVE_TRIGGER(t))) ||
             matches(gtk_alternative_trigger_get_second(GTK_ALTERNATIVE_TRIGGER(t)));
    return GTK_IS_KEYVAL_TRIGGER(t) &&
           gtk_keyval_trigger_get_keyval(GTK_KEYVAL_TRIGGER(t)) == key &&
           gtk_keyval_trigger_get_modifiers(GTK_KEYVAL_TRIGGER(t)) == modifiers;
  };
  GListModel *controllers = gtk_widget_observe_controllers(widget);
  bool found = false;
  for (guint i = 0; i < g_list_model_get_n_items(controllers) && !found; ++i) {
    auto *controller = g_list_model_get_item(controllers, i);
    if (GTK_IS_SHORTCUT_CONTROLLER(controller)) {
      auto *shortcuts = G_LIST_MODEL(controller);
      for (guint j = 0; j < g_list_model_get_n_items(shortcuts) && !found; ++j) {
        auto *shortcut = GTK_SHORTCUT(g_list_model_get_item(shortcuts, j));
        if (matches(gtk_shortcut_get_trigger(shortcut)))
          found = gtk_shortcut_action_activate(gtk_shortcut_get_action(shortcut),
                                               GTK_SHORTCUT_ACTION_EXCLUSIVE,
                                               widget,
                                               gtk_shortcut_get_arguments(shortcut));
        g_object_unref(shortcut);
      }
    }
    g_object_unref(controller);
  }
  g_object_unref(controllers);
  pump(30);
  return found;
}
// The window's own binding for `key`: arrows and Tab emit "move-focus".
bool windowKey(GtkWindow *window, guint key,
               GdkModifierType modifiers = GdkModifierType(0)) {
  return boundKey(GTK_WIDGET(window), key, modifiers);
}
// The visible "Załaduj zdjęcie" button of the welcome page.
GtkWidget *welcomeButtonOf(GtkWidget *root) {
  if (GTK_IS_BUTTON(root) && gtk_widget_has_css_class(root, "suggested") &&
      gtk_widget_is_visible(root))
    return root;
  for (auto *c = gtk_widget_get_first_child(root); c; c = gtk_widget_get_next_sibling(c))
    if (auto *found = welcomeButtonOf(c))
      return found;
  return nullptr;
}
// The list or grid inside a library view (the column view holds a list).
GtkWidget *listBaseOf(GtkWidget *view) {
  return GTK_IS_LIST_BASE(view) ? view : findType(view, GTK_TYPE_LIST_BASE);
}
// The keyboard sits on an entry (a row or a thumbnail) of `view`, not on the
// view itself.
bool focusOnEntry(GtkWindow *window, GtkWidget *view) {
  auto *focus = gtk_window_get_focus(window);
  return focus && view && gtk_widget_is_ancestor(focus, view) &&
         !GTK_IS_LIST_BASE(focus) && !GTK_IS_COLUMN_VIEW(focus);
}
// The button of `area` whose tooltip starts with `tip`.
GtkWidget *buttonWithTip(GtkWidget *area, const QString &tip) {
  if (GTK_IS_BUTTON(area) || GTK_IS_MENU_BUTTON(area)) {
    const char *text = gtk_widget_get_tooltip_text(area);
    if (text && QString::fromUtf8(text).startsWith(tip))
      return area;
  }
  for (auto *c = gtk_widget_get_first_child(area); c; c = gtk_widget_get_next_sibling(c))
    if (auto *found = buttonWithTip(c, tip))
      return found;
  return nullptr;
}
// Whether the keyboard focus of `window` is `area` or inside it.
bool focusIn(GtkWindow *window, GtkWidget *area) {
  auto *focus = gtk_window_get_focus(window);
  return focus && area && (focus == area || gtk_widget_is_ancestor(focus, area));
}
// The right-button click gesture of a library view.
GtkGesture *secondaryClick(GtkWidget *view) {
  GListModel *controllers = gtk_widget_observe_controllers(view);
  GtkGesture *found = nullptr;
  for (guint i = 0; i < g_list_model_get_n_items(controllers) && !found; ++i) {
    auto *controller = g_list_model_get_item(controllers, i);
    if (GTK_IS_GESTURE_CLICK(controller) &&
        gtk_gesture_single_get_button(GTK_GESTURE_SINGLE(controller)) ==
            GDK_BUTTON_SECONDARY)
      found = GTK_GESTURE(controller);
    g_object_unref(controller);
  }
  g_object_unref(controllers);
  return found;
}
// A visible popover below `widget` that offers `caption`.
GtkWidget *openPopoverWith(GtkWidget *widget, const QString &caption) {
  if (GTK_IS_POPOVER(widget) && gtk_widget_get_visible(widget) &&
      textOf(widget).split('\n').contains(caption))
    return widget;
  for (auto *c = gtk_widget_get_first_child(widget); c; c = gtk_widget_get_next_sibling(c))
    if (auto *found = openPopoverWith(c, caption))
      return found;
  return nullptr;
}
// Plain text of the clipboard, read back through GDK.
QString clipboardText(GtkWidget *widget) {
  struct Read {
    QString text;
    bool done = false;
  } read;
  gdk_clipboard_read_text_async(
      gtk_widget_get_clipboard(widget), nullptr,
      +[](GObject *source, GAsyncResult *result, gpointer data) {
        auto *state = static_cast<Read *>(data);
        g_autofree char *text =
            gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, nullptr);
        state->text = QString::fromUtf8(text);
        state->done = true;
      },
      &read);
  waitFor([&] { return read.done; }, "clipboard text read back");
  return read.text;
}
// The clipboard holds text only: no image, no file to paste into a folder.
bool clipboardTextOnly(GtkWidget *widget) {
  auto *formats = gdk_clipboard_get_formats(gtk_widget_get_clipboard(widget));
  return gdk_content_formats_contain_mime_type(formats, "text/plain;charset=utf-8") &&
         !gdk_content_formats_contain_mime_type(formats, "image/png") &&
         !gdk_content_formats_contain_mime_type(formats, "text/uri-list") &&
         !gdk_content_formats_contain_mime_type(formats, "x-special/gnome-copied-files");
}
bool noTemporaries(const QString &folder) {
  return QDir(folder)
      .entryList({".prism-copy-*"}, QDir::Files | QDir::Hidden | QDir::System)
      .isEmpty();
}
void solid(const QString &file, int w, int h, std::vector<double> rgb) {
  auto image = vips::VImage::black(w, h, vips::VImage::option()->set("bands", 3))
                   .new_from_image(rgb)
                   .copy(vips::VImage::option()->set(
                       "interpretation", VIPS_INTERPRETATION_sRGB))
                   .cast(VIPS_FORMAT_UCHAR);
  if (file.endsWith(".png"))
    image.pngsave(file.toUtf8().constData());
  else
    image.jpegsave(file.toUtf8().constData(),
                   vips::VImage::option()->set("Q", 95));
}
bool near(int a, int b, int tolerance) { return std::abs(a - b) <= tolerance; }
// Cells a grid keeps bound (every child), and the columns it lays them out
// in: distinct left edges of the children that have a place (an unplaced
// child reports x = 0 and would count as one more column).
int gridColumns(GtkWidget *grid, int *cells) {
  QSet<int> lefts;
  int count = 0;
  for (auto *c = gtk_widget_get_first_child(grid); c;
       c = gtk_widget_get_next_sibling(c)) {
    ++count;
    graphene_rect_t r;
    if (gtk_widget_get_width(c) > 0 && gtk_widget_get_child_visible(c) &&
        gtk_widget_compute_bounds(c, grid, &r))
      lefts.insert(int(std::lround(r.origin.x)));
  }
  *cells = count;
  return int(lefts.size());
}

void scenario(const QString &photos, const QString &config,
              const QString &work) {
  PrismWindow window;
  bool closedSeen = false;
  window.closed = [&] { closedSeen = true; };
  window.show();
  auto *gtkWindow = window.window();
  waitFor([&] { return gtk_widget_get_mapped(GTK_WIDGET(gtkWindow)); },
          "window mapped");
  check(window.welcomeVisible(), "welcome page at start");
  check(window.titleText() == "ky-prism • Zdjęcia", "initial window title");
  check(window.tabCount() == 1 && window.libraryVisible() &&
            !window.exifVisible() && !window.compareVisible(),
        "initial layout");
  check(g_get_prgname() && QString(g_get_prgname()) == "ky-prism",
        "program name drives the window class / app_id");
  const auto first = window.primaryView();
  waitFor([&] { return !first->gpu().isEmpty() || !first->hardwareReady(); },
          "renderer initialised", 5000);
  shot(content(gtkWindow), "01-welcome");

  // --- library: asynchronous listing, natural order, directories first ---
  window.browse(photos);
  auto *library = window.library();
  waitFor([&] { return !library->scanning() && library->count() == 7; },
          "directory listed");
  // --- a freshly opened window: the arrows go to the library, not to the
  // buttons; in the list and in the thumbnails, with or without a selection ---
  pump(200);
  {
    auto *welcome = welcomeButtonOf(GTK_WIDGET(gtkWindow));
    check(welcome && gtk_window_get_focus(gtkWindow) == welcome,
          "the welcome button has the keyboard at start");
    const auto names0 = library->names();
    for (bool thumbnails : {false, true}) {
      window.setLibraryMode(thumbnails);
      pump(300);
      auto *view = library->focusWidget();
      const QString mode = thumbnails ? "thumbnails" : "list";
      for (bool chosen : {false, true}) {
        library->selectRows(chosen ? QList<int>{2} : QList<int>{});
        gtk_widget_grab_focus(welcome);
        windowKey(gtkWindow, GDK_KEY_Down);
        check(focusOnEntry(gtkWindow, view) && window.welcomeVisible(),
              qPrintable("an arrow at start hands the keyboard to an entry of the " +
                         mode + (chosen ? " (selection)" : " (no selection)")));
        // The view's own arrow then works from there: with no selection it
        // selects the entry it is on, the first; with one it moves on.
        check(boundKey(listBaseOf(view), thumbnails ? GDK_KEY_Right : GDK_KEY_Down),
              "the view binds its arrows");
        const QString expected = photos + "/" + names0.at(chosen ? 3 : 0);
        check(library->selectedPath() == expected,
              qPrintable("the " + mode + "'s own arrow continues from the entry " +
                         "the keyboard went to: " + library->selectedPath()));
      }
    }
    window.setLibraryMode(false);
    library->selectRows({});
    gtk_widget_grab_focus(welcome);
    pump(100);
  }
  const QStringList expected{"Wakacje",      "IMG_2.jpg",  "IMG_10.jpg",
                             "blue.png",     "green.jpg",  "red.jpg",
                             "żółć [#].jpg"};
  const auto names = library->names();
  check(names.first() == "Wakacje", "directories lead the list");
  check(names.indexOf("IMG_2.jpg") < names.indexOf("IMG_10.jpg"),
        "natural sort: 2 before 10");
  check(!names.contains("notes.txt") && !names.contains(".hidden.jpg"),
        "only photographs, no hidden files");
  check(QSet<QString>(names.cbegin(), names.cend()) ==
            QSet<QString>(expected.cbegin(), expected.cend()),
        "listing content");
  // Click-to-open decides by what lies under the pointer.
  pump(200);
  {
    auto *list = library->focusWidget();
    const int width = gtk_widget_get_width(list),
              height = gtk_widget_get_height(list);
    check(width > 100 && height > 150, "library list is laid out");
    check(!library->entryAt(40, 8), "column header is not an entry");
    check(library->entryAt(40, 60), "first row is an entry");
    check(!library->entryAt(40, height - 4), "empty space is not an entry");
  }
  window.setSort(1, true); // size, descending: directories still lead
  check(library->names().first() == "Wakacje" &&
            library->names().at(1) == "IMG_10.jpg",
        "size sort, descending, directories first");
  window.setSort(0, false);
  check(window.currentDirectory() == photos, "current directory");

  // --- open: decode, 16-bit canvas, exact pixels ---
  const QString red = photos + "/red.jpg";
  window.open(red);
  check(!window.welcomeVisible(), "photo page after open");
  check(first->loading(), "loading indicator shown at open");
  waitFor([&] { return first->imageSize() == QSize(640, 480) && !first->busy(); },
          "photo decoded");
  waitFor([&] { return window.statusText().startsWith("Gotowe"); },
          "ready status");
  check(!first->loading() && !first->loadingAnimating(),
        "loading indicator stops after decode");
  check(window.titleText() == "red.jpg — ky-prism", "document window title");
  check(window.currentPhoto() == red, "current photo path");
  check(window.metadataText().contains("red.jpg"), "metadata delivered");
  check(window.zoomText().endsWith("%"), "zoom indicator");
  QImage reference;
  if (first->hardwareReady()) {
    pump(300);
    const auto frame = first->framebuffer();
    check(!frame.isNull(), "framebuffer readable");
    const QColor centre = frame.pixelColor(frame.width() / 2, frame.height() / 2);
    check(near(centre.red(), 200, 3) && near(centre.green(), 40, 3) &&
              near(centre.blue(), 30, 3) && centre.alpha() == 255,
          "canvas shows the photograph's own colour, fully opaque");
    reference = frame;
  }
  shot(content(gtkWindow), "02-photo");

  // --- magnified pixels stay sharp: no interpolation from 1:1 upwards ---
  if (first->hardwareReady()) {
    const QString stripes = work + "/stripes.png";
    QImage pattern(64, 64, QImage::Format_RGB888); // 1-pixel black/white columns
    for (int y = 0; y < 64; ++y)
      for (int x = 0; x < 64; ++x)
        pattern.setPixelColor(x, y, x % 2 ? Qt::white : Qt::black);
    check(pattern.save(stripes, "PNG"), "stripes fixture");
    window.open(stripes);
    waitFor([&] { return first->imageSize() == QSize(64, 64) && !first->busy(); },
            "stripes decoded");
    window.trigger("actual");
    first->scaleCentered(8.0);
    waitFor([&] { return !first->busy(); }, "stripes magnified");
    pump(400);
    const auto frame = first->framebuffer();
    int blended = 0, sampled = 0;
    for (int y = frame.height() / 2 - 100; y < frame.height() / 2 + 100; y += 3)
      for (int x = frame.width() / 2 - 100; x < frame.width() / 2 + 100; ++x) {
        const int v = qGray(frame.pixel(x, y));
        ++sampled;
        if (v > 3 && v < 252)
          ++blended;
      }
    check(sampled > 0 && blended == 0,
          "8× zoom shows each photo pixel as a sharp block (no blended greys)");
    // The optional smoothing brings the interpolation back, and is saved.
    // Read what the window shows (the GL area is double-buffered, so the raw
    // framebuffer may still hold the previous frame).
    auto blendedNow = [&] {
      pump(400);
      const auto again = render(first->widget());
      int count = 0;
      for (int x = again.width() / 2 - 100; x < again.width() / 2 + 100; ++x) {
        const int v = qGray(again.pixel(x, again.height() / 2));
        if (v > 3 && v < 252)
          ++count;
      }
      return count;
    };
    check(window.trigger("smoothZoom") && first->smoothZoom() && blendedNow() > 0,
          "smoothing option interpolates magnified pixels");
    check(PrismSettings::storedSmoothZoom(PrismSettings::appearanceFile()),
          "smoothing option remembered");
    check(window.trigger("smoothZoom") && !first->smoothZoom() && blendedNow() == 0,
          "smoothing off: sharp pixels again");
    window.open(photos + "/red.jpg");
    waitFor([&] { return window.currentPhoto().endsWith("red.jpg") && !first->busy(); },
            "red again after stripes");
  }

  // --- zoom and pan ---
  check(window.trigger("actual"), "1:1 action");
  check(window.zoomText() == "100.0%", "1:1 means one image pixel per device pixel");
  check(std::abs(first->zoomFactor() - 1.0) < 1e-9, "physical zoom factor 1.0");
  window.trigger("zoomIn");
  waitFor([&] { return !first->busy(); }, "zoom settles");
  check(std::abs(first->zoomFactor() - 1.25) < 1e-6, "zoom in by 1.25");
  window.trigger("zoomOut");
  waitFor([&] { return !first->busy(); }, "zoom settles");
  check(std::abs(first->zoomFactor() - 1.0) < 1e-6, "zoom out returns to 1.0");
  const auto before = first->displayedImageRect();
  first->pan({64, -32});
  check(first->displayedImageRect().topLeft() ==
            before.topLeft() + QPointF(64, -32),
        "pan moves the image");
  window.trigger("fit");
  waitFor([&] { return !first->busy(); }, "fit settles");
  const auto fitted = first->displayedImageRect();
  const auto area = first->logicalSize();
  check(fitted.width() <= area.width() + 0.5 &&
            fitted.height() <= area.height() + 0.5 &&
            (std::abs(fitted.width() - area.width()) < 1.0 ||
             std::abs(fitted.height() - area.height()) < 1.0),
        "fit shows the whole photograph");

  // --- interface opacity never touches the photograph ---
  const int originalOpacity = Theme::opacity();
  auto *root = content(gtkWindow);
  // Chrome background alpha: the least opaque pixel along the header row
  // (text and buttons are more opaque; the background is always there).
  auto chromeAlpha = [&] {
    const auto image = render(root);
    if (image.isNull())
      return -1;
    int least = 255;
    for (int x = image.width() / 4; x < image.width() * 3 / 4; ++x)
      least = std::min(least, qAlpha(image.pixel(x, 12)));
    return least;
  };
  auto photoPixel = [&] {
    const auto image = render(first->widget());
    return image.isNull() ? QColor()
                          : QColor::fromRgba(qUnpremultiply(image.pixel(
                                image.width() / 2, image.height() / 2)));
  };
  for (int i = 0; i < 20 && Theme::opacity() > 45; ++i)
    window.trigger("opacityDown");
  check(Theme::opacity() <= 45 &&
            Theme::opacity() >= PrismSettings::minimumSliderOpacity,
        "opacity lowered in steps, clamped at the slider minimum");
  pump(200);
  const int translucent = chromeAlpha();
  check(translucent > 0 && translucent < 150,
        "chrome becomes translucent at low opacity");
  const QColor through = photoPixel();
  check(through.alpha() == 255 && near(through.red(), 200, 3) &&
            near(through.green(), 40, 3) && near(through.blue(), 30, 3),
        "photograph stays opaque and unaltered under translucent chrome");
  if (first->hardwareReady()) {
    const auto frame = first->framebuffer();
    check(frame == reference || frame.pixel(frame.width() / 2, frame.height() / 2) ==
                                    reference.pixel(reference.width() / 2,
                                                    reference.height() / 2),
          "canvas pixels identical at every opacity");
  }
  shot(root, "03-opacity-low");
  for (int i = 0; i < 20 && Theme::opacity() < 100; ++i)
    window.trigger("opacityUp");
  check(Theme::opacity() == 100, "opacity raised to fully opaque");
  pump(200);
  check(chromeAlpha() == 255, "fully opaque chrome at 100%");
  check(photoPixel().alpha() == 255, "photograph opaque at 100%");
  waitFor(
      [&] {
        return PrismSettings::storedOpacity({}, config + "/ky-prism/appearance.json") == 100;
      },
      "opacity persisted to appearance.json", 3000);
  shot(root, "04-opacity-full");
  window.trigger("opacity");
  pump(300);
  GtkWidget *popover = findType(GTK_WIDGET(gtkWindow), GTK_TYPE_POPOVER);
  check(popover && gtk_widget_get_visible(popover),
        "opacity slider popover opens");
  shot(gtk_popover_get_child(GTK_POPOVER(popover)), "04b-opacity-popover");
  gtk_popover_popdown(GTK_POPOVER(popover));
  pump(150);

  // --- navigation between siblings ---
  window.open(photos + "/green.jpg");
  waitFor([&] { return window.currentPhoto().endsWith("green.jpg") && !first->busy(); },
          "second photo");
  window.trigger("next");
  waitFor([&] { return window.currentPhoto().endsWith("IMG_10.jpg"); },
          "next photo in name order");
  window.trigger("previous");
  waitFor([&] { return window.currentPhoto().endsWith("green.jpg"); },
          "previous photo");
  waitFor([&] { return !first->busy(); }, "idle after navigation");

  // --- arrows in another folder, after a mouse click on a file in the
  // library: the photo takes the keyboard (the list would swallow ←/→) and
  // the neighbours come from the new folder ---
  {
    const QString other = work + "/strzalki";
    QDir().mkpath(other);
    for (const char *name : {"s1.jpg", "s2.jpg", "s3.jpg"})
      solid(other + "/" + name, 48, 32, {40, 120, 200});
    window.browse(other);
    waitFor([&] { return !library->scanning() && library->count() == 3; },
            "another folder listed");
    // A real click puts the keyboard in the list first.
    auto *list = library->focusWidget();
    gtk_widget_grab_focus(list);
    auto *focus = gtk_window_get_focus(gtkWindow);
    check(focus && (focus == list || gtk_widget_is_ancestor(focus, list)),
          "the list has the keyboard before the click");
    library->fileClicked(other + "/s2.jpg");
    waitFor([&] { return window.currentPhoto().endsWith("strzalki/s2.jpg") && !first->busy(); },
            "photo clicked in another folder");
    auto *canvas = first->focusWidget();
    const bool photoFocused = gtk_window_get_focus(gtkWindow) == canvas;
    check(keyShortcut(canvas, GDK_KEY_Right, true), "→ on the photo");
    waitFor([&] { return window.currentPhoto().endsWith("strzalki/s3.jpg"); },
            "→ opens the next photo of the new folder");
    check(keyShortcut(canvas, GDK_KEY_Left, true), "← on the photo");
    waitFor([&] { return window.currentPhoto().endsWith("strzalki/s2.jpg"); },
            "← opens the previous photo of the new folder");
    check(photoFocused, "a click on a file in the library hands the arrows to the photo");
    // A photo added after the folder was listed: the first ← relists the
    // folder and then steps.
    solid(other + "/s4.jpg", 48, 32, {40, 120, 200});
    library->fileClicked(other + "/s4.jpg");
    waitFor([&] { return window.currentPhoto().endsWith("strzalki/s4.jpg") && !first->busy(); },
            "photo added after the listing opened");
    check(keyShortcut(canvas, GDK_KEY_Left, true), "← on the added photo");
    waitFor([&] { return window.currentPhoto().endsWith("strzalki/s3.jpg"); },
            "← from a photo added after the listing");
    // Enter in the list opens the file and keeps the keyboard in the list.
    library->refresh();
    waitFor([&] { return !library->scanning() && library->count() == 4; },
            "added photo listed");
    gtk_widget_grab_focus(list);
    check(library->activateRow(int(library->names().indexOf("s1.jpg"))),
          "Enter on s1.jpg");
    waitFor([&] { return window.currentPhoto().endsWith("strzalki/s1.jpg") && !first->busy(); },
            "Enter opens the photo");
    focus = gtk_window_get_focus(gtkWindow);
    check(focus && (focus == list || gtk_widget_is_ancestor(focus, list)),
          "Enter keeps the keyboard in the list");
    window.open(photos + "/green.jpg");
    waitFor([&] { return window.currentPhoto().endsWith("green.jpg") && !first->busy(); },
            "photo restored after the arrow checks");
  }

  // --- arrows never walk the keyboard over the buttons (GTK's own arrow
  // bindings of the window would); they browse. Tab walks the controls. ---
  {
    auto *canvas = first->focusWidget();
    auto *main = GTK_WIDGET(gtkWindow);
    auto at = [&](const char *name) { return window.currentPhoto().endsWith(name); };
    gtk_widget_grab_focus(canvas);
    check(windowKey(gtkWindow, GDK_KEY_Up) && windowKey(gtkWindow, GDK_KEY_Down) &&
              windowKey(gtkWindow, GDK_KEY_Up, Gx::Ctrl),
          "the window binds ↑/↓ itself");
    check(gtk_window_get_focus(gtkWindow) == canvas && at("/green.jpg"),
          "↑/↓ on the photo keep the keyboard on the photo");
    check(windowKey(gtkWindow, GDK_KEY_KP_Right), "keypad → reaches the window");
    waitFor([&] { return at("/IMG_10.jpg") && !first->busy(); },
            "keypad → on the photo opens the next photo");
    windowKey(gtkWindow, GDK_KEY_KP_Left);
    waitFor([&] { return at("/green.jpg") && !first->busy(); },
            "keypad ← on the photo opens the previous photo");
    check(gtk_window_get_focus(gtkWindow) == canvas, "keypad arrows keep the photo focused");
    // A mouse click on a toolbar button leaves the keyboard on that button.
    auto *newTab = buttonWithTip(main, "Nowa karta");
    check(newTab && gtk_widget_grab_focus(newTab) &&
              focusIn(gtkWindow, newTab),
          "a toolbar button holds the keyboard");
    windowKey(gtkWindow, GDK_KEY_Right);
    waitFor([&] { return at("/IMG_10.jpg") && !first->busy(); },
            "→ on a toolbar button opens the next photo");
    check(gtk_window_get_focus(gtkWindow) == canvas,
          "→ on a toolbar button hands the keyboard to the photo");
    gtk_widget_grab_focus(newTab);
    windowKey(gtkWindow, GDK_KEY_Left);
    waitFor([&] { return at("/green.jpg") && !first->busy(); },
            "← on a toolbar button opens the previous photo");
    gtk_widget_grab_focus(newTab);
    windowKey(gtkWindow, GDK_KEY_Down);
    check(gtk_window_get_focus(gtkWindow) == canvas && at("/green.jpg"),
          "↓ on a toolbar button hands the keyboard to the photo");
    // Nothing focused at all.
    gtk_window_set_focus(gtkWindow, nullptr);
    windowKey(gtkWindow, GDK_KEY_Right);
    waitFor([&] { return at("/IMG_10.jpg") && !first->busy(); },
            "→ with nothing focused opens the next photo");
    check(gtk_window_get_focus(gtkWindow) == canvas,
          "→ with nothing focused hands the keyboard to the photo");
    check(keyShortcut(canvas, GDK_KEY_Left, true), "← back on the photo");
    waitFor([&] { return at("/green.jpg") && !first->busy(); }, "back at green.jpg");
    // The path field keeps ↑/↓ to itself.
    window.trigger("focusDirectory");
    auto *field = gtk_window_get_focus(gtkWindow);
    check(field && GTK_IS_EDITABLE(field), "the path field has the keyboard");
    windowKey(gtkWindow, GDK_KEY_Down);
    windowKey(gtkWindow, GDK_KEY_Up);
    check(gtk_window_get_focus(gtkWindow) == field && at("/green.jpg") &&
              window.currentDirectory() == photos,
          "↑/↓ in the path field stay in the field");
    // A control of the library: arrows go into the list.
    // ↑ from the topmost button of the panel: GTK alone would go up to the
    // toolbar.
    auto *up = buttonWithTip(main, "Katalog nadrzędny");
    check(up && gtk_widget_grab_focus(up), "a library button holds the keyboard");
    windowKey(gtkWindow, GDK_KEY_Up);
    check(focusOnEntry(gtkWindow, library->focusWidget()) && at("/green.jpg"),
          "an arrow on a library button hands the keyboard to the list");
    // The photo's menu still walks its items with the arrows.
    window.showPhotoMenu(120, 120);
    pump(300);
    GtkWidget *menu = nullptr;
    std::function<void(GtkWidget *)> findMenu = [&](GtkWidget *w) {
      if (GTK_IS_POPOVER(w) && gtk_widget_has_css_class(w, "prism-menu") &&
          gtk_widget_get_visible(w))
        menu = w;
      for (auto *c = gtk_widget_get_first_child(w); c && !menu;
           c = gtk_widget_get_next_sibling(c))
        findMenu(c);
    };
    findMenu(main);
    auto *item = gtk_window_get_focus(gtkWindow);
    check(menu && item && focusIn(gtkWindow, menu),
          "the opened photo menu has the keyboard");
    windowKey(gtkWindow, GDK_KEY_Down);
    auto *next = gtk_window_get_focus(gtkWindow);
    check(next && next != item && focusIn(gtkWindow, menu),
          "↓ in the photo menu moves to the next item");
    if (menu)
      gtk_popover_popdown(GTK_POPOVER(menu));
    pump(150);
    // Tab walks the controls.
    gtk_widget_grab_focus(canvas);
    check(windowKey(gtkWindow, GDK_KEY_Tab), "the window binds Tab");
    auto *after = gtk_window_get_focus(gtkWindow);
    check(after && after != canvas, "Tab moves the keyboard from the photo to a control");
    windowKey(gtkWindow, GDK_KEY_Tab, Gx::Shift);
    check(gtk_window_get_focus(gtkWindow) == canvas, "Shift+Tab returns to the photo");
    check(at("/green.jpg"), "Tab does not change the photo");
  }

  // --- side buttons of the mouse: back / forward through the folder history ---
  {
    auto *back = buttonGesture(GTK_WIDGET(gtkWindow), 8),
         *forward = buttonGesture(GTK_WIDGET(gtkWindow), 9);
    check(back && forward &&
              gtk_event_controller_get_propagation_phase(GTK_EVENT_CONTROLLER(back)) ==
                  GTK_PHASE_CAPTURE,
          "the window listens to the back and forward mouse buttons");
    check(window.currentDirectory() == photos, "photo folder before the side buttons");
    g_signal_emit_by_name(back, "pressed", 1, 10.0, 10.0);
    check(window.currentDirectory().endsWith("/strzalki"), "back button: previous folder");
    g_signal_emit_by_name(forward, "pressed", 1, 10.0, 10.0);
    check(window.currentDirectory() == photos, "forward button: next folder");
    check(window.currentPhoto().endsWith("green.jpg"), "the photo stays while walking folders");
  }

  // --- horizontal wheel: an enlarged photo moves sideways and stops at its
  // edges; a photo that fits the width stays put ---
  {
    auto *canvas = first->focusWidget();
    auto *wheel = controllerOf(canvas, GTK_TYPE_EVENT_CONTROLLER_SCROLL);
    check(wheel && (gtk_event_controller_scroll_get_flags(
                        GTK_EVENT_CONTROLLER_SCROLL(wheel)) &
                    GTK_EVENT_CONTROLLER_SCROLL_HORIZONTAL),
          "the photo listens to the horizontal wheel");
    first->fit();
    pump(100);
    const QRectF fitted = first->displayedImageRect();
    check(!first->scrollSideways(200) && first->displayedImageRect() == fitted,
          "a photo that fits the width stays put");
    first->scaleCentered(4.0);
    const double view = gtk_widget_get_width(canvas);
    waitFor([&] { return first->displayedImageRect().width() > view + 200; },
            "photo enlarged for the horizontal wheel");
    pump(300);
    const QRectF before = first->displayedImageRect();
    gboolean handled = FALSE;
    g_signal_emit_by_name(wheel, "scroll", 1.0, 0.0, &handled);
    const QRectF moved = first->displayedImageRect();
    check(handled && moved.x() < before.x() - 10 && moved.y() == before.y() &&
              moved.size() == before.size(),
          "a wheel step to the right moves the photo left, without zooming");
    first->scrollSideways(1e7);
    const QRectF right = first->displayedImageRect();
    check(std::abs(right.x() + right.width() - view) <= 1,
          "the horizontal wheel stops at the right edge");
    first->scrollSideways(-1e7);
    check(std::abs(first->displayedImageRect().x()) <= 1,
          "the horizontal wheel stops at the left edge");
    const double wide = first->displayedImageRect().width();
    g_signal_emit_by_name(wheel, "scroll", 0.0, -1.0, &handled);
    waitFor([&] { return first->displayedImageRect().width() > wide * 1.1; },
            "the vertical wheel still zooms");
    // At 1:1 the offset snaps to device pixels: small touchpad steps add up.
    solid(work + "/szeroki.jpg", 4000, 300, {90, 90, 90});
    window.open(work + "/szeroki.jpg");
    waitFor([&] { return first->imageSize() == QSize(4000, 300) && !first->busy(); },
            "wide photo for small steps");
    first->actual();
    pump(100);
    const double start = first->displayedImageRect().x();
    for (int i = 0; i < 10; ++i)
      first->scrollSideways(0.3);
    check(std::abs(start - first->displayedImageRect().x() - 3.0) <= 0.6,
          "ten sideways steps of 0.3 px at 1:1 move the photo by 3 px");
    window.open(photos + "/green.jpg");
    waitFor([&] { return window.currentPhoto().endsWith("green.jpg") && !first->busy(); },
            "photo restored after the wheel checks");
    first->fit();
    pump(100);
  }

  // --- panels ---
  window.trigger("exif");
  check(window.exifVisible(), "EXIF panel shown");
  shot(root, "05-exif");
  window.trigger("escape");
  check(!window.exifVisible(), "Esc hides the EXIF panel");
  window.trigger("toggleLibrary");
  check(!window.libraryVisible(), "library hidden");
  window.trigger("focusDirectory");
  check(window.libraryVisible(), "path focus reveals the library");
  window.setLibraryMode(true);
  pump(600);
  shot(root, "06-thumbnails");
  // A crowded folder: GTK keeps max-columns × 30 rows of thumbnail cells
  // bound, each with its own texture and decode. The cap follows the panel
  // width (it was 48: about 1500 cells for a few visible columns) and never
  // narrows the layout, also after the panel widens.
  {
    const QString crowd = work + "/crowd";
    QDir().mkpath(crowd);
    solid(crowd + "/seed.jpg", 48, 36, {70, 110, 160});
    for (int i = 0; i < 500; ++i)
      check(QFile::copy(crowd + "/seed.jpg",
                        crowd + QString("/c%1.jpg").arg(i, 3, 10, QChar('0'))),
            "crowd fixture");
    window.browse(crowd);
    waitFor([&] { return !library->scanning() && library->count() == 501; },
            "crowded folder listed");
    pump(500);
    auto *grid = library->focusWidget();
    check(GTK_IS_GRID_VIEW(grid), "thumbnail grid");
    GtkWidget *split = gtk_widget_get_parent(library->widget());
    while (split && !(GTK_IS_PANED(split) &&
                      gtk_orientable_get_orientation(GTK_ORIENTABLE(split)) ==
                          GTK_ORIENTATION_HORIZONTAL))
      split = gtk_widget_get_parent(split);
    check(split, "library beside the photo");
    const int position = gtk_paned_get_position(GTK_PANED(split));
    int cells = 0;
    const int columns = gridColumns(grid, &cells);
    const guint cap = gtk_grid_view_get_max_columns(GTK_GRID_VIEW(grid));
    std::printf("crowded library: %d columns, cap %u, %d bound cells\n",
                columns, cap, cells);
    check(columns >= 1 && guint(columns) < cap,
          "the column cap narrows the thumbnail layout");
    check(cells <= int(cap) * 32 + 1 && cells < 400,
          "the thumbnail grid binds cells far beyond its columns");
    gtk_paned_set_position(GTK_PANED(split), position + 520);
    pump(500);
    int wideCells = 0;
    const int wideColumns = gridColumns(grid, &wideCells);
    const guint wideCap = gtk_grid_view_get_max_columns(GTK_GRID_VIEW(grid));
    std::printf("widened library: %d columns, cap %u, %d bound cells\n",
                wideColumns, wideCap, wideCells);
    check(wideColumns > columns && guint(wideColumns) < wideCap,
          "a wider library gets more columns, not capped");
    check(wideCells <= int(wideCap) * 32 + 1,
          "the wider grid binds within its cap");
    gtk_paned_set_position(GTK_PANED(split), position);
    // The computer runs short of memory: thumbnails off screen are let go,
    // the photo on screen stays; later everything is back to normal.
    check(library->textureKiB() > 0 && library->textureKiB() <= 128 * 1024,
          "library textures are limited by size");
    const auto meminfo = [&](int leftMiB) {
      QFile file(work + "/meminfo");
      check(file.open(QIODevice::WriteOnly) &&
                file.write("MemTotal: 16777216 kB\nMemAvailable: " +
                           QByteArray::number(leftMiB * 1024) + " kB\n") > 0,
            "meminfo fixture");
    };
    meminfo(300);
    qputenv("PRISM_MEMINFO", QFile::encodeName(work + "/meminfo"));
    const auto shownPhoto = window.currentPhoto();
    const auto shownSize = first->imageSize();
    waitFor([&] { return window.memoryLow(); }, "low memory noticed", 5000);
    check(library->textureKiB() == 0, "low memory: library textures let go");
    pump(300);
    check(window.currentPhoto() == shownPhoto &&
              first->imageSize() == shownSize && !first->busy(),
          "low memory: the photo on screen stays");
    meminfo(12000);
    waitFor([&] { return !window.memoryLow(); }, "memory is back", 5000);
    qunsetenv("PRISM_MEMINFO");
    window.browse(photos);
    waitFor([&] { return !library->scanning() && library->count() == 7; },
            "photos listed again");
    pump(300);
  }
  window.setLibraryMode(false);
  // One folder waits for its disk; the others open, and ←/→ work in them.
  {
    const QString before = window.currentPhoto(), folder = work + "/zacięty",
                  healthy = work + "/zdrowy";
    for (const auto &place : {folder, healthy}) {
      QDir().mkpath(place);
      for (const char *name : {"a.jpg", "b.jpg"})
        solid(place + "/" + name, 640, 480, {90, 140, 60});
    }
    auto &disk = stuckFolder();
    std::atomic_bool done{false};
    std::thread watchdog;
    struct Free {
      std::atomic_bool &done;
      std::thread &watchdog;
      ~Free() {
        done = true;
        stuckFolder().set({});
        watchdog.join();
      }
    } atLast{done, watchdog};
    // A window that waits for the disk would wait for ever.
    watchdog = std::thread([&] {
      for (int i = 0; i < 1500 && !done; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      disk.set({});
    });
    disk.set(folder);
    window.open(folder + "/a.jpg");
    waitFor([&] { return disk.count() == 2; }, "both listings wait for the disk");
    waitFor([&] { return !first->busy(); }, "the photo itself is shown");
    check(library->scanning() && library->count() == 0, "nothing is listed yet");
    window.open(healthy + "/a.jpg");
    waitFor([&] { return !library->scanning() && library->count() == 2; },
            "a healthy folder is listed meanwhile");
    waitFor([&] { return !first->busy(); }, "its photo is shown");
    check(keyShortcut(first->focusWidget(), GDK_KEY_Right, true),
          "→ in the healthy folder");
    waitFor([&] { return window.currentPhoto() == healthy + "/b.jpg"; },
            "→ knows the healthy folder");
    check(disk.count() == 2, "the stuck folder still waits");
    window.browse(folder);
    pump(100);
    check(disk.count() == 2 && library->scanning(),
          "no second thread waits for the same disk");
    disk.set({});
    waitFor([&] { return !library->scanning() && library->count() == 2; },
            "the stuck folder is listed once its disk answers");
    window.open(before);
    waitFor([&] { return window.currentPhoto() == before && !first->busy(); },
            "back at the photo before");
  }
  // A photo removed by another program is passed over, and a graphics card
  // without free memory costs one photo at most, never the whole view.
  {
    const QString before = window.currentPhoto(), folder = work + "/znikające";
    QDir().mkpath(folder);
    for (const char *name : {"a.jpg", "b.jpg", "c.jpg", "d.jpg"})
      solid(folder + "/" + name, 640, 480, {90, 140, 60});
    const auto showing = [&](const char *name) {
      return window.currentPhoto().endsWith(name) && !first->busy();
    };
    window.open(folder + "/a.jpg");
    waitFor([&] { return showing("/a.jpg") && !library->scanning(); },
            "first of four opened");
    pump(300);
    check(QFile::remove(folder + "/b.jpg"), "second photo removed outside");
    auto *canvas = first->focusWidget();
    check(keyShortcut(canvas, GDK_KEY_Right, true), "→ past a removed photo");
    waitFor([&] { return showing("/c.jpg"); }, "→ passes over a removed photo");
    if (first->hardwareReady()) {
      first->failUploads(1);
      check(keyShortcut(canvas, GDK_KEY_Right, true), "→ with a full card");
      waitFor([&] { return showing("/d.jpg"); }, "photo opened on a full card");
      check(first->hardwareReady() && first->textureBytes() > 0,
            "a full card: room is made and the photo is shown");
      first->failUploads(2);
      check(keyShortcut(canvas, GDK_KEY_Left, true), "← with a full card");
      waitFor([&] { return window.statusText().startsWith("Błąd pamięci GPU"); },
              "a card with no memory at all is reported");
      check(keyShortcut(canvas, GDK_KEY_Left, true), "← after the failure");
      waitFor([&] { return showing("/a.jpg") && first->hardwareReady(); },
              "the next photo is shown again");
      check(first->textureBytes() > 0 && first->imageSize() == QSize(640, 480),
            "the view recovers with the next photo");
      // Less room than the screen needs: every visible tile is still loaded
      // once and stays, instead of pushing the others out for ever.
      solid(folder + "/duże.jpg", 4000, 3000, {60, 90, 150});
      window.open(folder + "/duże.jpg");
      waitFor([&] { return showing("/duże.jpg"); }, "large photo opened");
      pump(200);
      waitFor([&] { return !first->busy(); }, "large photo at rest");
      first->limitTextures(1);
      first->actual();
      waitFor([&] {
        return !first->busy() && window.statusText().startsWith("Gotowe");
      }, "visible tiles settle above the texture limit", 8000);
      const auto held = first->textureBytes();
      pump(400);
      check(held > 4 * 512 * 512 * 8 && first->textureBytes() == held &&
                !first->busy(),
            "visible tiles stay above the texture limit");
    }
    window.open(before);
    waitFor([&] { return window.currentPhoto() == before && !first->busy(); },
            "photo restored");
    window.browse(photos);
    waitFor([&] { return !library->scanning() && library->count() == 7; },
            "photos listed after the memory checks");
  }

  // --- tabs ---
  window.trigger("newTab");
  check(window.tabCount() == 2 && window.activeTab() == 1, "new tab is active");
  check(window.welcomeVisible() && window.currentPhoto().isEmpty(),
        "new tab starts empty");
  {
    // On the welcome page of a new tab an arrow hands the keyboard to the
    // library.
    auto *welcome = welcomeButtonOf(GTK_WIDGET(gtkWindow));
    check(welcome && gtk_widget_grab_focus(welcome), "the welcome button holds the keyboard");
    windowKey(gtkWindow, GDK_KEY_Right);
    check(focusOnEntry(gtkWindow, library->focusWidget()) && window.welcomeVisible(),
          "on the welcome page of a new tab an arrow hands the keyboard to the library");
  }
  window.trigger("previousTab");
  check(window.activeTab() == 0 && window.currentPhoto().endsWith("green.jpg"),
        "first tab restores its photo");
  waitFor([&] { return !first->busy() && first->imageSize() == QSize(640, 480); },
          "tab photo reloaded");
  shot(root, "07-tabs");
  {
    // A click on a tab's button hands ←/→ to the tab's photo.
    QList<GtkWidget *> titles;
    std::function<void(GtkWidget *)> collect = [&](GtkWidget *w) {
      if (gtk_widget_has_css_class(w, "tabtitle"))
        titles.append(w);
      for (auto *c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c))
        collect(c);
    };
    collect(GTK_WIDGET(gtkWindow));
    check(titles.size() == 2, "two tab buttons");
    g_signal_emit_by_name(titles.at(1), "clicked");
    check(window.activeTab() == 1 && window.welcomeVisible(), "click on the empty tab");
    gtk_widget_grab_focus(titles.at(0));
    g_signal_emit_by_name(titles.at(0), "clicked");
    check(window.activeTab() == 0 && window.currentPhoto().endsWith("green.jpg") &&
              gtk_window_get_focus(gtkWindow) == first->focusWidget(),
          "a click on a tab hands the arrows to its photo");
    waitFor([&] { return !first->busy(); }, "tab photo after the click");
  }
  window.trigger("nextTab");
  window.trigger("closeTab");
  check(window.tabCount() == 1 && window.currentPhoto().endsWith("green.jpg"),
        "closing the active tab returns to the remaining one");
  for (int i = 0; i < 30; ++i)
    window.trigger("newTab");
  check(window.tabCount() == 24, "tab limit");
  check(window.statusText() == "Maksymalnie 24 karty.", "tab limit message");
  while (window.tabCount() > 1)
    window.trigger("closeTab");
  window.trigger("closeTab");
  check(window.tabCount() == 1, "closing the last tab leaves one empty tab");
  window.open(photos + "/green.jpg");
  waitFor([&] { return !first->busy() && first->imageSize() == QSize(640, 480); },
          "photo after tab churn");

  // --- comparison ---
  window.showComparison(photos + "/blue.png");
  auto *second = window.secondaryView();
  check(window.compareVisible(), "comparison pane shown");
  waitFor([&] { return second->imageSize() == QSize(320, 200) && !second->busy(); },
          "comparison decoded");
  check(window.comparedPhoto().endsWith("blue.png"), "compared photo path");
  shot(root, "08-compare");
  window.trigger("compare");
  check(!window.compareVisible() && window.comparedPhoto().isEmpty(),
        "comparison closed");
  library->selectRows({int(library->names().indexOf("red.jpg")),
                       int(library->names().indexOf("green.jpg"))});
  window.trigger("compare");
  check(window.compareVisible() && !window.currentPhoto().isEmpty() &&
            !window.comparedPhoto().isEmpty() &&
            window.currentPhoto() != window.comparedPhoto(),
        "two selected files open side by side");
  waitFor([&] { return !first->busy() && !second->busy(); }, "pair decoded");
  check(library->selectedFiles().size() == 2,
        "opening the pair keeps both files selected");
  window.trigger("compare");

  // --- drag and drop: the library's drag source, the window's drop target ---
  {
    auto *area = content(gtkWindow);
    const QString holiday = photos + "/Wakacje", green = photos + "/green.jpg",
                  before = window.currentPhoto();
    for (bool thumbnails : {false, true}) {
      window.setLibraryMode(thumbnails);
      pump(400);
      double fx = 0, fy = 0, px = 0, py = 0, gx = 0, gy = 0;
      waitFor(
          [&] {
            return library->pointOf(holiday, &fx, &fy) &&
                   library->pointOf(red, &px, &py) &&
                   library->pointOf(green, &gx, &gy);
          },
          "library rows on screen");
      check(library->dragFiles(fx, fy).isEmpty(), "folders do not drag");
      library->selectRows({});
      check(library->dragFiles(px, py) == QStringList{red},
            "an unselected photo drags alone");
      library->selectRows({int(library->names().indexOf("red.jpg")),
                           int(library->names().indexOf("green.jpg"))});
      const auto group = library->dragFiles(gx, gy);
      check(group.size() == 2 && group.first() == green && group.contains(red),
            "a selected photo drags the whole selection, itself first");
      // The view's real drag source: its prepare handler builds the content.
      auto *source = controllerOf(library->focusWidget(), GTK_TYPE_DRAG_SOURCE);
      check(source, "the view has a drag source");
      check(gtk_drag_source_get_actions(GTK_DRAG_SOURCE(source)) == GDK_ACTION_COPY,
            "other programs may only copy, never move");
      GdkContentProvider *provider = nullptr;
      g_signal_emit_by_name(source, "prepare", gx, gy, &provider);
      check(filesOf(provider) == group, "the drag carries the file list");
      GdkContentFormats *formats =
          provider ? gdk_content_provider_ref_formats(provider) : nullptr;
      formats = formats ? gdk_content_formats_union_serialize_mime_types(formats)
                        : nullptr;
      check(formats && gdk_content_formats_contain_mime_type(formats, "text/uri-list"),
            "other programs get text/uri-list");
      if (formats)
        gdk_content_formats_unref(formats);
      g_clear_object(&provider);
      g_signal_emit_by_name(source, "prepare", fx, fy, &provider);
      check(!provider, "no drag starts on a folder");
      g_clear_object(&provider);
      double rx = 0, ry = 0, ox = 0, oy = 0;
      check(dropPoint(window, holiday, &rx, &ry) && dropPoint(window, red, &ox, &oy),
            "rows map to the window");
      check(window.dropTargetAt(rx, ry, true) == "folder:" + holiday,
            "library drag onto a folder copies there");
      check(window.dropTargetAt(ox, oy, true) == "none",
            "library drag onto a photo row does nothing");
      check(window.dropTargetAt(rx, ry, false) == "open",
            "another program's drop on a folder row opens, as before");
    }
    window.setLibraryMode(false);
    pump(300);

    // Onto the photo: open. Onto the second photo: compare.
    window.showComparison(photos + "/blue.png");
    waitFor([&] { return second->imageSize() == QSize(320, 200) && !second->busy(); },
            "comparison for the drop");
    auto centre = [&](GtkWidget *widget, double *x, double *y) {
      graphene_rect_t b;
      check(gtk_widget_compute_bounds(widget, area, &b), "widget bounds");
      *x = b.origin.x + b.size.width / 2;
      *y = b.origin.y + b.size.height / 2;
    };
    double vx = 0, vy = 0, cx = 0, cy = 0;
    centre(first->widget(), &vx, &vy);
    centre(second->widget(), &cx, &cy);
    check(window.dropTargetAt(vx, vy, true) == "open", "drop on the photo opens");
    check(window.dropTargetAt(cx, cy, true) == "compare",
          "drop on the second photo compares");
    check(window.dropFiles({photos + "/IMG_2.jpg"}, cx, cy, true) &&
              window.comparedPhoto().endsWith("IMG_2.jpg"),
          "a dropped photo replaces the compared one");
    waitFor([&] { return second->imageSize() == QSize(800, 600) && !second->busy(); },
            "dropped comparison decoded");
    // The window's real drop handler, as for a drop from a file manager.
    auto *target = controllerOf(area, GTK_TYPE_DROP_TARGET);
    check(target, "the window has a drop target");
    GValue value = G_VALUE_INIT;
    g_value_init(&value, GDK_TYPE_FILE_LIST);
    GSList *one = g_slist_prepend(
        nullptr, g_file_new_for_path(QFile::encodeName(photos + "/IMG_10.jpg").constData()));
    g_value_take_boxed(&value, gdk_file_list_new_from_list(one));
    g_slist_free_full(one, g_object_unref);
    gboolean accepted = FALSE;
    g_signal_emit_by_name(target, "drop", &value, vx, vy, &accepted);
    g_value_unset(&value);
    check(accepted && window.currentPhoto().endsWith("IMG_10.jpg"),
          "a dropped file opens");
    waitFor([&] { return !first->busy(); }, "dropped photo decoded");
    window.trigger("compare");
    // Status messages below are the copy's own: let the decodes report first.
    waitFor(
        [&] {
          return !first->busy() && !second->busy() &&
                 window.statusText().startsWith("Gotowe");
        },
        "views idle before copying");
    pump(300);

    // Onto a folder: new names are copied, nothing is ever overwritten
    // without the question, and every answer keeps the files intact.
    double rx = 0, ry = 0;
    waitFor([&] { return dropPoint(window, holiday, &rx, &ry); }, "folder row");
    check(window.dropFiles({red}, rx, ry, true), "drop onto the folder accepted");
    waitFor(
        [&] {
          return !window.copyingToFolder() &&
                 window.statusText() == "Skopiowano do „Wakacje”: 1 nowy plik.";
        },
        "copied into the folder");
    check(bytesOf(holiday + "/red.jpg") == bytesOf(red), "the copy is byte-identical");
    const auto copiedInode = inodeOf(holiday + "/red.jpg");
    window.dropFiles({red}, rx, ry, true);
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "same-file notice");
    check(!press(dialogOf(gtkWindow), "Nadpisz") &&
              press(dialogOf(gtkWindow), "Zamknij"),
          "the same file: a notice without an overwrite button");
    waitFor(
        [&] {
          return !window.copyingToFolder() && !dialogOf(gtkWindow) &&
                 window.statusText() ==
                     "Nic nie skopiowano do „Wakacje”: 1 bez zmian (ten sam plik).";
        },
        "identical file reported");
    check(inodeOf(holiday + "/red.jpg") == copiedInode,
          "an identical file is never rewritten");
    solid(holiday + "/green.jpg", 64, 64, {1, 2, 3});
    const QByteArray kept = bytesOf(holiday + "/green.jpg");
    const auto keptInode = inodeOf(holiday + "/green.jpg");
    const QStringList pair{green, photos + "/IMG_2.jpg"};
    window.dropFiles(pair, rx, ry, true);
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "overwrite question");
    shot(GTK_WIDGET(dialogOf(gtkWindow)), "08b-overwrite-question");
    check(press(dialogOf(gtkWindow), "Anuluj"), "cancel button");
    waitFor([&] { return !dialogOf(gtkWindow); }, "question closed");
    check(window.statusText() == "Kopiowanie anulowane. Nic nie zmieniono." &&
              bytesOf(holiday + "/green.jpg") == kept &&
              inodeOf(holiday + "/green.jpg") == keptInode &&
              !QFileInfo::exists(holiday + "/IMG_2.jpg"),
          "Anuluj changes nothing");
    window.dropFiles(pair, rx, ry, true);
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question again");
    check(press(dialogOf(gtkWindow), "Pomiń istniejące"), "skip button");
    waitFor(
        [&] {
          return !window.copyingToFolder() &&
                 window.statusText() ==
                     "Skopiowano do „Wakacje”: 1 nowy plik, 1 pominięty.";
        },
        "skip copies only new names");
    check(bytesOf(holiday + "/green.jpg") == kept &&
              inodeOf(holiday + "/green.jpg") == keptInode &&
              bytesOf(holiday + "/IMG_2.jpg") == bytesOf(photos + "/IMG_2.jpg"),
          "Pomiń istniejące keeps the existing file");
    window.dropFiles({green}, rx, ry, true);
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "single question");
    check(!press(dialogOf(gtkWindow), "Pomiń istniejące") &&
              press(dialogOf(gtkWindow), "Nadpisz"),
          "with no new names only cancel and overwrite are offered");
    waitFor(
        [&] {
          return !window.copyingToFolder() &&
                 window.statusText() == "Skopiowano do „Wakacje”: 1 nadpisany.";
        },
        "overwrite finished");
    check(bytesOf(holiday + "/green.jpg") == bytesOf(green) && noTemporaries(holiday),
          "Nadpisz replaces the file, no temporary file left");
    for (const auto &name : {"red.jpg", "green.jpg", "IMG_2.jpg"})
      QFile::remove(holiday + "/" + name);
    window.open(before);
    waitFor([&] { return !first->busy(); }, "photo restored after drops");
    library->selectRows({int(library->names().indexOf("red.jpg")),
                         int(library->names().indexOf("green.jpg"))});
  }

  // --- Delete: always a question first (Anuluj by default), then only the
  // system trash of the test folder; never a permanent deletion ---
  {
    const QString bin = work + "/kosz",
                  trash = qEnvironmentVariable("XDG_DATA_HOME") + "/Trash",
                  shown = window.currentPhoto();
    QDir().mkpath(bin + "/podfolder");
    for (const char *name : {"k1.jpg", "k2.jpg", "k3.jpg", "k4.jpg"})
      solid(bin + "/" + name, 48, 32, {200, 40, 40});
    const auto k1 = inodeOf(bin + "/k1.jpg"), k2 = inodeOf(bin + "/k2.jpg");
    check(!window.compareVisible(), "no comparison before the trash checks");
    window.setLibraryMode(false);
    window.browse(bin);
    waitFor([&] { return !library->scanning() && library->count() == 5; },
            "trash folder listed");
    auto row = [&](const char *name) { return int(library->names().indexOf(name)); };
    auto *list = library->focusWidget();
    check(keyShortcut(list, GDK_KEY_Delete, false) &&
              !keyShortcut(GTK_WIDGET(gtkWindow), GDK_KEY_Delete, false),
          "Delete belongs to the library views, not to the whole window "
          "(the path entry keeps its own Delete)");
    library->selectRows({});
    check(keyShortcut(list, GDK_KEY_Delete, true) && !dialogOf(gtkWindow) &&
              window.statusText() ==
                  "Zaznacz zdjęcia w bibliotece, aby przenieść je do kosza.",
          "nothing selected: no question");
    library->selectRows({row("podfolder")});
    window.trigger("trashSelection");
    check(!dialogOf(gtkWindow) && QFileInfo(bin + "/podfolder").isDir() &&
              window.statusText() == "Foldery nie trafiają do kosza. Zaznacz zdjęcia.",
          "a folder alone: no question");
    library->selectRows({row("k1.jpg"), row("k2.jpg"), row("podfolder")});
    check(keyShortcut(list, GDK_KEY_Delete, true), "Delete on the list");
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "trash question");
    auto *question = dialogOf(gtkWindow);
    shot(GTK_WIDGET(question), "08c-trash-question");
    const QString asked = textOf(GTK_WIDGET(question));
    check(asked.contains("2 pliki z folderu „kosz” zostaną przeniesione do kosza "
                         "systemowego") &&
              asked.contains("1 zaznaczony folder pozostaje bez zmian.") &&
              asked.contains("k1.jpg — ") && asked.contains("k2.jpg — ") &&
              !asked.contains("k3.jpg"),
          "the question lists exactly the selected files");
    auto *byDefault = gtk_window_get_default_widget(question);
    check(byDefault && textOf(byDefault).trimmed() == "Anuluj",
          "Enter answers Anuluj");
    check(press(question, "Anuluj"), "Anuluj button");
    waitFor([&] { return !dialogOf(gtkWindow) && !window.movingToTrash(); },
            "question closed");
    check(window.statusText() == "Anulowano. Nic nie przeniesiono do kosza." &&
              inodeOf(bin + "/k1.jpg") == k1 && inodeOf(bin + "/k2.jpg") == k2 &&
              !QFileInfo::exists(trash + "/files/k1.jpg"),
          "Anuluj changes nothing");
    window.trigger("trashSelection");
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question again");
    closeDialog(dialogOf(gtkWindow)); // Esc and the close button
    waitFor([&] { return !dialogOf(gtkWindow); }, "question dismissed");
    check(window.statusText() == "Anulowano. Nic nie przeniesiono do kosza." &&
              inodeOf(bin + "/k1.jpg") == k1 && inodeOf(bin + "/k2.jpg") == k2,
          "closing the question changes nothing");
    // Right click on an unselected thumbnail selects it, then offers the menu.
    window.setLibraryMode(true);
    pump(400);
    auto *grid = library->focusWidget();
    double tx = 0, ty = 0;
    waitFor([&] { return library->pointOf(bin + "/k3.jpg", &tx, &ty); },
            "thumbnail on screen");
    check(keyShortcut(grid, GDK_KEY_Delete, false), "Delete on the thumbnails");
    auto *click = secondaryClick(grid);
    check(click, "the thumbnails have a right-click menu");
    g_signal_emit_by_name(click, "pressed", 1, tx, ty);
    pump(200);
    check(library->selectedFiles() == QStringList{bin + "/k3.jpg"},
          "right click selects the file under the pointer");
    auto *menu = openPopoverWith(content(gtkWindow), "Przenieś do kosza…");
    check(menu, "library menu shown");
    // The path of the file under the pointer, as plain text.
    check(pressIn(menu, "Kopiuj ścieżkę pliku"), "the thumbnails' menu offers the path");
    check(!gtk_widget_get_visible(menu), "the menu closes after copying the path");
    check(window.statusText() == "Skopiowano ścieżkę do schowka: " + bin + "/k3.jpg",
          "status names the copied path");
    check(clipboardText(GTK_WIDGET(gtkWindow)) == bin + "/k3.jpg" &&
              clipboardTextOnly(GTK_WIDGET(gtkWindow)),
          "the clipboard holds the thumbnail's path as plain text only");
    check(library->selectedFiles() == QStringList{bin + "/k3.jpg"} &&
              QFileInfo::exists(bin + "/k3.jpg"),
          "copying the path changes nothing in the library");
    g_signal_emit_by_name(click, "pressed", 1, tx, ty);
    pump(200);
    check(openPopoverWith(content(gtkWindow), "Przenieś do kosza…") == menu,
          "library menu shown again");
    check(pressIn(menu, "Przenieś do kosza…"), "menu button");
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question from the menu");
    check(textOf(GTK_WIDGET(dialogOf(gtkWindow)))
              .contains("Plik „k3.jpg” zostanie przeniesiony z folderu „kosz” do "
                        "kosza systemowego."),
          "the menu asks about the file under the pointer");
    check(press(dialogOf(gtkWindow), "Anuluj"), "Anuluj from the menu");
    waitFor([&] { return !dialogOf(gtkWindow); }, "menu question closed");
    check(QFileInfo::exists(bin + "/k3.jpg"), "still there after Anuluj");
    // The list, several files selected: a right click on one of them keeps
    // the selection, and the menu copies every selected file's path, one per
    // line (folders do not count).
    {
      window.setLibraryMode(false);
      pump(300);
      library->selectRows({row("k1.jpg"), row("k2.jpg"), row("podfolder")});
      double lx = 0, ly = 0;
      waitFor([&] { return library->pointOf(bin + "/k2.jpg", &lx, &ly); },
              "row on screen");
      auto *listClick = secondaryClick(library->focusWidget());
      check(listClick, "the list has a right-click menu");
      g_signal_emit_by_name(listClick, "pressed", 1, lx, ly);
      pump(200);
      auto *listMenu = openPopoverWith(content(gtkWindow), "Kopiuj ścieżki plików");
      check(listMenu, "with several files selected the menu says paths");
      check(pressIn(listMenu, "Kopiuj ścieżki plików"), "copy the selected paths");
      check(clipboardText(GTK_WIDGET(gtkWindow)) ==
                    bin + "/k1.jpg\n" + bin + "/k2.jpg" &&
                clipboardTextOnly(GTK_WIDGET(gtkWindow)),
            "two paths, one per line, no folder, no newline at the end");
      check(window.statusText() == "Skopiowano do schowka 2 ścieżki.",
            "status counts the paths");
      // One file selected again: the caption is singular.
      library->selectRows({row("k2.jpg")});
      g_signal_emit_by_name(listClick, "pressed", 1, lx, ly);
      pump(200);
      auto *single = openPopoverWith(content(gtkWindow), "Kopiuj ścieżkę pliku");
      check(single, "one selected file: the menu says path");
      gtk_popover_popdown(GTK_POPOVER(single));
      pump(150);
    }

    // Qt before 6.7 picks the trash by the disk of HOME: then the test folder
    // could reach a trash outside it, and only the questions are checked here
    // (file_trash covers the move itself).
    const bool ownTrash =
        QLibraryInfo::version() >= QVersionNumber(6, 7) ||
        QStorageInfo(bin) == QStorageInfo(QDir::home());
    if (ownTrash) {
      window.setLibraryMode(false);
      pump(300);
      library->selectRows({row("k1.jpg"), row("k2.jpg"), row("podfolder")});
      window.trigger("trashSelection");
      waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question to confirm");
      check(press(dialogOf(gtkWindow), "Przenieś 2 pliki do kosza"),
            "confirm button names the count");
      waitFor([&] {
        return !window.movingToTrash() &&
               window.statusText() == "Przeniesiono do kosza 2 pliki.";
      }, "moved to the trash");
      check(!QFileInfo::exists(bin + "/k1.jpg") && !QFileInfo::exists(bin + "/k2.jpg") &&
                inodeOf(trash + "/files/k1.jpg") == k1 &&
                inodeOf(trash + "/files/k2.jpg") == k2 &&
                QFileInfo::exists(trash + "/info/k1.jpg.trashinfo") &&
                QFileInfo(bin + "/podfolder").isDir(),
            "the very same files are in the test folder's trash, the folder stays");
      waitFor([&] { return !library->scanning() && library->count() == 3; },
              "library lists what is left");
      // The displayed photo: the next one of the folder takes its place.
      window.open(bin + "/k3.jpg");
      waitFor([&] { return window.currentPhoto() == bin + "/k3.jpg" && !first->busy(); },
              "k3 shown");
      pump(300);
      window.trigger("trashPhoto");
      waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question for the photo");
      check(press(dialogOf(gtkWindow), "Przenieś do kosza"), "confirm the photo");
      waitFor([&] {
        return !window.movingToTrash() &&
               window.statusText() == "Przeniesiono do kosza 1 plik.";
      }, "photo moved");
      waitFor([&] { return window.currentPhoto() == bin + "/k4.jpg"; },
              "the next photo replaces the one in the trash");
      // Delete on the photo itself; the last photo leaves the welcome page.
      waitFor([&] { return !first->busy(); }, "k4 decoded");
      check(keyShortcut(first->focusWidget(), GDK_KEY_Delete, true),
            "Delete on the photo");
      waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question from the photo");
      check(textOf(GTK_WIDGET(dialogOf(gtkWindow))).contains("Plik „k4.jpg”"),
            "Delete on the photo asks about that photo only");
      check(press(dialogOf(gtkWindow), "Przenieś do kosza"), "confirm k4");
      waitFor([&] { return !window.movingToTrash() && window.welcomeVisible(); },
              "no photo left to show");
      check(window.currentPhoto().isEmpty() && QFileInfo::exists(trash + "/files/k4.jpg"),
            "nothing shows a photo that left");
      // The compared photo: the next one that is not the left photo takes its
      // place; with none left the comparison closes.
      for (const char *name : {"k5.jpg", "k6.jpg", "k7.jpg"})
        solid(bin + "/" + name, 40, 30, {40, 40, 200});
      window.open(bin + "/k5.jpg");
      window.showComparison(bin + "/k6.jpg");
      waitFor([&] {
        return window.compareVisible() && !first->busy() && !second->busy();
      }, "comparison of k5 and k6");
      pump(300);
      check(keyShortcut(second->focusWidget(), GDK_KEY_Delete, true),
            "Delete on the compared photo");
      waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question for the compared photo");
      check(textOf(GTK_WIDGET(dialogOf(gtkWindow))).contains("Plik „k6.jpg”"),
            "Delete on the compared photo asks about that photo only");
      check(press(dialogOf(gtkWindow), "Przenieś do kosza"), "confirm k6");
      waitFor([&] {
        return !window.movingToTrash() && window.comparedPhoto() == bin + "/k7.jpg";
      }, "the next photo takes the compared one's place");
      check(window.currentPhoto() == bin + "/k5.jpg", "the left photo stays");
      waitFor([&] { return !second->busy(); }, "k7 decoded");
      check(keyShortcut(second->focusWidget(), GDK_KEY_Delete, true), "Delete on k7");
      waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question for k7");
      check(press(dialogOf(gtkWindow), "Przenieś do kosza"), "confirm k7");
      waitFor([&] { return !window.movingToTrash() && !window.compareVisible(); },
              "no photo left for the comparison: it closes");
      check(window.currentPhoto() == bin + "/k5.jpg" &&
                QFileInfo::exists(trash + "/files/k7.jpg") &&
                QFileInfo::exists(bin + "/k5.jpg"),
            "the left photo never fills the comparison");
    } else {
      std::cout << "trash: Qt " << qVersion()
                << " and the test folder on another disk than HOME: only the "
                   "questions are checked here\n";
    }
    window.setLibraryMode(true);
    window.browse(photos);
    waitFor([&] { return !library->scanning() && library->count() == 7; },
            "photos listed again");
    window.open(shown);
    waitFor([&] { return window.currentPhoto() == shown && !first->busy(); },
            "photo restored after the trash");
    library->selectRows({int(library->names().indexOf("red.jpg")),
                         int(library->names().indexOf("green.jpg"))});
    pump(200);
  }

  // --- bookmarks and favourites (isolated XDG_DATA_HOME) ---
  check(!window.bookmarkChecked(), "directory not bookmarked yet");
  window.trigger("star");
  check(window.bookmarkChecked(), "bookmark saved");
  check(window.statusText() == "Zapisano zakładkę katalogu.", "bookmark message");
  window.trigger("bookmarks");
  pump(300);
  auto *bookmarks = dialogOf(gtkWindow);
  check(bookmarks != nullptr, "bookmark browser opened");
  shot(content(bookmarks), "09-bookmarks");
  closeDialog(bookmarks);
  window.trigger("star");
  check(!window.bookmarkChecked(), "bookmark removed");
  waitFor([&] { return !first->busy(); }, "idle before favourites");
  window.trigger("heart");
  waitFor([&] { return window.heartSelected(); }, "favourite stored with MD5");
  window.trigger("favorites");
  pump(300);
  auto *favorites = dialogOf(gtkWindow);
  check(favorites != nullptr, "favourites browser opened");
  shot(content(favorites), "10-favorites");
  closeDialog(favorites);
  window.trigger("heart");
  waitFor([&] { return !window.heartSelected(); }, "favourite removed");

  // --- clipboard: the photo as an sRGB PNG and as the file itself ---
  // (This replaces the session clipboard while the test runs.)
  {
    const QString redPath = photos + "/red.jpg";
    window.open(redPath);
    waitFor([&] { return window.currentPhoto() == redPath && !first->busy(); },
            "photo for the clipboard");
    check(window.trigger("copyImage"), "copy-to-clipboard action");
    waitFor(
        [&] {
          return !window.copyingToClipboard() &&
                 window.statusText().startsWith("Skopiowano do schowka:");
        },
        "clipboard filled");
    check(window.statusText() ==
              "Skopiowano do schowka: red.jpg (640 × 480 px)",
          "full resolution in the clipboard");
    auto *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(gtkWindow));
    auto *formats = gdk_clipboard_get_formats(clipboard);
    check(gdk_content_formats_contain_mime_type(formats, "image/png") &&
              gdk_content_formats_contain_mime_type(formats, "text/uri-list") &&
              gdk_content_formats_contain_mime_type(
                  formats, "x-special/gnome-copied-files"),
          "clipboard offers the image and the file");
    struct Read {
      GdkTexture *texture = nullptr;
      QStringList files; // copied: the clipboard owns the GFile list
      int pending = 2;
    } read;
    gdk_clipboard_read_texture_async(
        clipboard, nullptr,
        +[](GObject *source, GAsyncResult *result, gpointer data) {
          auto *state = static_cast<Read *>(data);
          state->texture = gdk_clipboard_read_texture_finish(
              GDK_CLIPBOARD(source), result, nullptr);
          --state->pending;
        },
        &read);
    gdk_clipboard_read_value_async(
        clipboard, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, nullptr,
        +[](GObject *source, GAsyncResult *result, gpointer data) {
          auto *state = static_cast<Read *>(data);
          if (const GValue *value = gdk_clipboard_read_value_finish(
                  GDK_CLIPBOARD(source), result, nullptr)) {
            GSList *list = gdk_file_list_get_files(
                static_cast<GdkFileList *>(g_value_get_boxed(value)));
            for (GSList *l = list; l; l = l->next) {
              g_autofree char *path = g_file_get_path(G_FILE(l->data));
              state->files.append(QString::fromUtf8(path));
            }
            g_slist_free(list);
          }
          --state->pending;
        },
        &read);
    waitFor([&] { return read.pending == 0; }, "clipboard read back");
    check(read.texture && gdk_texture_get_width(read.texture) == 640 &&
              gdk_texture_get_height(read.texture) == 480,
          "pasted image has the photo's size");
    QImage pasted(640, 480, QImage::Format_ARGB32_Premultiplied);
    gdk_texture_download(read.texture, pasted.bits(), gsize(pasted.bytesPerLine()));
    const QColor middle = pasted.pixelColor(320, 240);
    check(near(middle.red(), 200, 3) && near(middle.green(), 40, 3) &&
              near(middle.blue(), 30, 3) && middle.alpha() == 255,
          "pasted image keeps the photo's colours");
    g_object_unref(read.texture);
    check(read.files == QStringList{redPath}, "pasted file is the photo itself");

    // --- export: byte-identical copy, extension kept, never overwrites ---
    const QString target = work + "/eksport-red";
    window.exportTo(target);
    waitFor(
        [&] {
          return !window.exporting() &&
                 window.statusText().startsWith("Wyeksportowano kopię:");
        },
        "export finished");
    QFile original(redPath), exported(target + ".jpg");
    check(original.open(QIODevice::ReadOnly) &&
              exported.open(QIODevice::ReadOnly) &&
              original.readAll() == exported.readAll(),
          "export is byte-identical, with the original extension");
    window.exportTo(target + ".jpg");
    check(window.statusText().startsWith("Nie wyeksportowano:") &&
              !window.exporting(),
          "export never overwrites an existing file");
    pump(300);
    closeDialog(dialogOf(gtkWindow));

    // --- right-click menu on the photo ---
    window.showPhotoMenu(120, 120);
    pump(300);
    GtkWidget *menu = nullptr;
    std::function<void(GtkWidget *)> find = [&](GtkWidget *w) {
      if (GTK_IS_POPOVER(w) && gtk_widget_has_css_class(w, "prism-menu"))
        menu = w;
      for (auto *c = gtk_widget_get_first_child(w); c && !menu;
           c = gtk_widget_get_next_sibling(c))
        find(c);
    };
    find(GTK_WIDGET(gtkWindow));
    check(menu && gtk_widget_get_visible(menu), "photo menu opens");
    shot(menu, "19-photo-menu");
    gtk_popover_popdown(GTK_POPOVER(menu));
    pump(150);
    check(!gtk_widget_get_visible(menu), "photo menu closes");
    check(window.trigger("photoMenu"), "keyboard photo-menu action");
    pump(300);
    check(gtk_widget_get_visible(menu), "Menu key / Shift+F10 open the menu");
    // "Kopiuj ścieżkę pliku": the displayed photo's path as plain text.
    const QString shownPhoto = window.currentPhoto();
    check(!shownPhoto.isEmpty() && pressIn(menu, "Kopiuj ścieżkę pliku"),
          "the photo menu offers the path");
    check(!gtk_widget_get_visible(menu), "the photo menu closes after copying the path");
    check(window.statusText() == "Skopiowano ścieżkę do schowka: " + shownPhoto,
          "status names the photo's path");
    check(clipboardText(GTK_WIDGET(gtkWindow)) == shownPhoto &&
              clipboardTextOnly(GTK_WIDGET(gtkWindow)),
          "the clipboard holds the photo's path as plain text only");
    // A copy of the photo still being prepared does not replace the path.
    check(window.trigger("copyImage") && window.trigger("copyPath"),
          "copy the photo, then at once its path");
    waitFor([&] { return !window.copyingToClipboard(); }, "photo copy stopped");
    pump(300);
    check(clipboardText(GTK_WIDGET(gtkWindow)) == shownPhoto &&
              clipboardTextOnly(GTK_WIDGET(gtkWindow)) &&
              window.statusText() == "Skopiowano ścieżkę do schowka: " + shownPhoto,
          "the path stays in the clipboard");
    gtk_popover_popdown(GTK_POPOVER(menu));
    pump(150);
  }

  // --- printing: the same pages the printer gets, written as PDF ---
  {
    auto pdfPages = [](const QString &file) {
      QFile pdf(file);
      if (!pdf.open(QIODevice::ReadOnly))
        return -1;
      // Cairo writes PDF 1.7 with compressed object streams: inflate every
      // stream, then count "/Type /Page" objects ("/Pages" is the tree).
      const QByteArray bytes = pdf.readAll();
      QByteArray text = bytes;
      for (qsizetype at = bytes.indexOf("stream"); at >= 0; at = bytes.indexOf("stream", at + 6)) {
        if (at >= 3 && bytes.mid(at - 3, 3) == "end")
          continue;
        qsizetype begin = at + 6;
        while (begin < bytes.size() && (bytes[begin] == '\r' || bytes[begin] == '\n'))
          ++begin;
        const qsizetype stop = bytes.indexOf("endstream", begin);
        if (stop < 0)
          break;
        z_stream z{};
        if (inflateInit(&z) != Z_OK)
          continue;
        z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(bytes.constData() + begin));
        z.avail_in = uInt(stop - begin);
        char chunk[65536];
        int rc = Z_OK;
        while (rc == Z_OK) {
          z.next_out = reinterpret_cast<Bytef *>(chunk);
          z.avail_out = sizeof chunk;
          rc = inflate(&z, Z_NO_FLUSH);
          text.append(chunk, qsizetype(sizeof chunk - z.avail_out));
        }
        inflateEnd(&z);
      }
      auto it = QRegularExpression("/Type\\s*/Page[^s]").globalMatch(QString::fromLatin1(text));
      int pages = 0;
      for (; it.hasNext(); it.next())
        ++pages;
      return pages;
    };
    const QString redPath = photos + "/red.jpg";
    window.open(redPath);
    waitFor([&] { return window.currentPhoto() == redPath && !first->busy(); }, "photo for printing");
    library->selectRows({});
    PrintOptions options;
    const QString single = work + "/druk-1.pdf";
    check(window.printToPdf(single, options), "print job starts");
    waitFor([&] { return !window.printing(); }, "single photo printed", 60000);
    check(window.statusText() == "Zapisano PDF: 1 strona" && pdfPages(single) == 1,
          "one photo, one page");
    // One photo four times on a sheet, greyscale, with captions.
    options.perPage = 4;
    options.grayscale = true;
    options.caption = true;
    const QString sheet = work + "/druk-4.pdf";
    check(window.printToPdf(sheet, options), "sheet job starts");
    waitFor([&] { return !window.printing(); }, "sheet printed", 60000);
    check(pdfPages(sheet) == 1, "repeated photo stays on one sheet");
    // Five selected photos, four per sheet: two pages.
    QList<int> rows;
    const auto names = library->names();
    for (const char *name : {"IMG_2.jpg", "IMG_10.jpg", "blue.png", "green.jpg", "red.jpg"})
      rows.append(int(names.indexOf(QString(name))));
    library->selectRows(rows);
    pump(100);
    const QString several = work + "/druk-5.pdf";
    options.grayscale = false;
    options.size = PrintOptions::Fixed;
    options.widthMm = 90;
    options.heightMm = 130;
    check(window.printToPdf(several, options), "selection job starts");
    waitFor([&] { return !window.printing(); }, "selection printed", 60000);
    check(window.statusText() == "Zapisano PDF: 2 strony" && pdfPages(several) == 2,
          "five photos, four per sheet: two pages");
    library->selectRows({});
    // PRISM_PRINT_PDF_DIR keeps the PDFs for a visual check.
    if (const auto keep = qEnvironmentVariable("PRISM_PRINT_PDF_DIR"); !keep.isEmpty())
      for (const auto &file : {single, sheet, several})
        QFile::copy(file, keep + "/" + QFileInfo(file).fileName());
    // The system dialog with the "Zdjęcie" tab.
    check(window.trigger("print"), "print action");
    GtkWindow *dialog = nullptr;
    waitFor([&] {
      GList *all = gtk_window_list_toplevels();
      for (GList *l = all; l; l = l->next)
        if (QString(G_OBJECT_TYPE_NAME(l->data)) == "GtkPrintUnixDialog" &&
            gtk_widget_get_visible(GTK_WIDGET(l->data)))
          dialog = GTK_WINDOW(l->data);
      g_list_free(all);
      return dialog != nullptr;
    }, "print dialog shown", 20000);
    bool photoTab = false;
    if (auto *tabs = findType(GTK_WIDGET(dialog), GTK_TYPE_NOTEBOOK)) {
      for (int i = 0; i < gtk_notebook_get_n_pages(GTK_NOTEBOOK(tabs)); ++i) {
        auto *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(tabs), i);
        auto *label = gtk_notebook_get_tab_label(GTK_NOTEBOOK(tabs), page);
        if (label && GTK_IS_LABEL(label) &&
            QString::fromUtf8(gtk_label_get_text(GTK_LABEL(label))) == "Zdjęcie") {
          gtk_notebook_set_current_page(GTK_NOTEBOOK(tabs), i);
          photoTab = true;
        }
      }
      pump(2000); // previews are decoded off the main thread
    }
    check(photoTab, "print dialog has the \"Zdjęcie\" tab");
    shot(GTK_WIDGET(dialog), "20-print-dialog");
    gtk_window_close(dialog);
    waitFor([&] { return !window.printing(); }, "print dialog closed", 20000);
    check(window.statusText() == "Drukowanie anulowane.", "closing the dialog cancels");
    // Closed while its preview waits for a disk that does not answer: the
    // program goes on, and the next printing does not wait either.
    {
      Stall disk;
      std::thread watchdog;
      std::atomic_bool done{false};
      struct Free {
        Stall &disk;
        std::thread &watchdog;
        std::atomic_bool &done;
        ~Free() {
          done = true;
          disk.end();
          watchdog.join();
        }
      } atLast{disk, watchdog, done};
      // A window that waits for the disk would wait for ever.
      watchdog = std::thread([&] {
        for (int i = 0; i < 1000 && !done; ++i)
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        disk.end();
      });
      const auto shown = [] {
        GtkWindow *found = nullptr;
        GList *all = gtk_window_list_toplevels();
        for (GList *l = all; l; l = l->next)
          if (QString(G_OBJECT_TYPE_NAME(l->data)) == "GtkPrintUnixDialog" &&
              gtk_widget_get_visible(GTK_WIDGET(l->data)))
            found = GTK_WINDOW(l->data);
        g_list_free(all);
        return found;
      };
      disk.set(true);
      for (int round = 1; round < 3; ++round) {
        check(window.trigger("print"), "print action on a slow disk");
        waitFor([&] { return shown() != nullptr; }, "print dialog of a slow disk");
        waitFor([&] { return disk.set(true) >= round; }, "the preview waits");
        QElapsedTimer clock;
        clock.start();
        gtk_window_close(shown());
        waitFor([&] { return !window.printing(); }, "closed on a slow disk");
        pump(200);
        check(clock.elapsed() < 2000 && !shown(), "the program waited for the disk");
        check(disk.set(true) >= round, "the preview still waits");
      }
    }
    pump(200); // both jobs come to rest and go away
    // "Print to File" through the dialog: the real job path (GtkPrintJob),
    // without paper. Saved settings preselect the printer and the file.
    {
      const QString printed = work + "/przez-okno.pdf";
      QDir().mkpath(config + "/ky-prism");
      QFile ini(config + "/ky-prism/print.ini");
      check(ini.open(QIODevice::WriteOnly), "print settings fixture");
      // GTK names its file printer in the session language.
      const QString fileprinter = QString::fromUtf8(g_dgettext("gtk40", "Print to File"));
      ini.write(QString("[Print Settings]\nprinter=%1\noutput-file-format=pdf\n"
                        "output-uri=file://%2\nky-prism-per-page=2\n")
                    .arg(fileprinter, printed)
                    .toUtf8());
      ini.close();
      check(window.trigger("print"), "print action for a file");
      GtkWidget *printButton = nullptr;
      dialog = nullptr;
      waitFor([&] {
        GList *all = gtk_window_list_toplevels();
        for (GList *l = all; l; l = l->next)
          if (QString(G_OBJECT_TYPE_NAME(l->data)) == "GtkPrintUnixDialog" &&
              gtk_widget_get_visible(GTK_WIDGET(l->data)))
            dialog = GTK_WINDOW(l->data);
        g_list_free(all);
        if (!dialog)
          return false;
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        printButton = gtk_dialog_get_widget_for_response(GTK_DIALOG(dialog), GTK_RESPONSE_OK);
        G_GNUC_END_IGNORE_DEPRECATIONS
        return printButton && gtk_widget_get_sensitive(printButton);
      }, "Print to File selected", 30000);
      G_GNUC_BEGIN_IGNORE_DEPRECATIONS
      gtk_dialog_response(GTK_DIALOG(dialog), GTK_RESPONSE_OK);
      G_GNUC_END_IGNORE_DEPRECATIONS
      waitFor([&] { return !window.printing(); }, "job sent", 60000);
      check(window.statusText() == "Wysłano do drukarki: 1 strona" && pdfPages(printed) == 1,
            "dialog job: one photo, two per sheet, one page in the file");
      QFile saved(config + "/ky-prism/print.ini");
      check(saved.open(QIODevice::ReadOnly) && saved.readAll().contains("ky-prism-per-page=2"),
            "photo options remembered");
    }
  }

  // --- language ---
  window.trigger("language");
  waitFor([&] { return PrismLanguage::english(); }, "switched to English");
  pump(450);
  check(window.titleText().startsWith(QFileInfo(window.currentPhoto()).fileName()),
        "document title is never translated");
  shot(root, "11-english");
  window.trigger("language");
  waitFor([&] { return !PrismLanguage::english(); }, "switched back to Polish");
  pump(450);

  // --- dialogs ---
  window.trigger("about");
  pump(900);
  auto *about = dialogOf(gtkWindow);
  check(about != nullptr, "about dialog opened");
  shot(content(about), "12-about");
  closeDialog(about);
  window.trigger("help");
  pump(300);
  shot(content(dialogOf(gtkWindow)), "13-keyboard");
  closeDialog(dialogOf(gtkWindow));
  window.trigger("copy");
  pump(300);
  auto *copy = dialogOf(gtkWindow);
  check(copy != nullptr, "copy dialog opened");
  shot(content(copy), "14-copy");
  closeDialog(copy);
  pump(150);
  window.trigger("duplicates");
  pump(300);
  shot(content(dialogOf(gtkWindow)), "15-duplicates");
  closeDialog(dialogOf(gtkWindow));
  pump(150);
  window.trigger("open");
  pump(900);
  auto *chooser = dialogOf(gtkWindow);
  check(chooser != nullptr, "photo chooser opened");
  shot(content(chooser), "16-chooser");
  closeDialog(chooser);
  pump(300);

  // --- light palette (Omarchy colours.toml override) ---
  if (!shots.isEmpty()) {
    Theme::reload("background = \"#f4f1ea\"\nforeground = \"#2b2a27\"\naccent = "
                  "\"#b0562f\"\n");
    Theme::setOpacity(92, false);
    shot(root, "17-light");
    window.trigger("newTab");
    shot(root, "18-light-welcome");
    window.trigger("closeTab");
    Theme::reload();
  }
  Theme::setOpacity(originalOpacity, false);

  // --- fullscreen / maximise requests are accepted ---
  check(window.trigger("fullscreen"), "fullscreen action");
  pump(400);
  check(window.trigger("escape"), "escape leaves fullscreen");
  pump(400);
  check(!window.trigger("no-such-action"), "unknown action is rejected");

  // --- copy and duplicate search through the dialog's own worker ---
  {
    const QString source = photos + "/red.jpg", target = work + "/kopia-red.jpg";
    FileOpsDialog copy(source, photos, gtkWindow);
    copy.setSources({source});
    copy.setDestinationForTest(target);
    copy.runForTest();
    check(copy.active(), "copy worker started");
    waitFor([&] { return !copy.active(); }, "copy finished");
    QFile a(source), b(target);
    check(a.open(QIODevice::ReadOnly) && b.open(QIODevice::ReadOnly) &&
              a.readAll() == b.readAll(),
          "copy is byte-identical to the original");
    copy.setSources({source});
    copy.setDestinationForTest(target);
    check(copy.messageText().startsWith("Cel już istnieje"),
          "an existing target is never overwritten");
  }
  // --- duplicates: found by content, chosen, folded away, never the last ---
  {
    {
      DuplicatesDialog empty({}, gtkWindow);
      check(!empty.canStart() && !empty.animating(),
            "no folder: the start button waits");
    }
    const QString place = work + "/duplikaty";
    QDir().mkpath(place + "/a");
    QDir().mkpath(place + "/b");
    solid(place + "/a/one.png", 64, 48, {200, 30, 30});
    solid(place + "/a/two.png", 48, 64, {30, 30, 200});
    solid(place + "/a/alone.png", 40, 40, {30, 200, 30});
    check(QFile::copy(place + "/a/one.png", place + "/b/other name.png") &&
              QFile::copy(place + "/a/one.png", place + "/b/one (1).png") &&
              QFile::copy(place + "/a/two.png", place + "/b/two.png"),
          "duplicate fixtures");
    DuplicatesDialog duplicates(photos, gtkWindow);
    check(duplicates.canStart(), "library folder preselected, start enabled");
    QStringList left;
    duplicates.trashed = [&](const QStringList &files) { left += files; };
    duplicates.present();
    duplicates.selectFolderForTest(place);
    check(!duplicates.active() && duplicates.canStart(),
          "choosing a folder waits for the start button");
    duplicates.startForTest();
    check(duplicates.active() && !duplicates.canStart() && duplicates.animating(),
          "start button runs the search and is disabled meanwhile");
    waitFor([&] { return !duplicates.active(); }, "duplicate scan finished");
    check(!duplicates.animating(), "no animation at rest");
    check(duplicates.groupCount() == 2 && duplicates.rowCount() == 7 &&
              duplicates.marked().isEmpty(),
          "two groups under any name, nothing chosen in advance");
    pump(700);
    const qint64 one = QFileInfo(place + "/a/one.png").size(),
                 two = QFileInfo(place + "/a/two.png").size();
    const auto foundText = textOf(content(dialogOf(gtkWindow)));
    check(foundText.contains("3 duplikaty • " + sized(2 * one + two) +
                             " • w 2 grupach\n") &&
              foundText.contains("Zdjęcia: 3 (" + sized(2 * one + two) + ")\n") &&
              foundText.contains("Filmy: 0\n") &&
              duplicates.messageText().startsWith("Sprawdzono 6 zdjęć i filmów"),
          "the totals are those of the disk");
    shot(content(dialogOf(gtkWindow)), "15b-duplicates-found");
    duplicates.exportForTest(work + "/lista.txt");
    waitFor([&] { return !duplicates.active(); }, "the list of a folder");
    {
      QFile list(work + "/lista.txt");
      check(list.open(QIODevice::ReadOnly) &&
                list.readAll().count("\n= ") == 5 &&
                duplicates.messageText().startsWith("Zapisano listę: ") &&
                !dialogOf(dialogOf(gtkWindow)),
            "a folder on a disk gives a plain list");
    }
    // The last copy of a group cannot be chosen.
    duplicates.toggleForTest(place + "/a/two.png");
    duplicates.toggleForTest(place + "/b/two.png");
    check(duplicates.marked() == QStringList{place + "/a/two.png"} &&
              duplicates.messageText().startsWith("Jedna kopia zawsze zostaje"),
          "one copy always stays");
    duplicates.toggleForTest(place + "/a/two.png");
    check(duplicates.marked().isEmpty(), "chosen no more");
    duplicates.markSpareForTest();
    const auto spare = duplicates.marked();
    check(spare.size() == 3 && spare.contains(place + "/b/one (1).png"),
          "every spare copy chosen, one stays in each group");
    pump(250);
    shot(content(dialogOf(gtkWindow)), "15c-duplicates-chosen");
    auto *own = dialogOf(gtkWindow);
    // The same by hand: whole lines to click, the folder button of a line, and
    // the keyboard.
    auto *list = findType(content(own), GTK_TYPE_LIST_VIEW);
    auto *model = GTK_SINGLE_SELECTION(gtk_list_view_get_model(GTK_LIST_VIEW(list)));
    check(press(own, "Odznacz") && duplicates.marked().isEmpty(), "clear button");
    QList<GtkWidget *> lines;
    withClass(list, "prism-dup-file", lines);
    QHash<QString, GtkWidget *> lineOf;
    for (auto *line : lines)
      if (const char *tip = gtk_widget_get_tooltip_text(line))
        lineOf.insert(QString::fromUtf8(tip), line);
    check(lineOf.size() == 5, "a line for each copy");
    auto *line = lineOf.value(place + "/b/two.png");
    const auto clickAt = [&](GtkWidget *target) {
      graphene_point_t in, out;
      graphene_point_init(&in, float(gtk_widget_get_width(target)) / 2,
                          float(gtk_widget_get_height(target)) / 2);
      check(gtk_widget_compute_point(target, line, &in, &out), "point in the line");
      g_signal_emit_by_name(controllerOf(line, GTK_TYPE_GESTURE_CLICK), "released",
                            1, double(out.x), double(out.y));
      pump(60);
    };
    clickAt(line);
    check(duplicates.marked() == QStringList{place + "/b/two.png"},
          "a click on a line chooses its copy");
    clickAt(line);
    check(duplicates.marked().isEmpty(), "a second click clears it");
    auto *folderButton = findType(line, GTK_TYPE_BUTTON);
    clickAt(folderButton);
    check(duplicates.marked().isEmpty(),
          "a click on the folder button is not a click on the line");
    g_signal_emit_by_name(folderButton, "clicked");
    check(duplicates.marked().size() == 3 &&
              !duplicates.marked().contains(place + "/a/one.png"),
          "the folder button chooses every copy of its folder");
    check(press(own, "Odznacz"), "clear button again");
    gtk_single_selection_set_selected(model, 1);
    check(typeKey(list, GDK_KEY_space) && duplicates.marked().size() == 1 &&
              typeKey(list, GDK_KEY_Return) && duplicates.marked().isEmpty(),
          "Space and Enter on a line");
    gtk_single_selection_set_selected(model, 0);
    check(typeKey(list, GDK_KEY_space) && duplicates.marked().size() == 2,
          "Space on a heading chooses the spare copies of its group");
    check(typeKey(list, GDK_KEY_a, GDK_CONTROL_MASK) &&
              duplicates.marked() == spare,
          "Ctrl+A chooses all spare copies");
    check(!typeKey(list, GDK_KEY_Down), "other keys belong to the list");
    check(typeKey(list, GDK_KEY_Delete), "Delete asks");
    waitFor([&] { return dialogOf(own) != nullptr; }, "question by Delete");
    closeDialog(dialogOf(own));
    waitFor([&] { return !dialogOf(own); }, "question dismissed");
    check(left.isEmpty() && duplicates.marked() == spare, "nothing moved by Delete");
    duplicates.toggleForTest(place + "/b/one (1).png");
    // Anuluj is the default answer and moves nothing.
    duplicates.askForTest();
    waitFor([&] { return dialogOf(own) != nullptr; }, "trash question");
    check(press(dialogOf(own), "Anuluj"), "cancel button");
    waitFor([&] { return !dialogOf(own); }, "question closed");
    check(!duplicates.active() && left.isEmpty() &&
              QFileInfo::exists(spare.first()),
          "nothing moved without a yes");
    duplicates.askForTest();
    waitFor([&] { return dialogOf(own) != nullptr; }, "question again");
    check(press(dialogOf(own), "Przenieś 2 pliki do kosza"), "move button");
    waitFor([&] { return left.size() == 2 && !duplicates.animating(); },
            "two copies moved and folded away");
    check(duplicates.groupCount() == 1 && duplicates.rowCount() == 3 &&
              duplicates.marked().isEmpty() &&
              duplicates.messageText().startsWith("Przeniesiono do kosza 2 pliki."),
          "the group with two copies stays in the list");
    int remaining = 0;
    for (const char *name : {"/a/one.png", "/b/other name.png", "/b/one (1).png",
                             "/a/two.png", "/b/two.png", "/a/alone.png"})
      remaining += QFileInfo::exists(place + name);
    check(remaining == 4, "only the chosen copies left their folders");
    closeDialog(own);
    waitFor([&] { return !dialogOf(gtkWindow); }, "duplicates window hidden");
  }
  // Photographs and films apart; files that change before the yes; the window
  // is gone from memory when it is closed.
  {
    const QString place = work + "/duplikaty-zmiany";
    QDir().mkpath(place);
    const auto put = [&](const char *name, const QByteArray &bytes) {
      QFile file(place + "/" + name);
      check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(),
            "fixture");
    };
    const QByteArray film = QByteArray("\0\0\0\x18" "ftypisom\0\0\2\0isommp41", 24) +
                            QByteArray(2000000, 'f');
    solid(place + "/p.png", 64, 48, {10, 90, 200});
    solid(place + "/r.png", 50, 48, {200, 90, 10});
    check(QFile::copy(place + "/p.png", place + "/p (1).png") &&
              QFile::copy(place + "/p.png", place + "/p (2).png") &&
              QFile::copy(place + "/r.png", place + "/r (1).png"),
          "photo fixtures");
    put("f.mp4", film);
    put("f (1).mp4", film);
    put("f (2).mp4", film);
    const qint64 p = QFileInfo(place + "/p.png").size(),
                 r = QFileInfo(place + "/r.png").size(), f = film.size();
    gpointer windowLeft = nullptr, listLeft = nullptr, lineLeft = nullptr;
    QStringList left;
    {
      DuplicatesDialog duplicates(place, gtkWindow);
      duplicates.trashed = [&](const QStringList &files) { left += files; };
      duplicates.present();
      duplicates.startForTest();
      waitFor([&] { return !duplicates.active(); }, "second scan finished");
      pump(300);
      auto *own = dialogOf(gtkWindow);
      auto *list = findType(content(own), GTK_TYPE_LIST_VIEW);
      QList<GtkWidget *> lines;
      withClass(list, "prism-dup-file", lines);
      check(lines.size() >= 5, "lines on screen");
      windowLeft = own;
      listLeft = list;
      lineLeft = lines.first();
      for (gpointer *watched : {&windowLeft, &listLeft, &lineLeft})
        g_object_add_weak_pointer(G_OBJECT(*watched), watched);
      auto text = textOf(content(own));
      check(text.contains("5 duplikatów • " + sized(2 * f + 2 * p + r) +
                          " • w 3 grupach\n") &&
                text.contains("Zdjęcia: 3 (" + sized(2 * p + r) + ")\n") &&
                text.contains("Filmy: 2 (" + sized(2 * f) + ")\n"),
            "photographs and films are told apart");
      duplicates.markSpareForTest();
      pump(250);
      shot(content(own), "15e-duplicates-kinds");
      // The copies that were to stay change: no question, a corrected list.
      check(QFile::remove(place + "/r.png"), "another program deletes a file");
      put("p.png", "zmienione");
      duplicates.askForTest();
      waitFor([&] { return !duplicates.active() && !duplicates.animating(); },
              "the list is put right");
      text = textOf(content(own));
      check(!dialogOf(own) && left.isEmpty() &&
                duplicates.messageText().startsWith(
                    "Pliki zmieniły się od wyszukiwania, więc nic nie przeniesiono.") &&
                duplicates.groupCount() == 2 && duplicates.marked().size() == 3 &&
                text.contains("3 duplikaty • " + sized(2 * f + p) +
                              " • w 2 grupach\n") &&
                text.contains("Zdjęcia: 1 (" + sized(p) + ")\n") &&
                text.contains("Filmy: 2 (" + sized(2 * f) + ")\n") &&
                text.contains("2 pliki zmieniły się lub zniknęły od wyszukiwania"),
            "changed files are neither counted nor moved, one copy stays");
      shot(content(own), "15f-duplicates-changed");
      const auto agreed = duplicates.marked();
      duplicates.askForTest();
      waitFor([&] { return dialogOf(own) != nullptr; }, "the question");
      pump(200);
      const auto question = textOf(content(dialogOf(own)));
      check(question.contains("Zdjęcia: 1 (" + sized(p) + ")\nFilmy: 2 (" +
                              sized(2 * f) + ")\nRazem: 3 (" + sized(2 * f + p) +
                              ") w 2 grupach") &&
                question.count("do kosza:  ") == 3 &&
                question.count("zostaje:  ") == 2,
            "the question tells the same as the list");
      for (const auto &path : agreed)
        check(question.contains("do kosza:  " + path), "every file is named");
      shot(content(dialogOf(own)), "15g-duplicates-question");
      // Changed while the question is open: this one is left where it is.
      put("f (1).mp4", film + "x");
      check(press(dialogOf(own), "Przenieś 3 pliki do kosza"), "yes");
      waitFor([&] { return !duplicates.active() && !duplicates.animating() &&
                           !left.isEmpty(); }, "moved what was agreed");
      check(left.size() == 2 && QFileInfo::exists(place + "/f (1).mp4") &&
                QFileInfo::exists(place + "/f.mp4") && !left.contains(place + "/f (1).mp4") &&
                QFileInfo::exists(place + "/p.png") &&
                duplicates.messageText().contains("Zdjęcia: 1 (" + sized(p) +
                                                  "), filmy: 1 (" + sized(f) + ").") &&
                duplicates.messageText().contains("f (1).mp4 — plik zmienił się"),
            "a file changed during the question stays, and it is said");
      check(duplicates.groupCount() == 0 &&
                textOf(content(own)).contains("Lista jest nieaktualna"),
            "an outdated list does not claim that all is tidy");
      closeDialog(own);
      pump(100);
    }
    waitFor([&] { return !windowLeft && !listLeft && !lineLeft; },
            "the closed window left the memory");
  }
  // A question about many files scrolls its list; the buttons stay on screen.
  {
    QStringList many;
    for (int i = 0; i < 200; ++i)
      many << QString("do kosza:  /zdjęcia/kopia %1.jpg").arg(i);
    int answer = -1;
    Dialogs::message(gtkWindow, "Przenieść pliki do kosza?", "Razem",
                     many.join('\n'), {"&Anuluj", "Przenieś"}, 0, 0,
                     [&](int choice) { answer = choice; });
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "long question");
    pump(300);
    auto *asked = dialogOf(gtkWindow);
    auto *listed = findType(content(asked), GTK_TYPE_SCROLLED_WINDOW);
    check(listed && gtk_widget_get_height(content(asked)) < 600,
          "a long list scrolls");
    check(gtk_widget_get_height(listed) >= 240, "a long list has room to be read");
    shot(content(asked), "15h-long-question");
    check(press(asked, "Anuluj"), "cancel the long question");
    waitFor([&] { return !dialogOf(gtkWindow); }, "long question closed");
    check(answer == 0, "cancelled");
  }
  // Attached drives: whole rows in the window, chosen by mouse and keys.
  {
    auto drive = [](const QString &device, const QString &label,
                    const QString &mount, const QString &fs, qint64 size,
                    const QString &model, bool removable) {
      UsbEntry entry;
      entry.device = device;
      entry.label = label;
      entry.mount = mount;
      entry.filesystem = fs;
      entry.size = size;
      entry.model = model;
      entry.removable = removable;
      return entry;
    };
    int answer = -2, answers = 0;
    auto ask = [&](const QList<UsbEntry> &drives) {
      answer = -2;
      Dialogs::chooseDrive(gtkWindow, drives, [&](int index) {
        answer = index;
        ++answers;
      });
      waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "drives window");
      pump(300);
      return dialogOf(gtkWindow);
    };
    auto gone = [&] {
      waitFor([&] { return !dialogOf(gtkWindow); }, "drives window closed");
    };
    auto listOf = [&](GtkWindow *asked) {
      return GTK_LIST_BOX(findType(content(asked), GTK_TYPE_LIST_BOX));
    };
    // Rows that are on screen from their top to their bottom.
    auto wholeRows = [&](GtkWindow *asked) {
      auto *view = findType(content(asked), GTK_TYPE_SCROLLED_WINDOW);
      int whole = 0;
      for (int i = 0; auto *row = gtk_list_box_get_row_at_index(listOf(asked), i); ++i) {
        graphene_rect_t b;
        if (gtk_widget_compute_bounds(GTK_WIDGET(row), view, &b) &&
            b.size.height > 40 && b.origin.y >= -1 &&
            b.origin.y + b.size.height <= float(gtk_widget_get_height(view)) + 1)
          ++whole;
      }
      return whole;
    };
    // Icons in equal squares, names and marks each in one straight column.
    auto straight = [&](GtkWindow *asked) {
      const auto columns = [&](const char *name) {
        QList<GtkWidget *> found;
        withClass(content(asked), name, found);
        QList<graphene_rect_t> all;
        for (auto *widget : found) {
          graphene_rect_t b;
          if (gtk_widget_compute_bounds(widget, content(asked), &b))
            all << b;
        }
        return all;
      };
      const auto icons = columns("prism-choice-icon"),
                 names = columns("prism-choice-name"),
                 marks = columns("prism-choice-mark");
      if (icons.size() < 2 || names.size() != icons.size() ||
          marks.size() != icons.size())
        return false;
      auto same = [](float a, float b) { return std::abs(a - b) < 0.5f; };
      for (int i = 0; i < icons.size(); ++i)
        if (!same(icons[i].size.width, icons[i].size.height) ||
            !same(icons[i].size.width, icons[0].size.width) ||
            !same(names[i].origin.x, names[0].origin.x) ||
            !same(marks[i].origin.x, marks[0].origin.x) ||
            !same(marks[i].size.width, marks[i].size.height))
          return false;
      return true;
    };
    auto chosenRow = [&](GtkWindow *asked) {
      auto *row = gtk_list_box_get_selected_row(listOf(asked));
      return row ? gtk_list_box_row_get_index(row) : -1;
    };
    const QList<UsbEntry> three{
        drive("/dev/sda1", "Kopie zdjęć", {}, "ext4", 2000397795328LL,
              "DYSK ABC 2000", false),
        drive("/dev/sdb1", {}, "/media/karta", "vfat", 32010928128LL,
              "Karta SD", true),
        drive("/dev/sdc1", {}, {}, "exfat", 0, {}, true)};
    auto *asked = ask(three);
    const QString texts = textOf(content(asked));
    check(wholeRows(asked) == 3 && chosenRow(asked) == 0, "every drive fits whole");
    check(straight(asked), "drives stand in straight columns");
    check(texts.contains("Kopie zdjęć\n" + QLocale().formattedDataSize(2000397795328LL, 1) +
                         " • ext4 • /dev/sda1 • DYSK ABC 2000\nNiezamontowany") &&
              texts.contains("Karta SD\n" + QLocale().formattedDataSize(32010928128LL, 1) +
                             " • FAT • /dev/sdb1\nZamontowany") &&
              texts.contains("Nośnik USB\nexFAT • /dev/sdc1\nNiezamontowany"),
          "what is known about each drive, nothing more");
    shot(content(asked), "15i-usb-drives");
    // Down once, then Enter: the second drive.
    check(boundKey(GTK_WIDGET(listOf(asked)), GDK_KEY_Down) && chosenRow(asked) == 1,
          "the down arrow chooses the next drive");
    shot(content(asked), "15j-usb-second");
    check(windowKey(asked, GDK_KEY_Return), "Enter in the drives window");
    gone();
    check(answer == 1 && answers == 1, "Enter opens the chosen drive");
    asked = ask(three);
    check(gtk_widget_activate(GTK_WIDGET(gtk_list_box_get_row_at_index(listOf(asked), 2))),
          "a double click activates a row");
    gone();
    check(answer == 2 && answers == 2, "a double click opens that drive");
    asked = ask(three);
    check(press(asked, "Otwórz"), "the open button");
    gone();
    check(answer == 0 && answers == 3, "the button opens the first drive");
    asked = ask(three);
    check(keyShortcut(GTK_WIDGET(asked), GDK_KEY_Escape, true), "Escape");
    gone();
    check(answer == -1 && answers == 4, "Escape opens nothing");
    ask(three);
    Dialogs::dismissAll(gtkWindow);
    gone();
    check(answers == 4, "a dismissed window gives no answer");
    // Many drives and an endless name: the window keeps its size.
    QList<UsbEntry> many;
    for (int i = 0; i < 40; ++i)
      many << drive(QString("/dev/sd%1").arg(i + 1), i ? QString("Nośnik %1").arg(i)
                                                      : QString(300, 'W'),
                    {}, "ext4", 1 << 30, {}, true);
    asked = ask(many);
    const int height = gtk_widget_get_height(content(asked)),
              width = gtk_widget_get_width(content(asked));
    check(height < 620 && width < 700 && wholeRows(asked) >= 4, "many drives scroll");
    check(straight(asked), "a long name does not push the columns");
    shot(content(asked), "15k-usb-many");
    check(press(asked, "Anuluj"), "cancel the drives window");
    gone();
    check(answer == -1 && answers == 5, "cancelled");
    // The same window for the copies of a favourite photo.
    Dialogs::choose(gtkWindow, "Zgodne kopie zdjęcia", "Wybierz ścieżkę:",
                    {{"openPhoto", "plaża.jpg", "/zdjęcia/Wakacje", {}, {}},
                     {"openPhoto", "plaża (1).jpg",
                      "/zdjęcia/" + QString("bardzo długa nazwa/").repeated(12), {}, {}}},
                    "&Wybierz", [&](int index) { answer = index; });
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "copies window");
    pump(300);
    asked = dialogOf(gtkWindow);
    check(wholeRows(asked) == 2 && straight(asked) &&
              gtk_widget_get_width(content(asked)) < 700,
          "both copies fit whole");
    shot(content(asked), "15l-copies");
    check(press(asked, "Wybierz"), "choose a copy");
    gone();
    check(answer == 0, "the first copy");
  }
  // From Ctrl+U to the folder of the drive, with stand-ins for lsblk and
  // udisksctl: nothing is mounted by this test.
  {
    const QString before = window.currentDirectory(), tools = work + "/narzedzia",
                  mounted = work + "/nosnik", fresh = work + "/nowy-nosnik",
                  mark = tools + "/zamontowany";
    check(QDir().mkpath(tools) && QDir().mkpath(mounted) && QDir().mkpath(fresh),
          "USB fixture");
    const auto tool = [&](const QString &name, const QString &text) {
      QFile script(tools + "/" + name);
      check(script.open(QIODevice::WriteOnly) &&
                script.write(("#!/bin/sh\n" + text).toUtf8()) > 0,
            "USB fixture");
      script.close();
      script.setPermissions(QFile::ReadOwner | QFile::WriteOwner |
                            QFile::ExeOwner);
    };
    tool("lsblk", "first=\n[ -e '" + mark + "' ] && first='\"" + fresh +
                      "\"'\ncat <<KONIEC\n"
                      "{\"blockdevices\":[{\"name\":\"/dev/prism-test1\",\"rm\":true,"
                      "\"fstype\":\"ext4\",\"label\":\"Pierwszy\",\"mountpoints\":[$first]},"
                      "{\"name\":\"/dev/prism-test2\",\"rm\":true,\"fstype\":\"ext4\","
                      "\"label\":\"Drugi\",\"mountpoints\":[\"" +
                      mounted + "\"]}]}\nKONIEC\n");
    tool("udisksctl", "[ \"$1 $3\" = 'mount /dev/prism-test1' ] && : > '" + mark + "'\n");
    const QByteArray path = qgetenv("PATH");
    qputenv("PATH", tools.toUtf8() + ":" + path);
    check(window.trigger("usb"), "USB action");
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "drives found");
    pump(150);
    auto *asked = dialogOf(gtkWindow);
    check(textOf(content(asked)).contains("Drugi") &&
              boundKey(findType(content(asked), GTK_TYPE_LIST_BOX), GDK_KEY_Down) &&
              press(asked, "Otwórz"),
          "the second drive");
    waitFor([&] { return window.currentDirectory() == mounted; },
            "the folder of the drive");
    // One that is not mounted yet: where it went is asked once more.
    check(window.trigger("usb"), "USB action");
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "drives found again");
    pump(150);
    check(!QFile::exists(mark) && press(dialogOf(gtkWindow), "Otwórz"),
          "the first drive");
    waitFor([&] { return window.currentDirectory() == fresh; },
            "the folder of the drive just mounted");
    check(QFile::exists(mark), "mounted by the stand-in");
    qputenv("PATH", path);
    window.browse(before);
    waitFor([&] { return window.currentDirectory() == before; }, "back again");
  }
  // From the main window: a photo that went to the trash leaves the view.
  {
    const QString place = work + "/duplikaty-okno", before = window.currentPhoto();
    QDir().mkpath(place);
    solid(place + "/a.png", 64, 48, {120, 90, 30});
    solid(place + "/c.png", 64, 48, {30, 90, 120});
    check(QFile::copy(place + "/a.png", place + "/a (1).png"), "window fixture");
    window.browse(place);
    waitFor([&] { return !library->scanning() && library->count() == 3; },
            "duplicates folder listed");
    window.open(place + "/a (1).png");
    waitFor([&] { return window.currentPhoto() == place + "/a (1).png"; },
            "the spare copy is shown");
    pump(300);
    window.trigger("duplicates");
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "duplicates window");
    auto *own = dialogOf(gtkWindow);
    check(press(own, "Szukaj"), "search button");
    waitFor([&] { return textOf(content(own)).contains("w 1 grupie"); },
            "the copy is found");
    check(typeKey(findType(content(own), GTK_TYPE_LIST_VIEW), GDK_KEY_a,
                  GDK_CONTROL_MASK) &&
              typeKey(findType(content(own), GTK_TYPE_LIST_VIEW), GDK_KEY_Delete),
          "choose and ask by the keyboard");
    waitFor([&] { return dialogOf(own) != nullptr; }, "trash question");
    check(press(dialogOf(own), "Przenieś 1 plik do kosza"), "move button");
    waitFor([&] { return !QFileInfo::exists(place + "/a (1).png"); }, "moved");
    waitFor([&] {
      return window.currentPhoto() != place + "/a (1).png" &&
             !library->scanning() && library->count() == 2;
    }, "the moved photo left the view and the library");
    waitFor([&] { return textOf(content(own)).contains("Porządek zrobiony"); },
            "no groups left");
    shot(content(own), "15d-duplicates-tidy");
    closeDialog(own);
    waitFor([&] { return !dialogOf(gtkWindow); }, "duplicates window closed");
    // The next checks start from the folder and the photo of before.
    window.browse(photos);
    waitFor([&] { return !library->scanning() && library->names().contains("Wakacje"); },
            "back in the photo folder");
    if (QFileInfo::exists(before)) {
      window.open(before);
      waitFor([&] { return window.currentPhoto() == before; }, "photo of before");
    }
    pump(300);
  }
  pump(100);

  // --- close while the overwrite question is open: nothing is written ---
  const QString askedFile = photos + "/Wakacje/red.jpg";
  solid(askedFile, 32, 32, {9, 9, 9});
  const QByteArray asked = bytesOf(askedFile);
  {
    double rx = 0, ry = 0;
    window.setLibraryMode(false);
    pump(300);
    waitFor([&] { return dropPoint(window, photos + "/Wakacje", &rx, &ry); },
            "folder row before closing");
    window.dropFiles({photos + "/red.jpg"}, rx, ry, true);
    waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "question before closing");
  }

  // --- close while a decode is in flight ---
  window.open(photos + "/IMG_10.jpg");
  window.close();
  check(bytesOf(askedFile) == asked && noTemporaries(photos + "/Wakacje"),
        "closing while asking overwrites nothing");
  check(closedSeen && window.shuttingDown(), "close cancels work and reports");
  check(!window.trigger("open"), "no action runs after shutdown began");
}
// Closing the window while the trash question is open moves nothing.
void closeWhileTrashAsked(const QString &work) {
  const QString bin = work + "/kosz-zamkniecie",
                trash = qEnvironmentVariable("XDG_DATA_HOME") + "/Trash";
  QDir().mkpath(bin);
  solid(bin + "/z.jpg", 24, 24, {10, 200, 10});
  const auto before = inodeOf(bin + "/z.jpg");
  PrismWindow window;
  window.show();
  auto *gtkWindow = window.window();
  waitFor([&] { return gtk_widget_get_mapped(GTK_WIDGET(gtkWindow)); },
          "second window mapped");
  window.browse(bin);
  auto *library = window.library();
  waitFor([&] { return !library->scanning() && library->count() == 1; },
          "folder of the close test listed");
  library->selectRows({0});
  window.trigger("trashSelection");
  waitFor([&] { return dialogOf(gtkWindow) != nullptr; },
          "trash question before closing");
  window.close();
  pump(300);
  check(inodeOf(bin + "/z.jpg") == before &&
            !QFileInfo::exists(trash + "/files/z.jpg") && !window.movingToTrash(),
        "closing while asking about the trash moves nothing");
}
// Videos: GTK's player on its own page, made only for the first video; the
// arrows walk photos and videos alike; photo-only actions refuse; leaving
// the page tears the player down; a file that is not a video never plays.
// A primary click on the video picture, as its click gesture reports one:
// pressed (the `presses`-th of a series) at (40, 30), released at
// (`releaseX`, 30). `held`: GTK's "stopped" in between, as it comes when the
// button is held longer than a double click takes.
bool clickPicture(GtkWidget *videoRoot, int presses = 1, double releaseX = 40,
                  bool held = false) {
  GtkWidget *picture = findType(videoRoot, GTK_TYPE_PICTURE);
  if (!picture)
    return false;
  GListModel *controllers = gtk_widget_observe_controllers(picture);
  GObject *gesture = nullptr;
  for (guint i = 0; i < g_list_model_get_n_items(controllers) && !gesture; ++i) {
    auto *controller = G_OBJECT(g_list_model_get_item(controllers, i));
    if (GTK_IS_GESTURE_CLICK(controller))
      gesture = G_OBJECT(g_object_ref(controller));
    g_object_unref(controller);
  }
  g_object_unref(controllers);
  if (!gesture)
    return false;
  g_signal_emit_by_name(gesture, "pressed", presses, 40.0, 30.0);
  if (held)
    g_signal_emit_by_name(gesture, "stopped");
  g_signal_emit_by_name(gesture, "released", presses, releaseX, 30.0);
  g_object_unref(gesture);
  pump(30);
  return true;
}
void videoScenario(const QString &work) {
  const QString ffmpeg = VideoSource::ffmpeg();
  if (ffmpeg.isEmpty() || VideoSource::ffprobe().isEmpty()) {
    std::cout << "Pominięto filmy: brak ffmpeg/ffprobe" << std::endl;
    return;
  }
  const QString dir = work + "/filmy";
  QDir().mkpath(dir);
  solid(dir + "/a.jpg", 32, 24, {200, 10, 10});
  solid(dir + "/c.jpg", 32, 24, {10, 10, 200});
  QProcess encode;
  encode.start(ffmpeg, {"-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                        "testsrc2=size=160x90:rate=25:duration=3", "-an",
                        "-c:v", "mpeg4", dir + "/b.mp4"});
  check(encode.waitForFinished(60000) && encode.exitCode() == 0,
        "video fixture written");
  {
    QFile fake(dir + "/d.mp4");
    check(fake.open(QIODevice::WriteOnly), "fake video fixture");
    fake.write("#EXTM3U\nhttp://127.0.0.1:9/x.ts\n");
  }
  PrismWindow window;
  window.show();
  auto *gtkWindow = window.window();
  waitFor([&] { return gtk_widget_get_mapped(GTK_WIDGET(gtkWindow)); },
          "video window mapped");
  window.open(dir + "/a.jpg");
  waitFor([&] { return !window.primaryView()->busy() &&
                       window.statusText().startsWith("Gotowe"); },
          "photo before the video");
  check(!window.videoView(), "no player before the first video");
  window.trigger("next");
  waitFor([&] { return window.videoVisible() && window.videoView() &&
                       window.videoView()->loaded(); },
          "video opened by the arrow");
  check(window.currentPhoto() == dir + "/b.mp4", "video is the current file");
  // Autoplay is off by default: the video waits on its first frame and the
  // box next to the volume button is clear.
  auto *videoRoot = window.videoView()->widget();
  auto *autoplayBox = findType(videoRoot, GTK_TYPE_CHECK_BUTTON);
  check(autoplayBox && !gtk_check_button_get_active(GTK_CHECK_BUTTON(autoplayBox)) &&
            !window.videoView()->autoplay() &&
            !PrismSettings::storedVideoAutoplay(PrismSettings::appearanceFile()),
        "autoplay off by default");
  pump(500);
  check(!window.videoView()->playing(), "without autoplay the video waits");
  for (const char *action : {"copyImage", "print", "compare", "zoomIn", "fit",
                             "heart", "rotateLeft", "rotateRight"})
    check(!window.trigger(action) &&
              window.statusText() == "Ta funkcja działa tylko dla zdjęć.",
          "photo-only action refused on a video");
  check(window.trigger("exif") && window.exifVisible(), "EXIF panel opens");
  waitFor([&] { return window.metadataText().contains("3:00") ||
                       window.metadataText().contains("0:03"); },
          "video facts in the information panel");
  window.trigger("exif");
  auto *player = window.videoView()->focusWidget();
  check(boundKey(player, GDK_KEY_space), "Space bound on the player");
  waitFor([&] { return window.videoView()->playing(); }, "Space plays");
  check(boundKey(player, GDK_KEY_space), "Space again");
  waitFor([&] { return !window.videoView()->playing(); }, "Space pauses");
  // A click on the picture plays and pauses as well.
  check(clickPicture(videoRoot), "click on the picture");
  waitFor([&] { return window.videoView()->playing(); }, "a click on the picture plays");
  check(clickPicture(videoRoot), "another click on the picture");
  waitFor([&] { return !window.videoView()->playing(); }, "another click pauses");
  // A slow click still counts; a drag and the second press of a double click
  // do nothing.
  check(clickPicture(videoRoot, 1, 40, true), "slow click on the picture");
  waitFor([&] { return window.videoView()->playing(); }, "a slow click plays");
  check(clickPicture(videoRoot, 1, 140), "drag on the picture");
  pump(200);
  check(window.videoView()->playing(), "a drag does nothing");
  check(clickPicture(videoRoot, 2), "second press of a double click");
  pump(200);
  check(window.videoView()->playing(), "the second press of a double click does nothing");
  check(clickPicture(videoRoot), "click to pause");
  waitFor([&] { return !window.videoView()->playing(); }, "a click pauses again");
  // Ticking the box saves autoplay; the shown video stays paused and the next
  // opened one starts on its own.
  gtk_check_button_set_active(GTK_CHECK_BUTTON(autoplayBox), TRUE);
  check(window.videoView()->autoplay() &&
            PrismSettings::storedVideoAutoplay(PrismSettings::appearanceFile()) &&
            window.statusText().startsWith("Autoodtwarzanie filmów: włączone"),
        "autoplay ticked and saved");
  pump(300);
  check(!window.videoView()->playing(), "ticking autoplay leaves the shown video paused");
  check(boundKey(player, GDK_KEY_Right, GDK_SHIFT_MASK), "Shift+Right seeks");
  check(boundKey(player, GDK_KEY_Right), "Right arrow on the player");
  waitFor([&] { return !window.videoVisible() &&
                       window.currentPhoto() == dir + "/c.jpg"; },
          "the arrow leaves the video for the next photo");
  check(!window.videoView()->loaded() && window.videoView()->path().isEmpty(),
        "player torn down after leaving the video");
  window.trigger("previous");
  waitFor([&] { return window.videoVisible() && window.videoView()->loaded(); },
          "back to the video");
  waitFor([&] { return window.videoView()->playing(); },
          "with autoplay the video starts on its own");
  check(window.trigger("videoAutoplay") && !window.videoView()->autoplay() &&
            !gtk_check_button_get_active(GTK_CHECK_BUTTON(autoplayBox)) &&
            !PrismSettings::storedVideoAutoplay(PrismSettings::appearanceFile()),
        "autoplay off again: the action, the box and the file agree");
  window.showComparison(dir + "/c.jpg");
  check(!window.compareVisible(), "no comparison next to a video");
  window.open(dir + "/d.mp4");
  waitFor([&] { return !window.videoView()->errorText().isEmpty(); },
          "playlist disguised as a video refused");
  check(!window.videoView()->loaded(), "refused file never reaches the player");
  window.open(dir + "/a.jpg");
  waitFor([&] { return !window.videoVisible() &&
                       window.statusText().startsWith("Gotowe"); },
          "photo again after videos");
  // The "video preview" switch (Appearance window): on by default; off, a
  // photo viewer only — the shown video closes, the arrows and the library
  // pass videos over and opening one is refused. Saved for the next start.
  const QString settingsFile = PrismSettings::appearanceFile();
  check(PrismSettings::storedVideoPreview(settingsFile), "video preview on by default");
  auto *library = window.library();
  window.browse(dir);
  waitFor([&] { return !library->scanning() && library->names().contains("b.mp4"); },
          "library lists the video");
  window.open(dir + "/b.mp4");
  waitFor([&] { return window.videoVisible(); }, "video before the switch");
  check(window.trigger("videoPreview"), "video preview switched off");
  check(!window.videoVisible() && window.currentPhoto().isEmpty(),
        "switching off closes the shown video");
  check(!window.videoView()->loaded(), "player released when switched off");
  check(!PrismSettings::storedVideoPreview(settingsFile), "switch saved off");
  waitFor([&] { return !library->scanning() && library->count() > 0 &&
                       !library->names().contains("b.mp4") &&
                       library->names().contains("c.jpg"); },
          "library without videos");
  window.open(dir + "/a.jpg");
  waitFor([&] { return !window.primaryView()->busy() &&
                       window.statusText().startsWith("Gotowe"); },
          "photo with the video preview off");
  window.trigger("next");
  waitFor([&] { return window.currentPhoto() == dir + "/c.jpg"; },
          "the arrow passes the video over");
  check(!window.videoVisible(), "no video page while switched off");
  window.open(dir + "/b.mp4");
  check(!window.videoVisible() && window.currentPhoto() == dir + "/c.jpg" &&
            window.statusText().contains("Podgląd filmów jest wyłączony"),
        "opening a video is refused while switched off");
  check(window.trigger("videoPreview") &&
            PrismSettings::storedVideoPreview(settingsFile),
        "video preview switched on again");
  waitFor([&] { return !library->scanning() && library->names().contains("b.mp4"); },
          "library lists the video again");
  window.trigger("previous");
  waitFor([&] { return window.videoVisible() && window.videoView()->loaded(); },
          "the arrow reaches the video again");
  window.close();
  std::cout << "Filmy: scenariusz wykonany" << std::endl;
}
// README picture: English UI, thumbnails of PHOTOS, the first photo open.
// Turning a photo by R, Shift+R, the toolbar and the menu: what is on screen
// is compared, pixel by pixel, with the photo turned by plain arithmetic.
void turningScenario(const QString &work) {
  const QString dir = work + "/obracanie";
  QDir().mkpath(dir);
  // Larger than a tile and no multiple of one; every pixel tells its place.
  const QSize photo(1301, 701);
  auto colourAt = [photo](int x, int y) {
    return QColor(255 * x / (photo.width() - 1), 255 * y / (photo.height() - 1),
                  x < 325 && y < 175 ? 255 : 0);
  };
  const QString first = dir + "/1.png", second = dir + "/2.jpg";
  {
    QImage picture(photo, QImage::Format_RGB888);
    for (int y = 0; y < photo.height(); ++y)
      for (int x = 0; x < photo.width(); ++x)
        picture.setPixelColor(x, y, colourAt(x, y));
    check(picture.save(first), "turning fixture");
    solid(second, 640, 480, {200, 40, 30});
  }
  PrismWindow window;
  window.show();
  auto *gtkWindow = window.window();
  waitFor([&] { return gtk_widget_get_mapped(GTK_WIDGET(gtkWindow)); },
          "turning window mapped");
  check(!window.primaryView()->turns() && window.trigger("rotateRight") &&
            window.statusText() == "Najpierw otwórz zdjęcie.",
        "nothing to turn without a photo");
  auto *view = window.primaryView();
  auto *area = findType(view->widget(), GTK_TYPE_GL_AREA);
  auto settled = [&](const char *what) {
    waitFor([&] { return !view->busy() && !view->imageSize().isEmpty() &&
                         window.statusText().startsWith("Gotowe"); }, what);
    // The canvas has several buffers; each must hold the latest picture.
    for (int i = 0; i < 4 && area; ++i) {
      gtk_gl_area_queue_render(GTK_GL_AREA(area));
      pump(50);
    }
    pump(60);
  };
  // The largest difference on screen from the photo turned by `quarters`.
  auto wrong = [&](int quarters, int tolerance) {
    const bool gl = view->hardwareReady();
    const QImage frame = gl ? view->framebuffer() : render(view->widget());
    if (frame.isNull())
      return QString("no picture");
    const double scale = double(frame.width()) / view->logicalSize().width();
    const QRectF there = view->displayedImageRect();
    const QSizeF shown(view->imageSize());
    int seen = 0, different = 0;
    QString report;
    for (int fy = 1; fy < frame.height(); fy += 7)
      for (int fx = 1; fx < frame.width(); fx += 7) {
        const QPointF p(((fx + 0.5) / scale - there.x()) / there.width() * shown.width(),
                        ((fy + 0.5) / scale - there.y()) / there.height() * shown.height());
        if (p.x() < 3 || p.y() < 3 || p.x() > shown.width() - 3 ||
            p.y() > shown.height() - 3)
          continue;
        // Back to the photo as it was read, one turn after another.
        double x = p.x(), y = p.y();
        double width = shown.width(), height = shown.height();
        for (int i = 0; i < quarters; ++i) {
          const double before = x;
          x = y;
          y = width - before;
          std::swap(width, height);
        }
        // The edge of the blue corner is blurred when the photo is reduced.
        if (tolerance > 2 && ((std::abs(x - 325) < 8 && y < 185) ||
                              (std::abs(y - 175) < 8 && x < 335)))
          continue;
        const QColor want = colourAt(int(x), int(y)),
                     got = QColor::fromRgba(frame.pixel(fx, fy));
        ++seen;
        if (!near(got.red(), want.red(), tolerance) ||
            !near(got.green(), want.green(), tolerance) ||
            !near(got.blue(), want.blue(), tolerance)) {
          if (!different++)
            report = QString("%1,%2: %3 instead of %4")
                         .arg(fx).arg(fy).arg(got.name(), want.name());
        }
      }
    if (seen < 1000)
      return QString("only %1 pixels").arg(seen);
    return different ? QString("%1 of %2 differ, %3").arg(different).arg(seen).arg(report)
                     : QString();
  };
  auto same = [&](int quarters, int tolerance, const char *what) {
    const QString problem = wrong(quarters, tolerance);
    check(problem.isEmpty(),
          qPrintable(QString("%1, %2×: %3").arg(what).arg(quarters).arg(problem)));
  };
  window.open(first);
  settled("photo to turn");
  const bool gl = qEnvironmentVariable("PRISM_GTK_GL") != "0";
  check(view->hardwareReady() == gl, "the renderer that was asked for");
  check(view->imageSize() == photo, "the photo's own size");
  same(0, 4, "fitted");
  auto *canvas = view->focusWidget();
  const char *statuses[] = {"Gotowe • RAM", "Gotowe • obrócone o 90° w prawo",
                            "Gotowe • obrócone o 180°",
                            "Gotowe • obrócone o 90° w lewo"};
  for (int quarters = 1; quarters <= 4; ++quarters) {
    check(keyShortcut(canvas, GDK_KEY_r, true), "R turns right");
    settled("turned right");
    const int now = quarters % 4;
    check(view->turns() == now &&
              view->imageSize() == (now % 2 ? photo.transposed() : photo),
          "the size turns with the photo");
    check(!gl || window.statusText().startsWith(statuses[now]),
          "the status names the turn");
    const auto fitted = view->displayedImageRect();
    const auto room = view->logicalSize();
    check(fitted.width() <= room.width() + 0.5 &&
              fitted.height() <= room.height() + 0.5 &&
              (std::abs(fitted.width() - room.width()) < 1.0 ||
               std::abs(fitted.height() - room.height()) < 1.0),
          "a fitted photo stays fitted when turned");
    same(now, 4, "fitted");
    if (now == 1)
      shot(content(gtkWindow), "40-turned-right");
  }
  check(boundKey(canvas, GDK_KEY_r, Gx::Shift), "Shift+R turns left");
  settled("turned left");
  check(view->turns() == 3, "one turn to the left");
  same(3, 4, "fitted");
  auto *right = buttonWithTip(content(gtkWindow), "Obróć zdjęcie w prawo");
  auto *left = buttonWithTip(content(gtkWindow), "Obróć zdjęcie w lewo");
  check(right && left && gtk_widget_is_sensitive(right), "the toolbar buttons");
  g_signal_emit_by_name(right, "clicked");
  settled("turned back");
  check(view->turns() == 0, "the button turns right");

  // 1:1: photo pixels meet screen pixels exactly in every turn, in the middle
  // and at the edges, where the last tiles are not whole.
  window.trigger("actual");
  settled("1:1");
  for (int quarters = 0; quarters <= 4; ++quarters) {
    const int now = quarters % 4;
    check(window.zoomText() == "100.0%", "1:1 stays 1:1");
    same(now, gl ? 1 : 8, "1:1");
    for (const QPointF way : {QPointF(420, 330), QPointF(-840, -660)}) {
      view->pan(way);
      settled("1:1, moved");
      same(now, gl ? 1 : 8, "1:1 near an edge");
    }
    view->pan({420, 330});
    settled("1:1, moved back");
    // The middle of the view stays on the same place of the photo.
    const QPointF middle(view->logicalSize().width() / 2.0,
                         view->logicalSize().height() / 2.0);
    auto place = [&] {
      const auto r = view->displayedImageRect();
      return QPointF((middle.x() - r.x()) / r.width(),
                     (middle.y() - r.y()) / r.height());
    };
    const QPointF before = place();
    window.trigger("rotateRight");
    settled("1:1 turned");
    const QPointF after = place(), wanted(1 - before.y(), before.x());
    check(std::abs(after.x() - wanted.x()) < 0.005 &&
              std::abs(after.y() - wanted.y()) < 0.005,
          "the middle of the view stays");
  }
  window.trigger("rotateLeft");
  window.trigger("fit");
  settled("fitted again");
  check(view->turns() == 0, "upright again");

  // Turned before it is ready; kept while the photo stays, not for the next.
  window.open(second);
  settled("another photo");
  window.open(first);
  check(view->imageSize().isEmpty() && window.trigger("rotateRight"),
        "turned while it loads");
  settled("loaded turned");
  check(view->turns() == 1 && view->imageSize() == photo.transposed(),
        "a photo turned while it loads is shown turned");
  same(1, 4, "loaded turned");
  window.open(first);
  settled("opened again");
  check(view->turns() == 1, "the same photo keeps its turn");
  window.trigger("newTab");
  pump(200);
  window.selectTab(0);
  settled("back on the tab");
  check(window.currentPhoto() == first && view->turns() == 1,
        "the tab keeps the turn");
  // In a comparison only the photo with the keyboard turns.
  window.showComparison(second);
  auto *other = window.secondaryView();
  waitFor([&] { return !other->busy() && !other->imageSize().isEmpty(); },
          "compared photo");
  gtk_widget_grab_focus(other->focusWidget());
  pump(100);
  window.trigger("rotateRight");
  pump(200);
  check(other->turns() == 1 && other->imageSize() == QSize(480, 640) &&
            view->turns() == 1,
        "the compared photo turns alone");
  shot(content(gtkWindow), "41-turned-comparison");
  window.trigger("compare");
  settled("comparison closed");
  check(view->turns() == 1 && !other->turns(), "the first photo stays turned");

  // The clipboard gets the turned picture, and not the file, which is not.
  window.trigger("copyImage");
  waitFor([&] { return !window.copyingToClipboard() &&
                       window.statusText().startsWith("Skopiowano do schowka:"); },
          "turned photo copied");
  check(window.statusText() == "Skopiowano do schowka: 1.png (701 × 1301 px)",
        "the copied picture is turned");
  auto *formats = gdk_clipboard_get_formats(
      gtk_widget_get_clipboard(GTK_WIDGET(gtkWindow)));
  check(gdk_content_formats_contain_mime_type(formats, "image/png") &&
            !gdk_content_formats_contain_mime_type(formats, "text/uri-list") &&
            !gdk_content_formats_contain_mime_type(
                formats, "x-special/gnome-copied-files"),
        "no file that would show the photo unturned");

  // Export saves a turned copy; the photo's file does not change.
  const QByteArray untouched = bytesOf(first);
  window.exportTo(dir + "/kopia");
  waitFor([&] { return !window.exporting() &&
                       window.statusText().startsWith("Zapisano obrócony obraz"); },
          "turned copy saved");
  check(QImage(dir + "/kopia.png").size() == photo.transposed(),
        "the copy is turned");
  window.exportTo(dir + "/kopia.jpg");
  check(!window.exporting() && dialogOf(gtkWindow) &&
            window.statusText().startsWith("Obrócone zdjęcie tego typu") &&
            !QFile::exists(dir + "/kopia.jpg"),
        "no copy with loss: the program says which types there are");
  pump(300);
  closeDialog(dialogOf(gtkWindow));
  check(bytesOf(first) == untouched, "the photo's file is as it was");

  // Printed as shown: the picture in the PDF is upright 701 × 1301.
  auto tall = [&](const QString &pdf) {
    const auto text = QString::fromLatin1(bytesOf(pdf));
    const auto w = QRegularExpression("/Width (\\d+)").match(text),
               h = QRegularExpression("/Height (\\d+)").match(text);
    check(w.hasMatch() && h.hasMatch(), "a picture in the PDF");
    return h.captured(1).toInt() > w.captured(1).toInt();
  };
  PrintOptions options;
  options.autoRotate = false;
  check(window.printToPdf(dir + "/obrocone.pdf", options), "turned print starts");
  waitFor([&] { return !window.printing(); }, "turned photo printed", 60000);
  check(tall(dir + "/obrocone.pdf"), "printed as it is shown");
  window.trigger("rotateLeft");
  settled("upright for printing");
  check(window.printToPdf(dir + "/proste.pdf", options), "print starts");
  waitFor([&] { return !window.printing(); }, "photo printed", 60000);
  check(!tall(dir + "/proste.pdf"), "upright again on paper");

  window.showPhotoMenu(200, 160);
  pump(300);
  GtkWidget *menu = openPopoverWith(GTK_WIDGET(gtkWindow), "Obróć w prawo");
  check(menu != nullptr, "the photo menu offers turning");
  shot(menu, "42-turn-menu");
  check(pressIn(menu, "Obróć w lewo"), "turn from the menu");
  settled("turned from the menu");
  check(view->turns() == 3, "the menu turns left");
  window.trigger("next");
  settled("the next photo");
  check(window.currentPhoto() == second && !view->turns() &&
            view->imageSize() == QSize(640, 480),
        "the next photo is upright");
  int least = 0, natural = 0;
  gtk_widget_measure(GTK_WIDGET(gtkWindow), GTK_ORIENTATION_HORIZONTAL, -1,
                     &least, &natural, nullptr, nullptr);
  check(least <= 1100 && natural <= 1200,
        qPrintable(QString("the toolbar needs no wider window than before the "
                           "turning buttons: %1, with whole captions %2")
                       .arg(least).arg(natural)));
  std::cout << "gtk ui: turning " << (gl ? "with OpenGL" : "without OpenGL")
            << " ok, smallest window " << least << " px\n";
  window.close();
  waitFor([&] { return window.shuttingDown(); }, "turning window closed");
}
// A folder that takes long to list, and photos on an SSH server: sshfs and
// sftp-server of this system, with a script in the place of ssh.
qint64 longestAway(const std::function<bool()> &done, int milliseconds = 8000) {
  QElapsedTimer clock, lap;
  clock.start();
  qint64 longest = 0;
  while (!done() && clock.elapsed() < milliseconds) {
    lap.start();
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
    longest = std::max(longest, lap.elapsed());
    g_usleep(2000);
  }
  return longest;
}
void serverScenario(const QString &work) {
  const QString here = work + "/serwery", server = here + "/serwer";
  QDir().mkpath(server + "/duzo");
  QDir().mkpath(here + "/lokalny");
  solid(server + "/a.jpg", 640, 480, {200, 40, 30});
  solid(server + "/b.jpg", 640, 480, {30, 160, 60});
  solid(here + "/lokalny/c.jpg", 640, 480, {30, 60, 160});
  QDir().mkpath(server + "/kopie");
  for (const char *name : {"/kopie/a.jpg", "/kopie/a (1).jpg"})
    check(QFile::copy(server + "/a.jpg", server + name), "a copy on the server");
  check(!::symlink("..", QFile::encodeName(server + "/kopie/petla").constData()),
        "a loop on the server");
  QDir().mkpath(server + "/kopie/osobno");
  solid(server + "/kopie/osobno/d.jpg", 640, 480, {90, 90, 10});
  check(!::symlink("../..", QFile::encodeName(server + "/kopie/osobno/wyżej")
                                .constData()),
        "a link to a folder on the server");
  for (int i = 0; i < 3000; ++i) {
    QFile file(server + QString("/duzo/IMG_%1.jpg").arg(i));
    check(file.open(QIODevice::WriteOnly), "server fixture");
  }
  PrismWindow window;
  auto *gtkWindow = window.window();
  window.show();
  waitFor([&] { return gtk_widget_get_mapped(GTK_WIDGET(gtkWindow)); },
          "server window mapped");
  auto *library = window.library();
  const auto listed = [&](const QString &folder, int count) {
    waitFor([&] {
      return window.currentDirectory() == folder && !library->scanning() &&
             library->count() == count;
    }, "server folder listed");
  };
  window.browse(here + "/lokalny");
  listed(here + "/lokalny", 1);

  // A disk that does not answer: said so, left with one button, tried again.
  stuckFolder().set(server);
  window.browse(server);
  check(!library->waiting(), "a folder that answers soon shows no card");
  waitFor([&] { return library->waiting(); }, "the card of a slow folder");
  pump(200);
  shot(GTK_WIDGET(gtkWindow), "43-slow-folder");
  check(pressIn(library->widget(), "Przerwij"), "the listing can be left");
  check(!library->scanning() && !library->waiting() &&
            window.statusText().contains("Przerwano"),
        "the listing was left at once");
  window.browse(here + "/lokalny");
  listed(here + "/lokalny", 1);
  window.browse(server);
  waitFor([&] { return library->waiting(); }, "the card once more");
  check(window.trigger("escape") && !library->scanning(), "Esc leaves it too");
  stuckFolder().set({});
  waitFor([&] { return stuckFolder().count() == 0; }, "the disk answers");
  check(pressIn(library->widget(), "Spróbuj ponownie"), "tried again");
  listed(server, 4);
  std::cout << "gtk ui: slow folder ok\n";

  // The window without a server.
  // The stand-in first: no real ssh may start. The name exists nowhere.
  const QString script = here + "/ssh", pidFile = here + "/pid";
  auto *servers = window.servers(script);
  check(window.trigger("servers"), "the servers window");
  waitFor([&] { return servers->visible(); }, "servers window shown");
  const auto tools = SftpTools::find();
  check(servers->messageText().contains(tools.ready() ? "tylko do odczytu"
                                                      : "sshfs"),
        "the window says what it is for or what it needs");
  pump(300);
  shot(GTK_WIDGET(servers->window()), "44-servers");
  servers->connectTo(SftpPlace{"jan", "nas.invalid", {}, 70000});
  check(!servers->connecting(), "a wrong port is refused");
  servers->hide();
  QString daemon;
  for (const char *at :
       {"/usr/lib/openssh/sftp-server", "/usr/lib/ssh/sftp-server",
        "/usr/libexec/openssh/sftp-server", "/usr/libexec/sftp-server"})
    if (daemon.isEmpty() && QFileInfo(at).isExecutable())
      daemon = at;
  if (!tools.ready() || tools.rootOnly || daemon.isEmpty() ||
      ::access("/dev/fuse", R_OK | W_OK)) {
    std::cout << "gtk ui: no sshfs here, servers skipped\n";
    window.close();
    return;
  }
  {
    QFile file(script);
    check(file.open(QIODevice::WriteOnly), "ssh stand-in");
    file.write("#!/bin/sh\n"
               "a=$(\"$SSH_ASKPASS\" \"jan@nas.invalid's password: \") || exit 255\n"
               "if [ \"$a\" != tajne ]; then\n"
               "  echo 'jan@nas.invalid: Permission denied (password).' >&2; exit 255\n"
               "fi\n"
               "echo $$ > '" + pidFile.toUtf8() + "'\n"
               "exec " + daemon.toUtf8() + "\n");
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
  }
  const auto pid = [&] {
    QFile file(pidFile);
    return file.open(QIODevice::ReadOnly) ? pid_t(file.readAll().trimmed().toInt())
                                          : 0;
  };
  const SftpPlace place{"jan", "nas.invalid", server, 0};
  const auto login = [&](const char *password) {
    waitFor([&] { return dialogOf(servers->window()) != nullptr; },
            "the question for a password");
    pump(200);
    if (password)
      check(servers->answerForTest(password), "a password typed");
  };
  window.trigger("servers");
  servers->connectTo(place);
  check(servers->connecting() && servers->visible(), "connecting");
  login(nullptr);
  shot(GTK_WIDGET(dialogOf(servers->window())), "45-password");
  check(servers->answerForTest("zle"), "a wrong password");
  waitFor([&] { return !servers->connecting(); }, "a wrong password refused");
  check(servers->messageText().contains("odrzucił logowanie") &&
            window.currentDirectory() == server,
        "the reason is shown, the window stays where it was");
  pump(200);
  shot(GTK_WIDGET(servers->window()), "46-refused");
  servers->connectTo(place);
  login("tajne");
  const QString remote = SftpPlaces::root() + "/jan@nas.invalid" + server;
  listed(remote, 4);
  check(!servers->visible() && !servers->connecting(), "connected");
  window.open(remote + "/a.jpg");
  waitFor([&] {
    return window.currentPhoto() == remote + "/a.jpg" &&
           window.primaryView()->imageSize() == QSize(640, 480);
  }, "a photo from the server");
  window.trigger("trashPhoto");
  check(window.statusText().contains("tylko do odczytu") &&
            !window.movingToTrash() && QFileInfo::exists(server + "/a.jpg"),
        "nothing on the server is deleted");
  window.trigger("servers");
  waitFor([&] { return servers->visible(); }, "servers window again");
  servers->connectTo(place); // the folder is open already: no question
  waitFor([&] { return !servers->connecting(); }, "the same connection");
  if (auto *other = dialogOf(servers->window()))
    throw std::runtime_error(
        std::string("no second password; this window is open: ") +
        gtk_window_get_title(other));
  window.trigger("servers");
  pump(300);
  shot(GTK_WIDGET(servers->window()), "47-connected");
  {
    auto *area = content(servers->window());
    auto *row = gtk_list_box_get_row_at_index(
        GTK_LIST_BOX(findType(area, GTK_TYPE_LIST_BOX)), 0);
    check(row && gtk_widget_get_height(findType(area, GTK_TYPE_SCROLLED_WINDOW)) >=
                     gtk_widget_get_height(GTK_WIDGET(row)),
          "a saved server is shown as a whole row");
    // One line on the left and one on the right.
    const auto edges = [&](GtkWidget *widget) {
      graphene_rect_t r;
      check(gtk_widget_compute_bounds(widget, area, &r), "bounds");
      return std::pair(r.origin.x, r.origin.x + r.size.width);
    };
    const auto line = edges(GTK_WIDGET(row));
    std::vector<std::pair<float, float>> fields;
    const std::function<void(GtkWidget *)> look = [&](GtkWidget *w) {
      if (GTK_IS_ENTRY(w))
        fields.push_back(edges(w));
      for (auto *c = gtk_widget_get_first_child(w); c;
           c = gtk_widget_get_next_sibling(c))
        look(c);
    };
    look(area);
    check(fields.size() == 3, "address, port and folder");
    check(std::abs(fields[0].first - line.first) < 0.6 &&
              std::abs(fields[2].first - line.first) < 0.6 &&
              std::abs(fields[1].second - line.second) < 0.6 &&
              std::abs(fields[2].second - line.second) < 0.6,
          qPrintable(QString("the row is as wide as the fields: %1–%2, %3–%4")
                         .arg(line.first).arg(line.second)
                         .arg(fields[0].first).arg(fields[1].second)));
  }
  servers->hide();

  // Duplicates on the server: found without its links, listed, never deleted.
  {
    DuplicatesDialog duplicates(remote, gtkWindow);
    duplicates.present();
    auto *own = dialogOf(gtkWindow);
    duplicates.startForTest();
    waitFor([&] { return !duplicates.active(); }, "duplicates on the server");
    check(duplicates.groupCount() == 1 && duplicates.rowCount() == 4 &&
              duplicates.messageText().startsWith("Program niczego na serwerze"),
          "three copies on the server, no loop");
    duplicates.markSpareForTest();
    check(duplicates.marked().size() == 2, "two spare copies");
    pump(900);
    shot(content(own), "48-server-duplicates");
    QList<GtkWidget *> badges;
    withClass(content(own), "prism-dup-badge", badges);
    check(badges.size() == 3 && gtk_widget_get_width(badges[0]) ==
                                    gtk_widget_get_width(badges[1]),
          "chosen and staying copies are in line");
    QList<GtkWidget *> trash;
    withClass(content(own), "destructive", trash);
    duplicates.askForTest();
    pump(200);
    check(trash.isEmpty() && !dialogOf(own) &&
              duplicates.messageText().contains("tylko do odczytu"),
          "no trash for a server");
    duplicates.exportForTest(here + "/lista.sh");
    waitFor([&] { return dialogOf(own) != nullptr; }, "the commands");
    pump(300);
    auto *commands = dialogOf(own);
    shot(content(commands), "49-server-commands");
    check(duplicates.messageText().contains(here + "/lista.sh") &&
              QFileInfo(here + "/lista.sh").size() > 1000,
          "the list is saved");
    check(press(commands, "Zamknij"), "the commands closed");
    waitFor([&] { return !dialogOf(own); }, "the commands gone");
    duplicates.exportForTest(here + "/lista.sh");
    waitFor([&] { return !duplicates.active(); }, "a second list");
    check(duplicates.messageText().contains("już istnieje") && !dialogOf(own),
          "never over another file");
    check(QDir(server + "/kopie").entryList(QDir::Files).size() == 2,
          "nothing on the server is deleted");
    // Nothing found is not told as "only once" when links were left out.
    duplicates.selectFolderForTest(remote + "/kopie/osobno");
    duplicates.startForTest();
    waitFor([&] { return !duplicates.active(); }, "a folder without copies");
    pump(400);
    shot(content(own), "50-server-no-duplicates");
    QStringList told;
    const std::function<void(GtkWidget *)> read = [&](GtkWidget *w) {
      if (GTK_IS_LABEL(w) && gtk_widget_get_mapped(w))
        told << QString::fromUtf8(gtk_label_get_text(GTK_LABEL(w)));
      for (auto *c = gtk_widget_get_first_child(w); c;
           c = gtk_widget_get_next_sibling(c))
        read(c);
    };
    read(content(own));
    check(duplicates.groupCount() == 0 &&
              told.contains("Pominięto 1 dowiązanie.\nFoldery, do których "
                            "prowadzą dowiązania, przeszukaj osobno."),
          "links that were left out are told with an empty result");
    duplicates.selectFolderForTest(remote);
    // A search that waits for a silent server is left at once.
    ::kill(pid(), SIGSTOP);
    duplicates.startForTest();
    pump(300);
    check(duplicates.active(), "the search waits for the server");
    QElapsedTimer left;
    left.start();
    check(press(own, "Anuluj") && !duplicates.active() && left.elapsed() < 500 &&
              duplicates.canStart() &&
              duplicates.messageText().startsWith("Przerwano"),
          "a waiting search is left at once");
    duplicates.selectFolderForTest(here + "/lokalny");
    duplicates.startForTest();
    waitFor([&] { return !duplicates.active(); }, "a local folder meanwhile");
    check(duplicates.messageText().startsWith("Sprawdzono 1 zdjęcie"),
          "another folder is searched meanwhile");
    ::kill(pid(), SIGCONT);
  }
  std::cout << "gtk ui: duplicates on a server ok\n";

  // The server falls silent in the middle: the window goes on, other folders
  // open, and the list that waits can be left. First sshfs has to forget the
  // folders that the search has just listed.
  pump(3200);
  ::kill(pid(), SIGSTOP);
  window.browse(remote + "/duzo");
  qint64 away = longestAway([&] { return library->waiting(); });
  check(library->waiting(), "a silent server shows the card");
  library->cancelListing();
  window.browse(here + "/lokalny");
  away = std::max(away, longestAway([&] {
    return !library->scanning() && library->count() == 1;
  }));
  check(library->count() == 1, "another folder opens meanwhile");
  window.open(here + "/lokalny/c.jpg");
  away = std::max(away, longestAway([&] {
    return window.currentPhoto() == here + "/lokalny/c.jpg" &&
           window.primaryView()->imageSize() == QSize(640, 480);
  }));
  check(away < 900, qPrintable(QString("the window was held up for %1 ms")
                                   .arg(away)));
  ::kill(pid(), SIGCONT);
  window.browse(remote + "/duzo");
  listed(remote + "/duzo", 3000);
  // Disconnecting a silent server frees what waits for it.
  ::kill(pid(), SIGSTOP);
  window.browse(remote);
  pump(100);
  QElapsedTimer clock;
  clock.start();
  servers->disconnect(remote);
  check(clock.elapsed() < 2000, "disconnecting does not wait for the server");
  waitFor([&] { return window.currentDirectory() == QDir::homePath(); },
          "the window left the server");
  check(!QFileInfo::exists(remote), "disconnected");
  // A bookmark from the server connects again; closing gives it up.
  window.browse(remote);
  check(servers->visible() && servers->connecting(), "a saved path connects");
  login(nullptr);
  servers->cancel();
  waitFor([&] { return !dialogOf(servers->window()); }, "the question left");
  check(!servers->connecting() &&
            servers->messageText().contains("Przerwano łączenie"),
        "connecting was given up");
  // The program ends while the server is silent.
  servers->connectTo(place);
  login("tajne");
  listed(remote, 4);
  ::kill(pid(), SIGSTOP);
  window.browse(remote + "/duzo");
  pump(100);
  clock.restart();
  window.close();
  waitFor([&] { return window.shuttingDown(); }, "server window closed");
  std::cout << "gtk ui: servers ok, longest pause of the window " << away
            << " ms, closed after " << clock.elapsed() << " ms\n";
}
void readmeShot(const QString &photos, const QString &out) {
  PrismWindow window;
  gtk_window_set_default_size(window.window(), 1440, 900);
  window.show();
  waitFor([&] { return gtk_widget_get_mapped(GTK_WIDGET(window.window())); },
          "window mapped");
  window.browse(photos);
  auto *library = window.library();
  waitFor([&] { return !library->scanning() && library->count() > 0; },
          "directory listed");
  window.setLibraryMode(true);
  const auto names = library->names();
  window.open(photos + "/" + names.first());
  const auto view = window.primaryView();
  waitFor([&] { return !view->imageSize().isEmpty() && !view->busy(); },
          "photo decoded");
  pump(2500);
  shots = QFileInfo(out).absolutePath();
  QDir().mkpath(shots);
  shot(content(window.window()), QFileInfo(out).completeBaseName());
  window.close();
}
long rssKiB() {
  // Return freed heap pages first: measure what is held, not fragmentation.
#if defined(__GLIBC__)
  malloc_trim(0);
#endif
  QFile status("/proc/self/status");
  if (!status.open(QIODevice::ReadOnly))
    return -1;
  for (const auto &line : status.readAll().split('\n'))
    if (line.startsWith("VmRSS:"))
      return line.mid(6).trimmed().split(' ').value(0).toLong();
  return -1;
}
// Runs the main loop until `done`, recording the longest single dispatch: a
// stall the user would feel as a frozen window.
qint64 longestStall = 0;
QString stallPhase;
void runUntil(const std::function<bool()> &done, const char *what,
              int timeout = 60000) {
  const qint64 before = longestStall;
  longestStall = 0;
  QElapsedTimer total, step;
  total.start();
  while (!done() && total.elapsed() < timeout) {
    step.start();
    while (g_main_context_iteration(nullptr, FALSE)) {
      longestStall = std::max(longestStall, step.elapsed());
      step.start();
    }
    g_usleep(1000);
  }
  if (longestStall >= 100)
    std::cout << "  stall " << longestStall << " ms during: " << what << "\n";
  longestStall = std::max(before, longestStall);
  if (!done())
    throw std::runtime_error(std::string("timeout: ") + what);
}
int stress(const QString &work, int rounds) {
  // 24 Mpx with noise: realistic decode and PNG sizes, nothing compresses away.
  const QString big = work + "/big.jpg", small = work + "/small.jpg";
  vips::VImage::gaussnoise(6000, 4000,
                           vips::VImage::option()->set("mean", 128.0)->set(
                               "sigma", 40.0))
      .bandjoin({vips::VImage::gaussnoise(6000, 4000),
                 vips::VImage::gaussnoise(6000, 4000)})
      .cast(VIPS_FORMAT_UCHAR)
      .copy(vips::VImage::option()->set("interpretation",
                                        VIPS_INTERPRETATION_sRGB))
      .jpegsave(big.toUtf8().constData(), vips::VImage::option()->set("Q", 90));
  solid(small, 1600, 1200, {180, 150, 90});
  PrismWindow window;
  window.show();
  runUntil([&] { return gtk_widget_get_mapped(GTK_WIDGET(window.window())); },
           "window mapped");
  const auto view = window.primaryView();
  QList<long> rss;
  const QString only = qEnvironmentVariable("PRISM_STRESS_ONLY");
  const bool doCopy = only.isEmpty() || only == "copy",
             doExport = only.isEmpty() || only == "export";
  for (int round = 0; round < rounds; ++round) {
    window.open(small);
    runUntil([&] { return window.currentPhoto() == small && !view->busy(); },
             "small photo");
    window.open(big);
    runUntil([&] {
      return window.currentPhoto() == big && !view->busy() &&
             view->imageSize() == QSize(6000, 4000);
    }, "big photo");
    pump(200);
    const long opened = rssKiB();
    if (doCopy) {
      window.trigger("copyImage");
      runUntil([&] {
        return !window.copyingToClipboard() &&
               window.statusText().startsWith("Skopiowano do schowka:");
      }, "clipboard copy");
    }
    pump(200);
    const long copied = rssKiB();
    if (doExport) {
      const QString target = work + QString("/export-%1.jpg").arg(round);
      window.exportTo(target);
      runUntil([&] {
        return !window.exporting() &&
               window.statusText().startsWith("Wyeksportowano kopię:");
      }, "export");
      QFile::remove(target);
    }
    pump(200);
    rss.append(rssKiB());
    std::cout << "round " << round + 1 << ": RSS after open " << opened / 1024
              << " MiB, after copy " << copied / 1024 << " MiB, after export "
              << rss.last() / 1024 << " MiB, longest stall " << longestStall
              << " ms\n";
    if (round == 0)
      longestStall = 0; // first GL frame, window mapping: measured above
  }
  window.close();
  pump(200);
  // The first half warms bounded caches (previews, tiles, thumbnails); the
  // second half must stay flat. Averages smooth out allocator noise.
  auto average = [&](int from, int count) {
    long sum = 0;
    for (int i = from; i < from + count; ++i)
      sum += rss.at(i);
    return sum / std::max(1, count);
  };
  const int n = int(rss.size()), window3 = std::min(3, n);
  const long growth = average(n - window3, window3) -
                      average(std::max(0, n / 2 - 1), window3);
  std::cout << "stress: growth over the second half " << growth / 1024
            << " MiB, longest stall " << longestStall << " ms\n";
  // The first round includes the first GL frame (shader compilation when the
  // driver's cache is cold); every later round must keep the window fluid.
  return growth < 64 * 1024 && longestStall < 250 ? 0 : 1;
}
} // namespace

// Runs xdotool while this process keeps handling events: the drag source and
// the drop target both live here.
bool xdotool(const QStringList &args) {
  std::vector<QByteArray> bytes{"xdotool"};
  for (const auto &a : args)
    bytes.push_back(a.toUtf8());
  std::vector<char *> argv;
  for (auto &b : bytes)
    argv.push_back(b.data());
  argv.push_back(nullptr);
  GPid pid = 0;
  GError *error = nullptr;
  if (!g_spawn_async(nullptr, argv.data(), nullptr,
                     GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD),
                     nullptr, nullptr, &pid, &error)) {
    g_clear_error(&error);
    return false;
  }
  int status = 0;
  QElapsedTimer timer;
  timer.start();
  while (waitpid(pid, &status, WNOHANG) == 0) {
    if (timer.elapsed() > 30000) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      return false;
    }
    pump(10);
  }
  g_spawn_close_pid(pid);
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
// Real pointer drags on X11 (see the header): click, drag to a folder in the
// list and in the thumbnails, drag onto a photo row, a group drag and the
// overwrite question, drag onto the photo.
int xdotoolDrag(const QString &photos) {
  PrismWindow window;
  window.show();
  auto *gtkWindow = window.window();
  waitFor([&] { return gtk_widget_get_mapped(GTK_WIDGET(gtkWindow)); }, "window mapped");
  auto *display = gtk_widget_get_display(GTK_WIDGET(gtkWindow));
  using Xid = unsigned long (*)(GdkSurface *);
  auto xidOf = reinterpret_cast<Xid>(dlsym(RTLD_DEFAULT, "gdk_x11_surface_get_xid"));
  if (QString(G_OBJECT_TYPE_NAME(display)) != "GdkX11Display" || !xidOf) {
    std::cout << "xdotool drag: needs an X11 display, skipped\n";
    return 77;
  }
  const QString wid =
      QString::number(xidOf(gtk_native_get_surface(GTK_NATIVE(gtkWindow))));
  pump(500);
  window.browse(photos);
  auto *library = window.library();
  try {
    waitFor([&] { return !library->scanning() && library->count() == 6; }, "listed");
  } catch (const std::exception &) {
    std::cerr << "listed: scanning=" << library->scanning() << " dir="
              << window.currentDirectory().toStdString() << " names="
              << library->names().join('|').toStdString() << "\n";
    throw;
  }
  window.setLibraryMode(false);
  pump(500);
  const QString target = photos + "/Cel", red = photos + "/red.jpg",
                green = photos + "/green.jpg", blue = photos + "/blue.jpg";
  auto spot = [&](const QString &path) {
    double rx = 0, ry = 0, sx = 0, sy = 0;
    waitFor([&] { return dropPoint(window, path, &rx, &ry); }, "row on screen");
    graphene_point_t in = Gx::point(float(rx), float(ry)), out;
    check(gtk_widget_compute_point(content(gtkWindow), GTK_WIDGET(gtkWindow), &in, &out),
          "row maps to the window");
    gtk_native_get_surface_transform(GTK_NATIVE(gtkWindow), &sx, &sy);
    return QPoint(int(out.x + sx), int(out.y + sy));
  };
  auto at = [&](QPoint p) {
    return QStringList{"mousemove", "--window", wid, QString::number(p.x()),
                       QString::number(p.y())};
  };
  auto drag = [&](QPoint from, QPoint to) {
    QStringList args = at(from);
    args << "sleep" << "0.3" << "mousedown" << "1" << "sleep" << "0.2";
    for (int step = 1; step <= 6; ++step)
      args << at(from + QPoint(0, 4 * step)) << "sleep" << "0.05";
    args << at(to) << "sleep" << "0.4" << at(to + QPoint(3, 1)) << "sleep" << "0.4"
         << "mouseup" << "1";
    check(xdotool(args), "xdotool drag ran");
    pump(600);
  };
  auto click = [&](QPoint p, bool control = false) {
    QStringList args = at(p);
    args << "sleep" << "0.2";
    if (control)
      args << "keydown" << "ctrl";
    args << "click" << "1";
    if (control)
      args << "keyup" << "ctrl";
    check(xdotool(args), "xdotool click ran");
    pump(400);
  };
  auto copied = [&](const QString &status) {
    waitFor([&] { return !window.copyingToFolder() && window.statusText() == status; },
            "copy status");
  };

  click(spot(green));
  waitFor([&] { return window.currentPhoto() == green; }, "a plain click opens the photo");
  std::cout << "xdotool drag: click opens a photo\n";

  drag(spot(red), spot(target));
  copied("Skopiowano do „Cel”: 1 nowy plik.");
  check(bytesOf(target + "/red.jpg") == bytesOf(red), "dragged copy is byte-identical");
  check(window.currentPhoto() == green, "the drag did not open the dragged photo");
  std::cout << "xdotool drag: list row onto a folder copies\n";

  drag(spot(red), spot(blue));
  pump(800);
  check(window.currentPhoto() == green && !dialogOf(gtkWindow) &&
            QDir(target).entryList(QDir::Files).size() == 1,
        "a drop on a photo row does nothing");
  std::cout << "xdotool drag: drop on a photo row is refused\n";

  solid(target + "/green.jpg", 32, 32, {1, 2, 3});
  const QByteArray kept = bytesOf(target + "/green.jpg");
  library->selectRows({});
  click(spot(red), true);
  click(spot(green), true);
  check(library->selectedFiles().size() == 2, "Ctrl+click selects two photos");
  drag(spot(green), spot(target));
  waitFor([&] { return dialogOf(gtkWindow) != nullptr; }, "overwrite question");
  QString details;
  std::function<void(GtkWidget *)> collect = [&](GtkWidget *w) {
    if (GTK_IS_LABEL(w))
      details += QString::fromUtf8(gtk_label_get_text(GTK_LABEL(w))) + "\n";
    for (auto *c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c))
      collect(c);
  };
  collect(GTK_WIDGET(dialogOf(gtkWindow)));
  check(details.contains("green.jpg — w folderze") &&
            details.contains("red.jpg — identyczna zawartość"),
        "the group drag carried both photos");
  check(press(dialogOf(gtkWindow), "Anuluj"), "cancel");
  check(bytesOf(target + "/green.jpg") == kept, "Anuluj keeps the file");
  std::cout << "xdotool drag: group drag asks before overwriting\n";

  window.setLibraryMode(true);
  pump(800);
  library->selectRows({});
  drag(spot(blue), spot(target));
  copied("Skopiowano do „Cel”: 1 nowy plik.");
  check(bytesOf(target + "/blue.jpg") == bytesOf(blue), "thumbnail drag copies");
  std::cout << "xdotool drag: thumbnail onto a folder copies\n";

  graphene_rect_t b;
  double sx = 0, sy = 0;
  check(gtk_widget_compute_bounds(window.primaryView()->widget(), GTK_WIDGET(gtkWindow), &b),
        "photo bounds");
  gtk_native_get_surface_transform(GTK_NATIVE(gtkWindow), &sx, &sy);
  drag(spot(blue), QPoint(int(b.origin.x + b.size.width / 2 + sx),
                          int(b.origin.y + b.size.height / 2 + sy)));
  waitFor([&] { return window.currentPhoto() == blue; }, "drop on the photo opens it");
  std::cout << "xdotool drag: drop on the photo opens it\n";
  check(noTemporaries(target), "no temporary files");
  window.close();
  pump(200);
  std::cout << "xdotool drag: ok\n";
  return 0;
}

int main(int argc, char **argv) {
  if (const int answered = AskPass::answerSsh(argc, argv); answered >= 0)
    return answered; // started by ssh, see serverScenario()
  // Never touch the user's own preferences, favourites or caches.
  QTemporaryDir home;
  if (!home.isValid())
    return 2;
  for (const char *name : {"data", "config", "cache", "photos/Wakacje", "work"})
    QDir().mkpath(home.path() + "/" + name);
  qputenv("XDG_DATA_HOME", (home.path() + "/data").toUtf8());
  qputenv("XDG_CONFIG_HOME", (home.path() + "/config").toUtf8());
  qputenv("PRISM_SFTP_DIR", (home.path() + "/polaczenia").toUtf8());
  // The GPU driver's compiled-shader cache stays where it normally is: a
  // cold cache would add a one-time compile stall that users do not see.
  const QString userCache = qEnvironmentVariableIsEmpty("XDG_CACHE_HOME")
                                ? QDir::homePath() + "/.cache"
                                : qEnvironmentVariable("XDG_CACHE_HOME");
  if (qEnvironmentVariableIsEmpty("__GL_SHADER_DISK_CACHE_PATH"))
    qputenv("__GL_SHADER_DISK_CACHE_PATH", (userCache + "/nvidia").toUtf8());
  if (qEnvironmentVariableIsEmpty("MESA_SHADER_CACHE_DIR"))
    qputenv("MESA_SHADER_CACHE_DIR", (userCache + "/mesa_shader_cache").toUtf8());
  qputenv("XDG_CACHE_HOME", (home.path() + "/cache").toUtf8());
  qputenv("PRISM_LANGUAGE", "pl");
  // Videos decode as in the program: NVIDIA first (the same ranks as main).
  VideoPlayer::applyDecoderRanks();
  qunsetenv("PRISM_UI_OPACITY");
  if (qEnvironmentVariableIsEmpty("GSK_RENDERER"))
    qputenv("GSK_RENDERER", "gl");
  QString readmePhotos, readmeOut;
  int stressRounds = 0;
  bool pointerDrags = false, turningOnly = false, serversOnly = false;
  for (int i = 1; i < argc; ++i)
    if (QString(argv[i]) == "--turning")
      turningOnly = true;
    else if (QString(argv[i]) == "--servers")
      serversOnly = true;
  for (int i = 1; i < argc; ++i)
    if (QString(argv[i]) == "--xdotool-drag")
      pointerDrags = true;
  for (int i = 1; i + 1 < argc; ++i)
    if (QString(argv[i]) == "--stress")
      stressRounds = std::max(1, QString(argv[i + 1]).toInt());
  for (int i = 1; i + 2 < argc; ++i)
    if (QString(argv[i]) == "--readme-shot") {
      readmePhotos = QString::fromLocal8Bit(argv[i + 1]);
      readmeOut = QString::fromLocal8Bit(argv[i + 2]);
      qputenv("PRISM_LANGUAGE", "en");
    }
  for (int i = 1; i + 1 < argc; ++i)
    if (QString(argv[i]) == "--screenshots") {
      shots = QString::fromLocal8Bit(argv[i + 1]);
      QDir().mkpath(shots);
    }
  g_set_prgname("ky-prism");
  QCoreApplication app(argc, argv);
  QCoreApplication::setApplicationName("ky-prism");
  if (!gtk_init_check()) {
    std::cout << "gtk ui: no display, skipped\n";
    return 77;
  }
  if (VIPS_INIT(argv[0]))
    return 2;
  vips_cache_set_max(0);
  int result = 0;
  try {
    if (stressRounds) {
      PrismLanguage::initialize();
      Theme::install();
      result = stress(home.path() + "/work", stressRounds);
      Theme::shutdown();
      NvjpegBackend::shutdown();
      Document::clearSharedPreviews();
      vips_shutdown();
      return result;
    }
    if (pointerDrags) {
      PrismLanguage::initialize();
      Theme::install();
      const QString photos = home.path() + "/photos";
      QDir().mkpath(photos + "/Cel");
      solid(photos + "/red.jpg", 640, 480, {200, 40, 30});
      solid(photos + "/green.jpg", 640, 480, {30, 160, 60});
      solid(photos + "/blue.jpg", 320, 200, {20, 60, 190});
      solid(photos + "/IMG_2.jpg", 800, 600, {120, 120, 120});
      result = xdotoolDrag(photos);
      Theme::shutdown();
      NvjpegBackend::shutdown();
      Document::clearSharedPreviews();
      vips_shutdown();
      return result;
    }
    if (turningOnly || serversOnly) {
      PrismLanguage::initialize();
      Theme::install();
      if (turningOnly)
        turningScenario(home.path() + "/work");
      if (serversOnly)
        serverScenario(home.path() + "/work");
      Theme::shutdown();
      NvjpegBackend::shutdown();
      Document::clearSharedPreviews();
      vips_shutdown();
      return 0;
    }
    if (!readmePhotos.isEmpty()) {
      PrismLanguage::initialize();
      Theme::install();
      readmeShot(readmePhotos, readmeOut);
      pump(200);
      Theme::shutdown();
      NvjpegBackend::shutdown();
      Document::clearSharedPreviews();
      vips_shutdown();
      return 0;
    }
    const QString photos = home.path() + "/photos";
    solid(photos + "/red.jpg", 640, 480, {200, 40, 30});
    solid(photos + "/green.jpg", 640, 480, {30, 160, 60});
    solid(photos + "/blue.png", 320, 200, {20, 60, 190});
    solid(photos + "/IMG_2.jpg", 800, 600, {120, 120, 120});
    solid(photos + "/IMG_10.jpg", 1600, 1200, {180, 150, 90});
    solid(photos + "/żółć [#].jpg", 300, 300, {240, 220, 40});
    solid(photos + "/.hidden.jpg", 64, 64, {0, 0, 0});
    solid(photos + "/Wakacje/plaża.jpg", 400, 300, {90, 170, 220});
    {
      QFile notes(photos + "/notes.txt");
      check(notes.open(QIODevice::WriteOnly), "fixture");
      notes.write("not a photograph");
    }
    PrismLanguage::initialize();
    Theme::install();
    scenario(photos, home.path() + "/config", home.path() + "/work");
    closeWhileTrashAsked(home.path() + "/work");
    videoScenario(home.path() + "/work");
    turningScenario(home.path() + "/work");
    serverScenario(home.path() + "/work");
    // Repeated construction/destruction: no worker or widget outlives a window.
    for (int i = 0; i < 3; ++i) {
      PrismWindow window;
      window.show();
      window.browse(photos);
      window.open(photos + (i % 2 ? "/red.jpg" : "/IMG_10.jpg"));
      pump(i * 60);
    }
    pump(100);
    check(Dialogs::openShells() == 0, "every dialog window was destroyed");
    Theme::shutdown();
    std::cout << "gtk ui: ok\n";
  } catch (const std::exception &e) {
    std::cerr << "gtk ui: " << e.what() << '\n';
    result = 1;
  }
  NvjpegBackend::shutdown();
  Document::clearSharedPreviews();
  vips_shutdown();
  return result;
}

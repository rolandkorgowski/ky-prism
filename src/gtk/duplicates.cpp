#include "duplicates.h"
#include "dialogs.h"
#include "duplicate_list.h"
#include "file_ops_core.h"
#include "folder_job.h"
#include "icons.h"
#include "path_probe.h"
#include "sftp_place.h"
#include "theme.h"
#include "thumbnail_cache.h"
#include "ui_text.h"
#include <QDateTime>
#include <QDir>
#include <QFutureWatcher>
#include <QStandardPaths>
#include <QThreadPool>
#include <QtConcurrent>
#include <algorithm>
#include <cmath>
#include <set>
#include <vector>

namespace {
struct Group {
  DuplicateGroup data;
  QSet<QString> marked; // for the trash; never all of data.paths
  qsizetype spare() const { return data.paths.size() - 1; }
};
using GroupPtr = std::shared_ptr<Group>;
struct SearchResult {
  DuplicateScan scan;
  QString error;
  bool cancelled = false;
};
// What was found on the disk of the files about to be moved.
struct LookResult {
  QStringList changed;
  QString error;
  bool cancelled = false;
};
struct SaveResult {
  DuplicateList::Written written;
  QString path, error, trial, real; // the commands for a server
  bool cancelled = false;
};
struct MoveResult {
  TrashReport report;
  QStringList gone; // moved, or no longer what was read
};
QString sizeText(qint64 bytes) {
  if (bytes < 1024)
    return QString("%1 B").arg(bytes);
  const double kib = double(bytes) / 1024.0;
  if (kib < 1024)
    return QString("%1 KiB").arg(kib, 0, 'f', kib < 10 ? 1 : 0);
  if (kib < 1024 * 1024)
    return QString("%1 MiB").arg(kib / 1024, 0, 'f', 1);
  return QString("%1 GiB").arg(kib / 1024 / 1024, 0, 'f', 2);
}
// 1234567 → 1 234 567
QString exact(qint64 bytes) {
  QString digits = QString::number(bytes);
  for (qsizetype i = digits.size() - 3; i > 0; i -= 3)
    digits.insert(i, QChar(0x00a0));
  return digits;
}
// "3 (1.2 MiB)", or "0".
QString amount(const DuplicateCount &count) {
  return count.copies ? QString("%1 (%2)").arg(count.copies).arg(sizeText(count.bytes))
                      : QString("0");
}
QString folderOf(const QString &path) {
  return path.left(std::max<qsizetype>(1, path.lastIndexOf('/')));
}
// As the user knows it: on a server "jan@nas:/srv/foto".
QString shownPath(const QString &path) {
  const auto remote = SftpPlaces::remote(path);
  return remote ? remote->text() : path;
}
QString nameOf(const QString &path) {
  return path.mid(path.lastIndexOf('/') + 1);
}
GdkTexture *textureOf(const QImage &image) {
  auto *keep = new QImage(image.format() == QImage::Format_RGBA8888
                              ? image
                              : image.convertToFormat(QImage::Format_RGBA8888));
  GBytes *bytes = g_bytes_new_with_free_func(
      keep->constBits(), gsize(keep->sizeInBytes()),
      +[](gpointer data) { delete static_cast<QImage *>(data); }, keep);
  auto *texture =
      gdk_memory_texture_new(keep->width(), keep->height(), GDK_MEMORY_R8G8B8A8,
                             bytes, gsize(keep->bytesPerLine()));
  g_bytes_unref(bytes);
  return texture;
}
bool animationsOn() {
  gboolean on = TRUE;
  if (auto *settings = gtk_settings_get_default())
    g_object_get(settings, "gtk-enable-animations", &on, nullptr);
  return on;
}
// One line of the list; its widgets are reused while the list scrolls.
struct Row {
  GtkWidget *reveal = nullptr, *content = nullptr;
  GtkWidget *head = nullptr, *picture = nullptr, *title = nullptr,
            *subtitle = nullptr, *spare = nullptr;
  GtkWidget *file = nullptr, *check = nullptr, *name = nullptr,
            *folder = nullptr, *date = nullptr, *badge = nullptr;
  GroupPtr group;
  QString path; // empty: the heading of the group
  GdkTexture *texture = nullptr;
  ThumbnailSlot thumb;
  ~Row() { g_clear_object(&texture); }
};
constexpr int risingRows = 10;
} // namespace

struct PrismCopy {
  GObject parent;
  GroupPtr *group;
  QString *path;
};
struct PrismCopyClass {
  GObjectClass parent;
};
G_DEFINE_TYPE(PrismCopy, prism_copy, G_TYPE_OBJECT)
static void prism_copy_init(PrismCopy *self) {
  self->group = new GroupPtr;
  self->path = new QString;
}
static void prism_copy_class_init(PrismCopyClass *type) {
  G_OBJECT_CLASS(type)->finalize = [](GObject *object) {
    auto *self = reinterpret_cast<PrismCopy *>(object);
    delete self->group;
    delete self->path;
    G_OBJECT_CLASS(prism_copy_parent_class)->finalize(object);
  };
}

struct DuplicatesDialog::Impl : QObject {
  enum State { Idle, Searching, Checking, Moving, Saving };
  DuplicatesDialog *q = nullptr;
  Dialogs::Shell s;
  QThreadPool pool;
  FolderJob<SearchResult> search; // can be left: a server may never answer
  QFutureWatcher<LookResult> look;
  QFutureWatcher<MoveResult> move;
  QFutureWatcher<SaveResult> saving;
  std::shared_ptr<std::atomic_bool> token =
      std::make_shared<std::atomic_bool>(false);
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);
  ThumbnailCache cache;
  GtkWidget *folder = nullptr, *choose = nullptr, *start = nullptr,
            *pages = nullptr, *art = nullptr, *phase = nullptr,
            *summary = nullptr, *photos = nullptr, *videos = nullptr,
            *notice = nullptr, *markAll = nullptr, *unmark = nullptr,
            *list = nullptr, *emptyTitle = nullptr, *emptyText = nullptr,
            *progress = nullptr, *message = nullptr, *remove = nullptr,
            *exporting = nullptr, *cancel = nullptr;
  GListStore *store = nullptr;
  GtkSingleSelection *selection = nullptr;
  std::vector<GroupPtr> groups;
  std::set<Row *> bound;
  QString root;
  State state = Idle;
  bool settling = false, stopped = false, closing = false;
  bool slow = false; // looking at the files takes long enough to be told
  bool remote = false; // on an SSH server: nothing is deleted there
  bool linksUnknown = false;
  int links = 0;
  // What the totals leave out: places the search could not read, and copies
  // that changed after it.
  int unread = 0, outdated = 0;
  DuplicateSummary marked;
  // What the question is about; exactly this is moved after a yes.
  QList<DuplicateGroup> askedGroups;
  QSet<QString> asked;
  // Animation while working: one frame callback, none at rest.
  guint tick = 0;
  gint64 lastFrame = 0, risingUntil = 0;
  double beat = 0, pulsed = 0, wanted = -1, shown = 0;

  Impl() : cache(this) {}

  // ------------------------------------------------------------ motion ---
  static gboolean frame(GtkWidget *, GdkFrameClock *clock, gpointer data) {
    auto *self = static_cast<Impl *>(data);
    const gint64 now = gdk_frame_clock_get_frame_time(clock);
    const double passed =
        self->lastFrame ? std::min(0.1, double(now - self->lastFrame) / 1e6) : 0;
    self->lastFrame = now;
    const bool moving = animationsOn();
    if (moving)
      self->beat += passed;
    self->pulsed += passed;
    auto *bar = GTK_PROGRESS_BAR(self->progress);
    if (self->wanted < 0) {
      if (self->pulsed > 0.09) {
        gtk_progress_bar_pulse(bar);
        self->pulsed = 0;
      }
    } else {
      self->shown += (self->wanted - self->shown) *
                     (moving ? 1 - std::exp(-passed * 9) : 1);
      gtk_progress_bar_set_fraction(bar, std::clamp(self->shown, 0.0, 1.0));
    }
    if (self->state == Searching && moving)
      gtk_widget_queue_draw(self->art);
    return G_SOURCE_CONTINUE;
  }
  void work(State what) {
    state = what;
    wanted = what == Searching ? -1 : 0;
    shown = beat = pulsed = 0;
    lastFrame = 0;
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress), 0);
    gtk_widget_set_visible(progress, TRUE);
    if (!tick)
      tick = gtk_widget_add_tick_callback(progress, frame, this, nullptr);
    update();
  }
  void rest() {
    state = Idle;
    if (tick)
      gtk_widget_remove_tick_callback(progress, tick);
    tick = 0;
    gtk_widget_set_visible(progress, FALSE);
    update();
  }
  // Two photographs slide over each other; a light runs along them when they
  // meet.
  void paintArt(cairo_t *cr, int w, int h, const GdkRGBA &ink) const {
    const auto accent = Theme::rgba(Theme::palette().accent);
    const double wave = 0.5 + 0.5 * std::cos(beat * 2 * G_PI / 2.6);
    const double meet = std::pow(1 - wave, 3);
    Painter p(cr);
    p.translate(w / 2.0, h / 2.0);
    const auto card = [&](double x, double y, double turn, double strength) {
      p.save();
      p.translate(x, y);
      p.rotate(turn);
      p.setPen(withAlpha(ink, 0.55 * strength), 1.6);
      p.setBrush(Theme::rgba(Theme::palette().background));
      p.roundedRect(-52, -38, 104, 76, 9);
      p.setBrush(withAlpha(accent, 0.10 + 0.22 * meet));
      p.roundedRect(-52, -38, 104, 76, 9);
      p.noPen();
      p.setBrush(withAlpha(ink, 0.45 * strength));
      p.circle(24, -14, 8);
      p.polygon({-42, 28, -14, -8, 6, 16, 16, 6, 42, 28});
      p.restore();
    };
    card(-6 - 60 * wave, -5, -5 * wave, 0.8);
    card(6 + 60 * wave, 5, 5 * wave, 1.0);
    if (meet > 0.02) {
      p.setPen(withAlpha(accent, meet), 2.4);
      p.noBrush();
      const double grow = 8 * meet;
      p.roundedRect(-60 - grow, -45 - grow, 120 + 2 * grow, 90 + 2 * grow, 14);
    }
  }

  // -------------------------------------------------------------- texts ---
  void say(const QString &text) { Ui::text(message, text); }
  static QString groupsText(int groups) {
    return Ui::tr(Ui::counted(groups, "w %1 grupie", "w %1 grupach",
                              "w %1 grupach"));
  }
  // What the search did not look into: said also when it found nothing.
  QStringList leftOut() const {
    QStringList left;
    if (links)
      left << Ui::counted(links, "Pominięto %1 dowiązanie.",
                          "Pominięto %1 dowiązania.", "Pominięto %1 dowiązań.")
           << "Foldery, do których prowadzą dowiązania, przeszukaj osobno.";
    if (unread)
      left << Ui::counted(unread,
                          "Pominięto %1 miejsce: brak dostępu albo plik "
                          "zmieniał się w trakcie.",
                          "Pominięto %1 miejsca: brak dostępu albo pliki "
                          "zmieniały się w trakcie.",
                          "Pominięto %1 miejsc: brak dostępu albo pliki "
                          "zmieniały się w trakcie.");
    return left;
  }
  // The totals are counted from the groups on the list, nothing else.
  void describeSummary() {
    if (groups.empty())
      return;
    DuplicateSummary found;
    for (const auto &group : groups)
      found.add(group->data, group->spare());
    const auto set = [](GtkWidget *label, const QString &text) {
      gtk_label_set_text(GTK_LABEL(label), Gx::u8(text).constData());
    };
    set(summary,
        Ui::tr(Ui::counted(found.all.copies, "%1 duplikat", "%1 duplikaty",
                           "%1 duplikatów")) +
            " • " + sizeText(found.all.bytes) + " • " +
            groupsText(found.all.groups));
    const auto kind = [&](GtkWidget *label, const char *name,
                          const DuplicateCount &count) {
      set(label, Ui::tr(name) + ": " + amount(count));
      Gx::setClass(label, "none", !count.copies);
      gtk_widget_set_tooltip_text(
          label,
          count.copies
              ? Gx::u8(Ui::tr(name) + ": " + QString::number(count.copies) + " " +
                       groupsText(count.groups) + ", " +
                       Ui::tr("dokładnie %1 B").arg(exact(count.bytes)))
                    .constData()
              : nullptr);
    };
    kind(photos, "Zdjęcia", found.photos);
    kind(videos, "Filmy", found.videos);
    gtk_widget_set_tooltip_text(
        summary, Gx::u8(Ui::tr("Duplikat to kopia ponad tę jedną, która zostaje "
                               "w grupie.") +
                        " " + Ui::tr("Razem dokładnie %1 B.")
                                  .arg(exact(found.all.bytes)))
                     .constData());
    QStringList left;
    for (const auto &text : leftOut())
      left << Ui::tr(text);
    if (remote)
      left << Ui::tr(linksUnknown
                         ? "Program sshfs w tym systemie nie odróżnia dowiązań "
                           "od plików, więc mogą być wśród duplikatów."
                         : "Twarde dowiązania serwer pokazuje jak osobne pliki, "
                           "więc mogą być wśród duplikatów.");
    if (outdated)
      left << Ui::tr(Ui::counted(
          outdated,
          "%1 plik zmienił się lub zniknął od wyszukiwania i nie jest liczony.",
          "%1 pliki zmieniły się lub zniknęły od wyszukiwania i nie są liczone.",
          "%1 plików zmieniło się lub zniknęło od wyszukiwania i nie jest "
          "liczonych."));
    set(notice, left.join(' '));
    gtk_widget_set_visible(notice, !left.isEmpty());
  }
  // Looking at the files is over at once, unless the disk is slow.
  bool calmState() const {
    return state == Idle || ((state == Checking || state == Saving) && !slow);
  }
  void update() {
    const bool idle = calmState() && !settling && !stopped;
    const bool any = marked.all.copies > 0;
    gtk_widget_set_sensitive(choose, idle);
    gtk_widget_set_sensitive(start, idle && !root.isEmpty());
    gtk_widget_set_sensitive(markAll, idle && !groups.empty());
    gtk_widget_set_sensitive(unmark, idle && any);
    gtk_widget_set_sensitive(list, idle);
    gtk_widget_set_sensitive(remove, idle && any);
    gtk_widget_set_visible(remove, !remote);
    gtk_widget_set_sensitive(exporting, idle && !groups.empty());
    Gx::setClass(exporting, "suggested", remote && any);
    Ui::text(Ui::buttonLabel(exporting),
             remote && any ? QString("Eksportuj &listę: %1 (%2)")
                                 .arg(marked.all.copies)
                                 .arg(sizeText(marked.all.bytes))
                           : QString("Eksportuj &listę…"));
    gtk_widget_set_sensitive(cancel, TRUE);
    // One emphasised button at a time: first the search, then the trash.
    Gx::setClass(start, "suggested", groups.empty());
    Ui::text(Ui::buttonLabel(start),
             groups.empty() ? "&Szukaj" : "&Szukaj ponownie");
    Gx::setClass(remove, "armed", any);
    Ui::text(Ui::buttonLabel(cancel), calmState() ? "Z&amknij" : "&Anuluj");
    Ui::text(Ui::buttonLabel(remove),
             any ? QString("Do &kosza: %1 (%2)")
                       .arg(marked.all.copies)
                       .arg(sizeText(marked.all.bytes))
                 : QString("Do &kosza"));
  }
  void count() {
    marked = {};
    for (const auto &group : groups)
      marked.add(group->data, group->marked.size());
    describeSummary();
    update();
  }
  void showPage(const char *name) {
    gtk_stack_set_visible_child_name(GTK_STACK(pages), name);
  }

  // --------------------------------------------------------------- rows ---
  void describe(Row *row) {
    if (!row->group)
      return;
    const auto &group = *row->group;
    const bool heading = row->path.isEmpty();
    gtk_widget_set_visible(row->head, heading);
    gtk_widget_set_visible(row->file, !heading);
    if (heading) {
      gtk_label_set_text(
          GTK_LABEL(row->title),
          Gx::u8(Ui::tr(group.data.video ? "Film" : "Zdjęcie") + " • " +
                 Ui::tr(Ui::counted(int(group.data.paths.size()),
                                    "%1 identyczna kopia",
                                    "%1 identyczne kopie",
                                    "%1 identycznych kopii")) +
                 " • " + Ui::tr(QString("po %1").arg(sizeText(group.data.size))))
              .constData());
      gtk_label_set_text(GTK_LABEL(row->subtitle),
                         Gx::u8(group.data.name).constData());
      const bool all = group.marked.size() >= group.spare();
      Ui::text(Ui::buttonLabel(row->spare),
               all ? "Odznacz" : "Zaznacz zbędne");
      return;
    }
    const auto index = group.data.paths.indexOf(row->path);
    const bool marked = group.marked.contains(row->path);
    const QString folder = folderOf(row->path);
    QString place = folder == root ? Ui::tr("wybrany katalog")
                    : folder.startsWith(root + "/")
                        ? folder.mid(root.size() + 1)
                        : folder;
    gtk_label_set_text(GTK_LABEL(row->name),
                       Gx::u8(nameOf(row->path)).constData());
    gtk_label_set_text(GTK_LABEL(row->folder), Gx::u8(place).constData());
    gtk_label_set_text(
        GTK_LABEL(row->date),
        Gx::u8(QDateTime::fromMSecsSinceEpoch(
                   group.data.stamps.value(index).modified())
                   .toString("yyyy-MM-dd HH:mm"))
            .constData());
    gtk_widget_set_tooltip_text(row->file,
                                Gx::u8(shownPath(row->path)).constData());
    gtk_check_button_set_active(GTK_CHECK_BUTTON(row->check), marked);
    const auto badge = Ui::tr(!marked  ? "zostaje"
                              : remote ? "do usunięcia"
                                       : "do kosza");
    gtk_label_set_text(GTK_LABEL(row->badge), Gx::u8(badge).constData());
    // As wide for every caption: dates and folders stay in one line.
    gtk_label_set_width_chars(GTK_LABEL(row->badge), remote ? 12 : 9);
    Gx::setClass(row->file, "marked", marked);
    gtk_accessible_update_property(
        GTK_ACCESSIBLE(row->file), GTK_ACCESSIBLE_PROPERTY_LABEL,
        Gx::u8(nameOf(row->path) + ", " + place + ", " + badge).constData(), -1);
  }
  void describeGroup(const GroupPtr &group) {
    for (auto *row : bound)
      if (row->group == group)
        describe(row);
  }
  void describeAll() {
    for (auto *row : bound)
      describe(row);
  }
  void requestPicture(Row *row) {
    if (stopped || !row->group || !row->path.isEmpty() ||
        row->group->data.paths.isEmpty())
      return;
    const auto &data = row->group->data;
    if (row->thumb.refresh(cache, data.paths.first(), data.size,
                           data.stamps.value(0).modified()) &
            ThumbnailSlot::Image &&
        !row->thumb.image.isNull()) {
      g_clear_object(&row->texture);
      row->texture = textureOf(row->thumb.image);
      gtk_widget_queue_draw(row->picture);
    }
  }
  static void paintPicture(const Row *row, GtkSnapshot *snapshot, int w, int h) {
    const bool video = row->group && row->group->data.video;
    graphene_rect_t all = Gx::rect(0, 0, float(w), float(h));
    if (!row->texture) {
      cairo_t *cr = gtk_snapshot_append_cairo(snapshot, &all);
      GdkRGBA ink{1, 1, 1, 1};
      gtk_widget_get_color(row->picture, &ink);
      ink.alpha *= 0.75f;
      if (video)
        Icons::videoGlyph(cr, w / 2.0, h / 2.0, ink);
      else
        Icons::photoGlyph(cr, w / 2.0, h / 2.0, ink);
      cairo_destroy(cr);
      return;
    }
    const double tw = gdk_texture_get_width(row->texture),
                 th = gdk_texture_get_height(row->texture),
                 scale = std::min(w / tw, h / th), dw = tw * scale,
                 dh = th * scale;
    graphene_rect_t bounds = Gx::rect(float((w - dw) / 2), float((h - dh) / 2),
                                      float(dw), float(dh));
    GskRoundedRect round;
    gsk_rounded_rect_init_from_rect(&round, &bounds, 7);
    gtk_snapshot_push_rounded_clip(snapshot, &round);
    gtk_snapshot_append_scaled_texture(snapshot, row->texture,
                                       GSK_SCALING_FILTER_TRILINEAR, &bounds);
    gtk_snapshot_pop(snapshot);
    if (video) {
      cairo_t *cr = gtk_snapshot_append_cairo(snapshot, &bounds);
      Icons::playBadge(cr, (w - dw) / 2 + 16, (h + dh) / 2 - 16, 11);
      cairo_destroy(cr);
    }
  }
  static GtkWidget *cell(const char *cssClass, PangoEllipsizeMode mode) {
    auto *label = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(label), mode);
    if (cssClass)
      Gx::addClass(label, cssClass);
    return label;
  }
  Row *makeRow() {
    auto *row = new Row;
    row->reveal = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(row->reveal),
                                     GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
    row->content = Gx::vbox();
    gtk_revealer_set_child(GTK_REVEALER(row->reveal), row->content);

    row->head = Gx::hbox(14);
    Gx::addClass(row->head, "prism-dup-head");
    row->picture = prism_canvas_new(112, 84, [row](GtkSnapshot *snap, int w, int h) {
      paintPicture(row, snap, w, h);
    });
    gtk_box_append(GTK_BOX(row->head), row->picture);
    auto *texts = Gx::vbox(3);
    gtk_widget_set_hexpand(texts, TRUE);
    gtk_widget_set_valign(texts, GTK_ALIGN_CENTER);
    row->title = cell("prism-dup-title", PANGO_ELLIPSIZE_END);
    row->subtitle = cell("prism-dim", PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(texts), row->title);
    gtk_box_append(GTK_BOX(texts), row->subtitle);
    gtk_box_append(GTK_BOX(row->head), texts);
    row->spare = Ui::button({}, "Zaznacz zbędne", {},
                            [this, row] { toggleGroup(row->group); });
    gtk_widget_set_focusable(row->spare, FALSE);
    gtk_widget_set_size_request(row->spare, 136, -1);
    gtk_widget_set_valign(row->spare, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row->head), row->spare);
    gtk_box_append(GTK_BOX(row->content), row->head);

    row->file = Gx::hbox(12);
    Gx::addClass(row->file, "prism-dup-file");
    // The whole line is the target; the box shows its state.
    row->check = gtk_check_button_new();
    gtk_widget_set_can_target(row->check, FALSE);
    gtk_widget_set_focusable(row->check, FALSE);
    gtk_widget_set_valign(row->check, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row->file), row->check);
    auto *place = Gx::vbox(1);
    gtk_widget_set_hexpand(place, TRUE);
    row->name = cell("prism-dup-name", PANGO_ELLIPSIZE_MIDDLE);
    row->folder = cell("prism-dup-folder", PANGO_ELLIPSIZE_START);
    gtk_box_append(GTK_BOX(place), row->name);
    gtk_box_append(GTK_BOX(place), row->folder);
    gtk_box_append(GTK_BOX(row->file), place);
    row->date = cell("prism-dup-date", PANGO_ELLIPSIZE_NONE);
    gtk_box_append(GTK_BOX(row->file), row->date);
    auto *sameFolder =
        Ui::button("folder", "", "Zaznacz wszystkie kopie z tego folderu",
                   [this, row] { markFolder(folderOf(row->path)); });
    Gx::addClass(sameFolder, "flat");
    gtk_widget_set_focusable(sameFolder, FALSE);
    gtk_widget_set_valign(sameFolder, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row->file), sameFolder);
    row->badge = cell("prism-dup-badge", PANGO_ELLIPSIZE_NONE);
    gtk_label_set_xalign(GTK_LABEL(row->badge), 0.5f);
    gtk_widget_set_valign(row->badge, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row->file), row->badge);
    auto *click = gtk_gesture_click_new();
    g_object_set_data(G_OBJECT(click), "prism-dialog", this);
    Gx::connect(
        click, "released",
        +[](GtkGestureClick *gesture, int, double x, double y, gpointer data) {
          auto *row = static_cast<Row *>(data);
          auto *self = static_cast<Impl *>(
              g_object_get_data(G_OBJECT(gesture), "prism-dialog"));
          auto *hit = gtk_widget_pick(row->file, x, y, GTK_PICK_DEFAULT);
          if (!hit || (!GTK_IS_BUTTON(hit) &&
                       !gtk_widget_get_ancestor(hit, GTK_TYPE_BUTTON)))
            self->toggle(row->group, row->path, row);
        },
        row);
    gtk_widget_add_controller(row->file, GTK_EVENT_CONTROLLER(click));
    gtk_box_append(GTK_BOX(row->content), row->file);
    return row;
  }
  static Row *rowOf(GtkListItem *item) {
    auto *widget = gtk_list_item_get_child(item);
    return widget ? static_cast<Row *>(
                        g_object_get_data(G_OBJECT(widget), "prism-copy"))
                  : nullptr;
  }
  static void calm(GtkWidget *content) {
    for (int i = 0; i < risingRows; ++i)
      gtk_widget_remove_css_class(
          content, QByteArray("prism-rise-").append(QByteArray::number(i)));
  }
  GtkListItemFactory *factory() {
    auto *factory = gtk_signal_list_item_factory_new();
    Gx::connect(
        factory, "setup",
        +[](GtkSignalListItemFactory *, GtkListItem *item, gpointer data) {
          auto *row = static_cast<Impl *>(data)->makeRow();
          g_object_set_data_full(
              G_OBJECT(row->reveal), "prism-copy", row,
              +[](gpointer value) { delete static_cast<Row *>(value); });
          gtk_list_item_set_child(item, row->reveal);
        },
        this);
    Gx::connect(
        factory, "bind",
        +[](GtkSignalListItemFactory *, GtkListItem *item, gpointer data) {
          auto *self = static_cast<Impl *>(data);
          auto *row = rowOf(item);
          auto *copy = reinterpret_cast<PrismCopy *>(gtk_list_item_get_item(item));
          if (!row || !copy)
            return;
          row->group = *copy->group;
          row->path = *copy->path;
          row->thumb = {};
          g_clear_object(&row->texture);
          // A line used again after its copy left is unfolded at once.
          auto *reveal = GTK_REVEALER(row->reveal);
          gtk_revealer_set_transition_duration(reveal, 0);
          gtk_revealer_set_reveal_child(reveal, TRUE);
          gtk_revealer_set_transition_duration(reveal, 220);
          calm(row->content);
          const guint position = gtk_list_item_get_position(item);
          if (g_get_monotonic_time() < self->risingUntil && position < risingRows)
            Gx::addClass(row->content, QByteArray("prism-rise-")
                                           .append(QByteArray::number(position))
                                           .constData());
          self->bound.insert(row);
          self->describe(row);
          self->requestPicture(row);
          gtk_widget_queue_draw(row->picture);
        },
        this);
    Gx::connect(
        factory, "unbind",
        +[](GtkSignalListItemFactory *, GtkListItem *item, gpointer data) {
          auto *row = rowOf(item);
          if (!row)
            return;
          static_cast<Impl *>(data)->bound.erase(row);
          row->group.reset();
          row->thumb = {};
          g_clear_object(&row->texture);
        },
        this);
    Gx::connect(
        factory, "teardown",
        +[](GtkSignalListItemFactory *, GtkListItem *item, gpointer data) {
          if (auto *row = rowOf(item))
            static_cast<Impl *>(data)->bound.erase(row);
        },
        this);
    return factory;
  }
  void fill() {
    std::vector<gpointer> items;
    const auto add = [&](const GroupPtr &group, const QString &path) {
      auto *item = static_cast<PrismCopy *>(
          g_object_new(prism_copy_get_type(), nullptr));
      *item->group = group;
      *item->path = path;
      items.push_back(item);
    };
    for (const auto &group : groups) {
      add(group, {});
      for (const auto &path : std::as_const(group->data.paths))
        add(group, path);
    }
    g_list_store_splice(store, 0, g_list_model_get_n_items(G_LIST_MODEL(store)),
                        items.data(), guint(items.size()));
    for (auto *item : items)
      g_object_unref(item);
  }

  // ------------------------------------------------------------ choosing ---
  bool ready() const { return state == Idle && !settling && !stopped; }
  void toggle(const GroupPtr &group, const QString &path, Row *row = nullptr) {
    if (!ready() || !group || path.isEmpty())
      return;
    if (!group->marked.remove(path)) {
      if (group->marked.size() >= group->spare()) {
        if (row)
          refuse(row);
        say("Jedna kopia zawsze zostaje. Najpierw odznacz inną z tej grupy.");
        return;
      }
      group->marked.insert(path);
    }
    say({});
    describeGroup(group);
    count();
  }
  void refuse(Row *row) {
    // The style animation starts when its class appears.
    gtk_widget_remove_css_class(row->file, "refused");
    Gx::later([this, live = alive, row] {
      if (*live && bound.count(row))
        gtk_widget_add_css_class(row->file, "refused");
    });
    Gx::later(
        [this, live = alive, row] {
          if (*live && bound.count(row))
            gtk_widget_remove_css_class(row->file, "refused");
        },
        500);
  }
  static void markSpare(Group &group) {
    group.marked.clear();
    for (qsizetype i = 1; i < group.data.paths.size(); ++i)
      group.marked.insert(group.data.paths.at(i));
  }
  void toggleGroup(const GroupPtr &group) {
    if (!ready() || !group)
      return;
    if (group->marked.size() >= group->spare())
      group->marked.clear();
    else
      markSpare(*group);
    say({});
    describeGroup(group);
    count();
  }
  void markEverything(bool on) {
    if (!ready())
      return;
    for (const auto &group : groups) {
      if (on)
        markSpare(*group);
      else
        group->marked.clear();
    }
    say(on ? "Zaznaczono wszystkie zbędne kopie. W każdej grupie zostaje jedna, "
             "najpewniej oryginał."
           : "");
    describeAll();
    count();
  }
  void markFolder(const QString &directory) {
    if (!ready())
      return;
    int added = 0;
    for (const auto &group : groups)
      // From the end: the likely original stays the longest.
      for (qsizetype i = group->data.paths.size() - 1; i >= 0; --i) {
        const auto &path = group->data.paths.at(i);
        if (folderOf(path) == directory && !group->marked.contains(path) &&
            group->marked.size() < group->spare()) {
          group->marked.insert(path);
          ++added;
        }
      }
    say(added ? Ui::counted(added, "Zaznaczono %1 kopię z tego folderu.",
                            "Zaznaczono %1 kopie z tego folderu.",
                            "Zaznaczono %1 kopii z tego folderu.")
              : QString("Nie ma tu już kopii do zaznaczenia: z każdej grupy "
                        "zostaje jedna."));
    describeAll();
    count();
  }
  void toggleCurrent() {
    auto *item = reinterpret_cast<PrismCopy *>(
        gtk_single_selection_get_selected_item(selection));
    if (!item)
      return;
    const auto group = *item->group;
    const auto path = *item->path;
    if (path.isEmpty()) {
      toggleGroup(group);
      return;
    }
    Row *line = nullptr;
    for (auto *row : bound)
      if (row->group == group && row->path == path)
        line = row;
    toggle(group, path, line);
  }

  // ----------------------------------------------------------- searching ---
  std::function<void(qint64, qint64)> reporter() {
    return [this, t = token](qint64 n, qint64 total) {
      QMetaObject::invokeMethod(
          this,
          [this, t, n, total] {
            if (state == Idle || t != token || t->load())
              return;
            if (state == Checking) {
              slow = true;
              say(QString("Sprawdzam zaznaczone grupy na dysku: %1 z %2")
                      .arg(n)
                      .arg(total));
              update();
              return;
            }
            wanted = total > 0 ? double(n) / double(total) : -1;
            const auto text =
                total > 0 ? (state == Moving
                                 ? QString("Porównuję z kopią, która zostaje: "
                                           "%1 z %2")
                                 : QString("Porównuję zawartość: %1 z %2"))
                                .arg(sizeText(n), sizeText(total))
                          : QString("Przeglądam katalog: %1 wpisów…").arg(n);
            if (state == Moving)
              say(text);
            else
              Ui::text(phase, text);
          },
          Qt::QueuedConnection);
    };
  }
  void clear() {
    groups.clear();
    unread = outdated = links = 0;
    linksUnknown = false;
    if (store)
      g_list_store_remove_all(store);
    count();
  }
  // Choosing a folder only selects it; the search starts with its own button.
  void selectRoot(const QString &directory) {
    if (!ready())
      return;
    root = QDir::cleanPath(QFileInfo(directory).absoluteFilePath());
    remote = SftpPlaces::contains(root);
    Ui::literal(folder, shownPath(root));
    clear();
    say({});
    showPage("start");
    gtk_widget_grab_focus(start);
  }
  void startSearch() {
    if (!ready() || root.isEmpty())
      return;
    clear();
    say({});
    Ui::text(phase, "Przeglądam katalog…");
    showPage("work");
    token = std::make_shared<std::atomic_bool>(false);
    work(Searching);
    search.ask(root, [t = token, report = reporter()](
                         const QString &directory, const std::atomic_bool &) {
          SearchResult result;
          try {
            result.scan = FileOps::findDuplicates(directory, t, report);
          } catch (const std::exception &e) {
            result.error = QString::fromUtf8(e.what());
          }
          result.cancelled = t->load();
          return result;
        });
  }
  void searched(const SearchResult &result) {
    rest();
    if (result.cancelled || !result.error.isEmpty()) {
      say(result.cancelled ? "Przerwano wyszukiwanie." : result.error);
      showPage("start");
      return;
    }
    for (const auto &group : result.scan.groups)
      groups.push_back(std::make_shared<Group>(Group{group, {}}));
    unread = result.scan.unreadable + result.scan.changed;
    links = result.scan.links;
    linksUnknown = result.scan.linksUnknown;
    say(Ui::counted(result.scan.files,
                    "Sprawdzono %1 zdjęcie lub film, także w podkatalogach.",
                    "Sprawdzono %1 zdjęcia i filmy, także w podkatalogach.",
                    "Sprawdzono %1 zdjęć i filmów, także w podkatalogach."));
    if (groups.empty()) {
      Ui::text(emptyTitle, "Nie znaleziono duplikatów");
      const auto left = leftOut();
      Ui::text(emptyText,
               left.isEmpty()
                   ? QString("Każde zdjęcie i każdy film jest tu tylko raz.")
                   : left.join('\n'));
      showPage("empty");
      count();
      return;
    }
    if (remote)
      say("Program niczego na serwerze nie usuwa. Zaznacz zbędne kopie "
          "i wyeksportuj listę z podpowiedzią, jak usunąć je samemu.");
    risingUntil = g_get_monotonic_time() + 700 * 1000;
    fill();
    count();
    showPage("results");
    gtk_widget_grab_focus(list);
    Gx::later(
        [this, live = alive] {
          if (*live)
            for (auto *row : bound)
              calm(row->content);
        },
        1000);
  }

  // ----------------------------------------------------------- the list ---
  DuplicateList listed() const {
    DuplicateList all;
    all.root = root;
    for (const auto &group : groups) {
      all.groups.append(group->data);
      all.chosen.unite(group->marked);
    }
    return all;
  }
  void exportList() {
    if (!ready() || groups.empty())
      return;
    QString place =
        QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (place.isEmpty() || PathProbe::isDir(place) != PathProbe::Answer::Yes)
      place = QDir::homePath();
    Dialogs::chooseSaveFile(s.window, "Gdzie zapisać listę duplikatów?", place,
                            listed().suggestedName(QDate::currentDate()),
                            [this, live = alive](QString file) {
                              if (*live && !file.isEmpty())
                                saveList(file);
                            });
  }
  void saveList(const QString &file) {
    if (!ready() || groups.empty())
      return;
    token = std::make_shared<std::atomic_bool>(false);
    slow = false;
    state = Saving;
    update();
    Gx::later(
        [this, live = alive, t = token] {
          if (*live && state == Saving && t == token) {
            slow = true;
            say("Zapisuję listę…");
            update();
          }
        },
        400);
    saving.setFuture(
        QtConcurrent::run(&pool, [all = listed(), file, t = token] {
          SaveResult result;
          result.path = file;
          try {
            result.written = all.save(file, t);
            result.trial = all.command(file, false);
            result.real = all.command(file, true);
          } catch (const std::exception &e) {
            result.error = QString::fromUtf8(e.what());
          }
          result.cancelled = t->load();
          return result;
        }));
  }
  void listSaved() {
    const auto result = saving.result();
    state = Idle;
    slow = false;
    update();
    if (closing)
      return;
    if (result.cancelled || !result.error.isEmpty()) {
      say(result.cancelled ? "Anulowano. Listy nie zapisano." : result.error);
      return;
    }
    const auto &written = result.written;
    QString text = Ui::tr("Zapisano listę: ") + result.path;
    if (written.left)
      text += "\n" + Ui::tr(Ui::counted(
                          written.left,
                          "Bez %1 nazwy, bo zawiera znaki sterujące.",
                          "Bez %1 nazw, bo zawierają znaki sterujące.",
                          "Bez %1 nazw, bo zawierają znaki sterujące."));
    if (!result.real.isEmpty() && !written.chosen)
      text += "\n" + Ui::tr("Nic nie jest zaznaczone, więc ta lista niczego nie "
                            "usunie.");
    say(text);
    if (result.real.isEmpty() || !written.chosen)
      return;
    Dialogs::commands(
        s.window, "Jak usunąć pliki z listy na serwerze",
        "Lista jest zapisana. Program niczego na serwerze nie usuwa: te "
        "polecenia możesz sam uruchomić w terminalu na swoim komputerze.",
        {{"Próba: pokazuje, co zostałoby usunięte, i niczego nie zmienia",
          result.trial},
         {"Usuwanie na stałe, bez kosza", result.real}},
        "Są takie same dla serwera z Ubuntu, Debianem, Arch, Omarchy, Fedorą, "
        "RHEL, FreeBSD i OpenBSD. Każdy plik jest najpierw porównywany na "
        "serwerze z kopią, która zostaje. Pliki zmienione i dowiązania są "
        "pomijane. Dalsze podpowiedzi są na początku zapisanej listy.");
  }

  // ------------------------------------------------------------- removing ---
  // First a look at the disk: the question tells only what is true now.
  void ask() {
    if (!ready() || !marked.all.copies)
      return;
    askedGroups.clear();
    asked.clear();
    for (const auto &group : groups)
      for (const auto &path : std::as_const(group->marked))
        if (SftpPlaces::contains(path)) {
          say("Folder na serwerze jest tylko do odczytu. Możesz z niego "
              "kopiować na swój dysk.");
          return;
        }
    for (const auto &group : groups)
      if (!group->marked.isEmpty()) {
        askedGroups.append(group->data);
        asked.unite(group->marked);
      }
    token = std::make_shared<std::atomic_bool>(false);
    slow = false;
    state = Checking;
    update();
    look.setFuture(QtConcurrent::run(
        &pool, [list = askedGroups, t = token, report = reporter()] {
          LookResult result;
          try {
            result.changed = FileOps::changedCopies(list, t, report);
          } catch (const std::exception &e) {
            result.error = QString::fromUtf8(e.what());
          }
          result.cancelled = t->load();
          return result;
        }));
  }
  void looked() {
    const auto result = look.result();
    state = Idle;
    slow = false;
    update();
    if (closing)
      return;
    if (result.cancelled || !result.error.isEmpty()) {
      say(result.cancelled ? "Anulowano. Nic nie przeniesiono do kosza."
                           : result.error);
      return;
    }
    if (result.changed.isEmpty()) {
      say({});
      question();
      return;
    }
    // Not what was chosen any more: the list is put right, and the next yes
    // has to be a new one.
    outdated += int(result.changed.size());
    say("Pliki zmieniły się od wyszukiwania, więc nic nie przeniesiono. Lista "
        "jest już poprawiona: sprawdź zaznaczenie i spróbuj ponownie.");
    fold(result.changed);
  }
  void question() {
    DuplicateSummary all;
    QStringList lines;
    int listed = 0;
    for (const auto &group : std::as_const(askedGroups)) {
      qsizetype moving = 0;
      QStringList stay, go;
      for (const auto &path : group.paths)
        if (asked.contains(path)) {
          ++moving;
          go << Ui::tr("do kosza") + ":  " + path;
        } else
          stay << Ui::tr("zostaje") + ":  " + path;
      all.add(group, moving);
      if (listed < 200) {
        listed += int(moving);
        lines << (stay + go).join('\n');
      }
    }
    if (all.all.copies != asked.size() || all.all.copies < 1)
      return;
    if (all.all.copies > listed)
      lines << Ui::tr(Ui::counted(all.all.copies - listed, "…i jeszcze %1 plik",
                                  "…i jeszcze %1 pliki", "…i jeszcze %1 plików"));
    const auto text =
        Ui::tr("Do kosza systemowego trafi:") + "\n" + Ui::tr("Zdjęcia") + ": " +
        amount(all.photos) + "\n" + Ui::tr("Filmy") + ": " + amount(all.videos) +
        "\n" + Ui::tr("Razem") + ": " + amount(all.all) + " " +
        groupsText(all.all.groups) + "\n\n" +
        Ui::tr("W każdej grupie zostaje co najmniej jedna kopia. Tuż przed "
               "przeniesieniem każdy plik zostanie z nią porównany bajt po "
               "bajcie. Pliki można przywrócić z kosza.");
    Dialogs::message(
        s.window,
        all.all.copies == 1 ? "Przenieść plik do kosza?"
                            : "Przenieść pliki do kosza?",
        text, lines.join("\n\n"),
        {"&Anuluj", Ui::counted(all.all.copies, "Przenieś %1 plik do kosza",
                                "Przenieś %1 pliki do kosza",
                                "Przenieś %1 plików do kosza")},
        0, 0, [this, live = alive](int choice) {
          if (*live && choice == 1)
            startMove();
        });
  }
  void startMove() {
    if (!ready() || asked.isEmpty())
      return;
    token = std::make_shared<std::atomic_bool>(false);
    say("Przenoszę do kosza…");
    work(Moving);
    move.setFuture(QtConcurrent::run(
        &pool, [list = askedGroups, chosen = asked, t = token,
                report = reporter()] {
          MoveResult result;
          try {
            result.report = FileOps::trashCopies(list, chosen, t, report);
          } catch (const std::exception &e) {
            result.report.error = QString::fromUtf8(e.what());
          }
          result.gone = result.report.trashedPaths;
          // The list shows what is on the disk, also after a file was skipped.
          try {
            result.gone = FileOps::changedCopies(list, t);
          } catch (const std::exception &) {
          }
          return result;
        }));
  }
  void moved() {
    const auto result = move.result();
    const auto &r = result.report;
    DuplicateSummary all;
    const QSet<QString> trashed(r.trashedPaths.cbegin(), r.trashedPaths.cend());
    for (const auto &group : std::as_const(askedGroups))
      all.add(group, std::count_if(group.paths.cbegin(), group.paths.cend(),
                                   [&](const QString &path) {
                                     return trashed.contains(path);
                                   }));
    for (const auto &path : result.gone)
      outdated += !trashed.contains(path);
    settling = !result.gone.isEmpty();
    rest();
    QString text;
    if (r.cancelled)
      text = Ui::tr("Przerwano przenoszenie do kosza.") + " ";
    else if (!r.error.isEmpty())
      text = Ui::tr("Przerwano przenoszenie do kosza na pliku %1: %2")
                 .arg(r.failedFile, Ui::tr(r.error)) +
             " ";
    text += r.trashed
                ? Ui::tr(Ui::counted(r.trashed, "Przeniesiono do kosza %1 plik.",
                                     "Przeniesiono do kosza %1 pliki.",
                                     "Przeniesiono do kosza %1 plików.")) +
                      " " + Ui::tr("Zdjęcia") + ": " + amount(all.photos) + ", " +
                      Ui::tr("Filmy").toLower() + ": " + amount(all.videos) +
                      ". " + Ui::tr("Miejsce zwolni się po opróżnieniu kosza.")
                : Ui::tr("Nic nie przeniesiono do kosza.");
    if (r.skipped)
      text += " " + Ui::tr("Pominięto: %1.")
                        .arg(Ui::tr(r.skippedNotes.value(0)) +
                             (r.skipped > 1
                                  ? "; " + Ui::tr(Ui::counted(
                                               r.skipped - 1, "…i jeszcze %1 plik",
                                               "…i jeszcze %1 pliki",
                                               "…i jeszcze %1 plików"))
                                  : QString()));
    Ui::literal(message, text);
    if (!result.gone.isEmpty())
      fold(result.gone);
    if (!r.trashedPaths.isEmpty() && q->trashed)
      q->trashed(r.trashedPaths);
  }
  // The lines fold up first, then they leave the list.
  void fold(const QStringList &paths) {
    const QSet<QString> gone(paths.cbegin(), paths.cend());
    settling = true;
    update();
    for (auto *row : bound)
      if (row->group && leaves(*row->group, row->path, gone))
        gtk_revealer_set_reveal_child(GTK_REVEALER(row->reveal), FALSE);
    Gx::later(
        [this, live = alive, gone] {
          if (*live)
            settle(gone);
        },
        animationsOn() ? 260 : 1);
  }
  // A group with one copy left is no group any more.
  static bool leaves(const Group &group, const QString &path,
                     const QSet<QString> &gone) {
    if (!path.isEmpty() && gone.contains(path))
      return true;
    qsizetype staying = 0;
    for (const auto &copy : group.data.paths)
      staying += !gone.contains(copy);
    return staying < 2;
  }
  void settle(const QSet<QString> &gone) {
    std::vector<std::pair<guint, guint>> ranges; // position, length
    std::vector<GroupPtr> kept;
    guint position = 0;
    const auto drop = [&](guint at, guint length) {
      if (!ranges.empty() && ranges.back().first + ranges.back().second == at)
        ranges.back().second += length;
      else
        ranges.emplace_back(at, length);
    };
    for (const auto &group : groups) {
      const auto paths = group->data.paths;
      const guint rows = guint(paths.size()) + 1;
      if (leaves(*group, {}, gone))
        drop(position, rows);
      else {
        for (qsizetype i = 0; i < paths.size(); ++i)
          if (gone.contains(paths.at(i))) {
            drop(position + 1 + guint(i), 1);
            group->marked.remove(paths.at(i));
            group->data.remove(paths.at(i));
          }
        // The copy meant to stay is gone: another one stays instead.
        for (const auto &path : std::as_const(group->data.paths))
          if (group->marked.size() > group->spare())
            group->marked.remove(path);
        kept.push_back(group);
      }
      position += rows;
    }
    groups = std::move(kept);
    if (ranges.size() > 400)
      fill();
    else
      for (auto range = ranges.rbegin(); range != ranges.rend(); ++range)
        g_list_store_splice(store, range->first, range->second, nullptr, 0);
    settling = false;
    describeAll();
    count();
    if (groups.empty()) {
      Ui::text(emptyTitle,
               outdated ? "Lista jest nieaktualna" : "Porządek zrobiony");
      Ui::text(emptyText,
               outdated ? "Pliki zmieniły się od wyszukiwania. Wyszukaj ponownie, "
                          "aby zobaczyć prawdziwy stan."
                        : "Wszystkie znalezione duplikaty są już w koszu.");
      showPage("empty");
      gtk_widget_grab_focus(cancel);
    } else
      gtk_widget_grab_focus(list);
  }

  // ------------------------------------------------------------- window ---
  void stop() {
    token->store(true);
    if (state == Searching) {
      // Not waited for: a disk or a server may take a minute to let go.
      search.cancel();
      rest();
      say("Przerwano wyszukiwanie.");
      showPage("start");
      return;
    }
    gtk_widget_set_sensitive(cancel, FALSE);
    say("Anulowanie…");
  }
  void requestClose() {
    if (!calmState()) {
      stop();
      return;
    }
    if (closing)
      return;
    token->store(true); // a look at the files may still be on its way
    closing = true;
    cache.setActive(false);
    gtk_widget_set_visible(GTK_WIDGET(s.window), FALSE);
    leave();
  }
  // A cancelled thumbnail or a look at the files may still be inside a read
  // on a slow disk: the hidden window waits for it, the program does not.
  bool resting() const {
    return cache.idle() && !pool.activeThreadCount() && search.idle();
  }
  void leave() {
    Gx::later(
        [this, live = alive] {
          if (!*live || !closing)
            return;
          if (!resting())
            leave();
          else if (q->closed)
            q->closed();
        },
        resting() ? 0 : 20);
  }
  static GtkWidget *centered(std::initializer_list<GtkWidget *> widgets) {
    auto *box = Gx::vbox(10);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand(box, TRUE);
    for (auto *widget : widgets) {
      gtk_widget_set_halign(widget, GTK_ALIGN_CENTER);
      gtk_box_append(GTK_BOX(box), widget);
    }
    return box;
  }
  static GtkWidget *paragraph(const QString &source, const char *cssClass) {
    auto *label = Ui::label(source, cssClass);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 58);
    gtk_label_set_xalign(GTK_LABEL(label), 0.5f);
    gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
    return label;
  }
  void build(GtkWindow *parent) {
    s = Dialogs::shell(parent, "Duplikaty · ky-prism",
                       "BIBLIOTEKA  /  PORZĄDKOWANIE", "Znajdź duplikaty", 980,
                       720, true);
    *s.close = [this] { requestClose(); };

    // The place is one field: a click anywhere on it changes the folder.
    auto *where = Gx::hbox(8);
    choose = gtk_button_new();
    Gx::addClass(choose, "prism-dup-place");
    gtk_widget_set_hexpand(choose, TRUE);
    auto *field = Gx::hbox(10);
    gtk_box_append(GTK_BOX(field), Icons::create("folder"));
    folder = Ui::label("Katalog do przeszukania nie został wybrany");
    gtk_label_set_ellipsize(GTK_LABEL(folder), PANGO_ELLIPSIZE_START);
    gtk_label_set_xalign(GTK_LABEL(folder), 0.0f);
    gtk_widget_set_hexpand(folder, TRUE);
    gtk_box_append(GTK_BOX(field), folder);
    auto *change = Ui::label("", "prism-dup-change");
    gtk_label_set_use_underline(GTK_LABEL(change), TRUE);
    gtk_label_set_mnemonic_widget(GTK_LABEL(change), choose);
    Ui::text(change, "Z&mień");
    gtk_box_append(GTK_BOX(field), change);
    gtk_button_set_child(GTK_BUTTON(choose), field);
    Ui::tip(choose, "Wybierz katalog do przeszukania");
    Ui::accessible(choose, "Wybierz katalog do przeszukania");
    Gx::on(choose, "clicked", [this] {
      Dialogs::chooseFolder(s.window, "Gdzie szukać duplikatów?", root,
                            [this, live = alive](QString directory) {
                              if (*live && !directory.isEmpty())
                                selectRoot(directory);
                            });
    });
    gtk_box_append(GTK_BOX(where), choose);
    start = Ui::button("search", "&Szukaj", {}, [this] { startSearch(); });
    // Wide enough for both captions: nothing moves when it changes.
    gtk_widget_set_size_request(start, 176, -1);
    gtk_box_append(GTK_BOX(where), start);
    gtk_box_append(GTK_BOX(s.body), where);

    pages = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(pages),
                                  GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(pages), 240);
    gtk_widget_set_vexpand(pages, TRUE);
    gtk_stack_add_named(
        GTK_STACK(pages),
        centered({Icons::create("duplicates", 72),
                  paragraph("Zdjęcia i filmy o identycznej zawartości",
                            "prism-dup-title"),
                  paragraph("Nazwa nie ma znaczenia: znajdę też kopie takie jak "
                            "„IMG_1 (1).jpg”.\nPliki tylko podobne nie są "
                            "duplikatami. Nic nie trafi do kosza bez pytania.",
                            "prism-dim")}),
        "start");
    art = prism_cairo_canvas_new(
        320, 150, [this](cairo_t *cr, int w, int h, const GdkRGBA &ink) {
          paintArt(cr, w, h, ink);
        });
    phase = paragraph("Przeglądam katalog…", "prism-dim");
    gtk_stack_add_named(GTK_STACK(pages), centered({art, phase}), "work");
    emptyTitle = paragraph("Nie znaleziono duplikatów", "prism-dup-title");
    emptyText = paragraph("", "prism-dim");
    gtk_stack_add_named(
        GTK_STACK(pages),
        centered({Icons::create("checked", 72), emptyTitle, emptyText}), "empty");

    auto *results = Gx::vbox();
    Gx::addClass(results, "prism-card");
    Gx::addClass(results, "prism-dup-frame");
    auto *bar = Gx::hbox(8);
    Gx::addClass(bar, "prism-dup-bar");
    auto *facts = Gx::vbox(5);
    gtk_widget_set_hexpand(facts, TRUE);
    gtk_widget_set_valign(facts, GTK_ALIGN_CENTER);
    summary = cell("prism-dup-summary", PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(facts), summary);
    auto *kinds = Gx::hbox(6);
    photos = cell("prism-dup-kind", PANGO_ELLIPSIZE_END);
    videos = cell("prism-dup-kind", PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(kinds), photos);
    gtk_box_append(GTK_BOX(kinds), videos);
    gtk_box_append(GTK_BOX(facts), kinds);
    notice = cell("prism-dup-notice", PANGO_ELLIPSIZE_NONE);
    gtk_label_set_wrap(GTK_LABEL(notice), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(notice), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_visible(notice, FALSE);
    gtk_box_append(GTK_BOX(facts), notice);
    gtk_box_append(GTK_BOX(bar), facts);
    auto *choosing = Gx::hbox(2);
    Gx::addClass(choosing, "toolgroup");
    gtk_widget_set_valign(choosing, GTK_ALIGN_CENTER);
    markAll = Ui::button("checked", "Zaznacz &zbędne",
                         "Zostawia po jednej kopii w każdej grupie • Ctrl+A",
                         [this] { markEverything(true); });
    unmark = Ui::button({}, "&Odznacz", "Usuwa wszystkie zaznaczenia",
                        [this] { markEverything(false); });
    gtk_box_append(GTK_BOX(choosing), markAll);
    gtk_box_append(GTK_BOX(choosing), unmark);
    gtk_box_append(GTK_BOX(bar), choosing);
    gtk_box_append(GTK_BOX(results), bar);
    store = g_list_store_new(prism_copy_get_type());
    selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(store)));
    list = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(selection)),
                             factory());
    Gx::addClass(list, "prism-dup");
    Ui::accessible(list, "Grupy duplikatów i ścieżki plików");
    auto *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    Gx::connect(
        keys, "key-pressed",
        +[](GtkEventControllerKey *, guint key, guint, GdkModifierType modifiers,
            gpointer data) -> gboolean {
          auto *self = static_cast<Impl *>(data);
          const bool ctrl = modifiers & GDK_CONTROL_MASK;
          if (!ctrl && (key == GDK_KEY_space || key == GDK_KEY_Return ||
                        key == GDK_KEY_KP_Enter))
            self->toggleCurrent();
          else if (ctrl && (key == GDK_KEY_a || key == GDK_KEY_A))
            self->markEverything(true);
          else if (key == GDK_KEY_Delete || key == GDK_KEY_KP_Delete)
            self->ask();
          else
            return FALSE;
          return TRUE;
        },
        this);
    gtk_widget_add_controller(list, keys);
    auto *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_box_append(GTK_BOX(results), scroll);
    gtk_stack_add_named(GTK_STACK(pages), results, "results");
    gtk_box_append(GTK_BOX(s.body), pages);

    progress = gtk_progress_bar_new();
    gtk_widget_set_visible(progress, FALSE);
    gtk_box_append(GTK_BOX(s.body), progress);
    auto *row = Gx::hbox(8);
    message = Ui::label("", "prism-dim");
    gtk_label_set_wrap(GTK_LABEL(message), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(message), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_hexpand(message, TRUE);
    gtk_box_append(GTK_BOX(row), message);
    exporting = Ui::button("export", "Eksportuj &listę…",
                           "Zapisuje listę wszystkich grup w pliku na dysku",
                           [this] { exportList(); });
    gtk_widget_set_valign(exporting, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), exporting);
    remove = Ui::button("trash", "Do &kosza", {}, [this] { ask(); });
    Gx::addClass(remove, "destructive");
    gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), remove);
    cancel = Ui::button({}, "Z&amknij", {}, [this] { requestClose(); });
    gtk_widget_set_valign(cancel, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), cancel);
    gtk_box_append(GTK_BOX(s.body), row);
    Ui::dynamic(list, [this] {
      describeAll();
      describeSummary();
    });
  }
};

DuplicatesDialog::DuplicatesDialog(const QString &directory, GtkWindow *parent)
    : d(new Impl) {
  auto *impl = d.get();
  d->q = this;
  d->pool.setMaxThreadCount(1);
  d->pool.setThreadPriority(QThread::LowPriority);
  d->build(parent);
  // The library's current folder is the natural first candidate.
  if (!directory.isEmpty() &&
      PathProbe::isDir(directory) != PathProbe::Answer::No)
    d->selectRoot(directory);
  else
    d->update();
  d->cache.setActive(true);
  d->search.answered = [impl](const QString &, SearchResult result) {
    impl->searched(result);
  };
  QObject::connect(&d->saving, &QFutureWatcher<SaveResult>::finished, impl,
                   [impl] { impl->listSaved(); });
  QObject::connect(&d->look, &QFutureWatcher<LookResult>::finished, impl,
                   [impl] { impl->looked(); });
  QObject::connect(&d->move, &QFutureWatcher<MoveResult>::finished, impl,
                   [impl] { impl->moved(); });
  QObject::connect(&d->cache, &ThumbnailCache::changed, impl, [impl] {
    for (auto *row : impl->bound)
      impl->requestPicture(row);
  });
  gtk_window_set_focus(d->s.window, d->root.isEmpty() ? d->choose : d->start);
}
DuplicatesDialog::~DuplicatesDialog() {
  Dialogs::dismissAll(d->s.window);
  cancelForShutdown();
  closed = {};
  trashed = {};
  *d->alive = false;
  d->pool.waitForDone();
  d->search.wait();
  // Every line and its controllers point back at this object.
  gtk_list_view_set_model(GTK_LIST_VIEW(d->list), nullptr);
  d->bound.clear();
  g_clear_object(&d->selection);
  g_clear_object(&d->store);
  gtk_window_destroy(d->s.window);
}
void DuplicatesDialog::cancelForShutdown() {
  if (d->stopped)
    return;
  d->stopped = true;
  d->token->store(true);
  d->search.stop();
  d->saving.disconnect(d.get());
  d->look.disconnect(d.get());
  d->move.disconnect(d.get());
  d->cache.setActive(false);
  if (d->tick)
    gtk_widget_remove_tick_callback(d->progress, d->tick);
  d->tick = 0;
}
void DuplicatesDialog::present() {
  if (d->closing) { // asked for again before its last thumbnail let go
    d->closing = false;
    d->cache.setActive(true);
  }
  gtk_window_present(d->s.window);
}
void DuplicatesDialog::hide() {
  gtk_widget_set_visible(GTK_WIDGET(d->s.window), FALSE);
}
bool DuplicatesDialog::active() const { return d->state != Impl::Idle; }
bool DuplicatesDialog::writing() const { return d->move.isRunning(); }
bool DuplicatesDialog::canStart() const {
  return gtk_widget_get_sensitive(d->start);
}
bool DuplicatesDialog::animating() const { return d->tick || d->settling; }
void DuplicatesDialog::selectFolderForTest(const QString &path) {
  d->selectRoot(path);
}
void DuplicatesDialog::startForTest() {
  if (canStart())
    g_signal_emit_by_name(d->start, "clicked");
}
void DuplicatesDialog::toggleForTest(const QString &path) {
  for (const auto &group : d->groups)
    if (group->data.paths.contains(path)) {
      d->toggle(group, path);
      return;
    }
}
void DuplicatesDialog::markSpareForTest() {
  g_signal_emit_by_name(d->markAll, "clicked");
}
void DuplicatesDialog::askForTest() {
  if (gtk_widget_get_sensitive(d->remove))
    g_signal_emit_by_name(d->remove, "clicked");
}
void DuplicatesDialog::exportForTest(const QString &file) {
  if (gtk_widget_get_sensitive(d->exporting))
    d->saveList(file);
}
int DuplicatesDialog::groupCount() const { return int(d->groups.size()); }
int DuplicatesDialog::rowCount() const {
  return int(g_list_model_get_n_items(G_LIST_MODEL(d->store)));
}
QStringList DuplicatesDialog::marked() const {
  QStringList all;
  for (const auto &group : d->groups)
    for (const auto &path : std::as_const(group->data.paths))
      if (group->marked.contains(path))
        all.append(path);
  return all;
}
QString DuplicatesDialog::messageText() const {
  return Gx::qs(gtk_label_get_text(GTK_LABEL(d->message)));
}

#include "library_pane.h"
#include "folder_job.h"
#include "icons.h"
#include "language.h"
#include "media_types.h"
#include "path_probe.h"
#include "sftp_place.h"
#include "theme.h"
#include "thumbnail_cache.h"
#include "ui_text.h"
#include "video_source.h"
#include <QCache>
#include <QCollator>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QLocale>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <unordered_set>
#include <vector>

namespace {
struct Entry {
  QString name, path;
  bool dir = false;
  qint64 size = 0, modified = 0, born = -1;
  QCollatorSortKey key;
  Entry(QString n, QString p, bool d, qint64 s, qint64 m, qint64 b,
        QCollatorSortKey k)
      : name(std::move(n)), path(std::move(p)), dir(d), size(s), modified(m),
        born(b), key(std::move(k)) {}
};
using Listing = std::vector<std::shared_ptr<Entry>>;
// Natural order ("IMG_2" before "IMG_10") whatever the locale. Qt's collator
// ignores numeric mode in the C locale (the BSD default when LANG is not
// set); then every run of digits is zero-padded before collation.
QString naturalText(const QString &name, bool pad) {
  if (!pad)
    return name;
  QString out;
  out.reserve(name.size() + 24);
  for (qsizetype i = 0; i < name.size();) {
    const auto digit = [&](qsizetype at) {
      return name.at(at) >= QLatin1Char('0') && name.at(at) <= QLatin1Char('9');
    };
    if (!digit(i)) {
      out += name.at(i++);
      continue;
    }
    qsizetype end = i;
    while (end < name.size() && digit(end))
      ++end;
    if (end - i < 20)
      out += QString(20 - (end - i), QLatin1Char('0'));
    out += QStringView(name).mid(i, end - i);
    i = end;
  }
  return out;
}
} // namespace

// GObject wrapper so entries can live in a GListStore.
struct PrismEntry {
  GObject parent;
  std::shared_ptr<Entry> *entry;
};
struct PrismEntryClass {
  GObjectClass parent;
};
G_DEFINE_TYPE(PrismEntry, prism_entry, G_TYPE_OBJECT)
static void prism_entry_finalize(GObject *object) {
  auto *self = reinterpret_cast<PrismEntry *>(object);
  delete self->entry;
  self->entry = nullptr;
  G_OBJECT_CLASS(prism_entry_parent_class)->finalize(object);
}
static void prism_entry_class_init(PrismEntryClass *klass) {
  G_OBJECT_CLASS(klass)->finalize = prism_entry_finalize;
}
static void prism_entry_init(PrismEntry *self) { self->entry = nullptr; }
static PrismEntry *prism_entry_new(const std::shared_ptr<Entry> &entry) {
  auto *self = reinterpret_cast<PrismEntry *>(
      g_object_new(prism_entry_get_type(), nullptr));
  self->entry = new std::shared_ptr<Entry>(entry);
  return self;
}
static const Entry *entryOf(gpointer item) {
  auto *self = reinterpret_cast<PrismEntry *>(item);
  return self && self->entry ? self->entry->get() : nullptr;
}

namespace {
struct TextureHolder {
  GdkTexture *texture = nullptr;
  ~TextureHolder() { g_clear_object(&texture); }
};
// One grid cell. Owned by its list item's child widget.
struct Cell {
  GtkWidget *canvas = nullptr, *name = nullptr, *meta = nullptr;
  std::shared_ptr<Entry> entry;
  GdkTexture *texture = nullptr;
  bool video = false;
  ThumbnailSlot thumb; // picture and video duration from the cache
  ~Cell() { g_clear_object(&texture); }
};
struct RowIcon {
  bool dir = false, video = false;
};
} // namespace

struct LibraryPane::Impl : QObject {
  LibraryPane *q;
  ThumbnailCache *cache;
  bool photosOnly, stopped = false, dragged = false;
  GtkWidget *dropRow = nullptr; // folder highlighted as the drop target
  GtkWidget *root = nullptr, *stack = nullptr, *listScroll = nullptr,
            *gridScroll = nullptr, *columnView = nullptr, *gridView = nullptr;
  GtkWidget *waitCard = nullptr, *waitText = nullptr, *waitButton = nullptr;
  GtkColumnViewColumn *nameColumn = nullptr, *sizeColumn = nullptr;
  GListStore *store = nullptr;
  GtkMultiSelection *selection = nullptr;
  Mode mode = List;
  QString directory;
  int sortColumn = 0, listedColumn = 0; // listed: as the worker sorted it
  bool descending = false, listedDescending = false;
  Listing entries;
  FolderJob<Listing> listing;
  QFileSystemWatcher changes;
  QTimer rescanDelay, rebindDelay, columnsDelay, waitDelay;
  QString pendingSelect;
  std::unordered_set<Cell *> bound;
  // KiB. A texture keeps the pixels of its thumbnail (up to 1 MiB) even after
  // ThumbnailCache let them go, so the limit is their size, not their number.
  QCache<qint64, TextureHolder> textures{128 * 1024};
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);

  Impl(LibraryPane *owner, ThumbnailCache *thumbs, bool photos)
      : q(owner), cache(thumbs), photosOnly(photos) {}

  static bool less(const Entry &a, const Entry &b, int column) {
    if (column == 1 && a.size != b.size)
      return a.size < b.size;
    if (column == 2 && a.born != b.born)
      return a.born < b.born;
    if (column == 3 && a.modified != b.modified)
      return a.modified < b.modified;
    return a.key.compare(b.key) < 0;
  }
  static void sort(Listing &list, int column, bool descending) {
    std::stable_sort(list.begin(), list.end(),
                     [=](const auto &a, const auto &b) {
                       if (a->dir != b->dir)
                         return a->dir; // directories always lead
                       return descending ? less(*b, *a, column)
                                         : less(*a, *b, column);
                     });
  }
  // The card over an empty list that takes long to come.
  void wait(const char *text, const char *button) {
    Ui::text(waitText, text);
    Ui::text(Ui::buttonLabel(waitButton), button);
    gtk_widget_set_visible(waitCard, TRUE);
  }
  void waited() {
    if (stopped || !listing.asking())
      return;
    if (!gtk_widget_get_visible(waitCard)) {
      wait("Wczytuję listę plików…", "Przerwij");
      waitDelay.start(8000);
    } else
      wait("Dysk lub serwer odpowiada powoli. Możesz poczekać albo przerwać.",
           "Przerwij");
  }
  QStringList selectedPaths() const {
    QStringList result;
    GtkBitset *set =
        gtk_selection_model_get_selection(GTK_SELECTION_MODEL(selection));
    GtkBitsetIter iter;
    guint position = 0;
    if (gtk_bitset_iter_init_first(&iter, set, &position))
      do {
        if (position < entries.size())
          result.append(entries[position]->path);
      } while (gtk_bitset_iter_next(&iter, &position));
    gtk_bitset_unref(set);
    return result;
  }
  void publish(const QStringList &keepSelected) {
    std::vector<gpointer> items;
    items.reserve(entries.size());
    for (const auto &e : entries)
      items.push_back(prism_entry_new(e));
    g_list_store_splice(store, 0, g_list_model_get_n_items(G_LIST_MODEL(store)),
                        items.data(), guint(items.size()));
    for (auto item : items)
      g_object_unref(item);
    if (!keepSelected.isEmpty()) {
      const QSet<QString> wanted(keepSelected.cbegin(), keepSelected.cend());
      for (guint i = 0; i < entries.size(); ++i)
        if (wanted.contains(entries[i]->path))
          gtk_selection_model_select_item(GTK_SELECTION_MODEL(selection), i,
                                          FALSE);
    }
  }
  void scan() {
    if (stopped || directory.isEmpty())
      return;
    listedColumn = sortColumn;
    listedDescending = descending;
    if (entries.empty()) {
      gtk_widget_set_visible(waitCard, FALSE);
      waitDelay.start(800);
    }
    listing.ask(directory, [photos = photosOnly, column = sortColumn,
                            down = descending](const QString &dir,
                                               const std::atomic_bool &cancelled) {
      Listing result;
      QCollator collator;
      collator.setNumericMode(true);
      collator.setCaseSensitivity(Qt::CaseInsensitive);
      const bool pad = collator.compare(QStringLiteral("2"), QStringLiteral("10")) > 0;
      QDirIterator it(dir, QDir::AllDirs | QDir::Files | QDir::NoDotAndDotDot);
      int count = 0;
      while (it.hasNext() && !cancelled.load() && count < 50000) {
        it.next();
        const auto info = it.fileInfo();
        const bool isDir = info.isDir();
        if (!isDir && photos && !MediaTypes::isMedia(info.fileName()))
          continue;
        const auto birth = info.birthTime();
        result.push_back(std::make_shared<Entry>(
            info.fileName(), info.absoluteFilePath(), isDir,
            isDir ? 0 : info.size(), info.lastModified().toMSecsSinceEpoch(),
            birth.isValid() ? birth.toMSecsSinceEpoch() : -1,
            collator.sortKey(naturalText(info.fileName(), pad))));
        ++count;
      }
      // Here, not in the window: a long list takes a while.
      if (!cancelled.load())
        sort(result, column, down);
      return result;
    });
  }
  static bool sameListing(const Listing &a, const Listing &b) {
    if (a.size() != b.size())
      return false;
    QHash<QString, const Entry *> index;
    index.reserve(qsizetype(a.size()));
    for (const auto &e : a)
      index.insert(e->path, e.get());
    for (const auto &e : b) {
      const auto *old = index.value(e->path);
      if (!old || old->size != e->size || old->modified != e->modified ||
          old->dir != e->dir)
        return false;
    }
    return true;
  }
  void listed(const QString &folder, Listing result) {
    if (stopped || folder != directory)
      return;
    waitDelay.stop();
    gtk_widget_set_visible(waitCard, FALSE);
    if (changes.directories().isEmpty() && !SftpPlaces::contains(directory) &&
        PathProbe::isDir(directory) == PathProbe::Answer::Yes)
      changes.addPath(directory);
    if (!sameListing(entries, result)) {
      const auto keep = selectedPaths();
      entries = std::move(result);
      if (listedColumn != sortColumn || listedDescending != descending)
        sort(entries, sortColumn, descending);
      publish(keep);
    }
    if (!pendingSelect.isEmpty()) {
      const auto path = pendingSelect;
      pendingSelect.clear();
      q->select(path);
    }
    if (q->listed)
      q->listed();
  }

  // ----------------------------------------------------------- views ----
  GdkTexture *textureFor(const QImage &source) {
    const qint64 key = source.cacheKey();
    if (auto *hit = textures.object(key))
      return hit->texture;
    QImage image = source.format() == QImage::Format_RGBA8888
                       ? source
                       : source.convertToFormat(QImage::Format_RGBA8888);
    auto *keep = new QImage(image);
    GBytes *bytes = g_bytes_new_with_free_func(
        keep->constBits(), gsize(keep->sizeInBytes()),
        +[](gpointer data) { delete static_cast<QImage *>(data); }, keep);
    auto *holder = new TextureHolder;
    holder->texture = gdk_memory_texture_new(
        keep->width(), keep->height(), GDK_MEMORY_R8G8B8A8, bytes,
        gsize(keep->bytesPerLine()));
    g_bytes_unref(bytes);
    GdkTexture *texture = holder->texture;
    // The cell keeps its own reference; eviction here never frees a visible one.
    g_object_ref(texture);
    textures.insert(key, holder,
                    std::max(1, int(keep->sizeInBytes() / 1024)));
    g_object_unref(texture);
    return textures.contains(key) ? texture : nullptr;
  }
  void requestThumb(Cell *cell) {
    if (!cell->entry || cell->entry->dir || !cache)
      return;
    const int change = cell->thumb.refresh(*cache, cell->entry->path,
                                           cell->entry->size,
                                           cell->entry->modified);
    if (change & ThumbnailSlot::Duration)
      describe(cell);
    if (!(change & ThumbnailSlot::Image) &&
        (cell->texture || cell->thumb.image.isNull()))
      return;
    GdkTexture *texture = textureFor(cell->thumb.image);
    if (texture && texture != cell->texture) {
      g_set_object(&cell->texture, texture);
      gtk_widget_queue_draw(cell->canvas);
    }
  }
  // Room for every column that fits (a cell is at least 104 px wide) plus
  // two, so the cap never narrows the layout; it grows at once and shrinks
  // only past that slack. Runs after allocation, never inside it.
  void fitColumns() {
    if (stopped || !stack || !gridView)
      return;
    const int width = gtk_widget_get_width(stack);
    if (width <= 0)
      return;
    const guint current =
        gtk_grid_view_get_max_columns(GTK_GRID_VIEW(gridView));
    const guint wanted = guint(std::clamp(width / 104 + 2, 4, 48));
    if (wanted > current || wanted + 2 < current)
      gtk_grid_view_set_max_columns(GTK_GRID_VIEW(gridView), wanted);
  }
  void rebindThumbnails() {
    if (stopped)
      return;
    for (auto *cell : bound)
      requestThumb(cell);
  }
  void describe(Cell *cell) {
    if (!cell->entry)
      return;
    gtk_label_set_text(GTK_LABEL(cell->name),
                       Gx::u8(cell->entry->name).constData());
    auto meta =
        cell->entry->dir
            ? Ui::tr("Katalog")
            : Ui::tr(QString("%1 MiB").arg(cell->entry->size / 1048576.0, 0,
                                           'f', 1));
    if (cell->video && cell->thumb.durationMs >= 0)
      meta = VideoSource::durationText(cell->thumb.durationMs) + " • " + meta;
    gtk_label_set_text(GTK_LABEL(cell->meta), Gx::u8(meta).constData());
  }
  static void paintThumb(Cell *cell, GtkSnapshot *snapshot, int w, int h) {
    if (cell->texture) {
      const double tw = gdk_texture_get_width(cell->texture),
                   th = gdk_texture_get_height(cell->texture);
      const double scale = std::min(w / tw, h / th);
      const double dw = tw * scale, dh = th * scale;
      graphene_rect_t bounds = Gx::rect(
          float((w - dw) / 2), float((h - dh) / 2), float(dw), float(dh));
      gtk_snapshot_append_scaled_texture(
          snapshot, cell->texture, GSK_SCALING_FILTER_TRILINEAR, &bounds);
      if (cell->video) {
        // Drawn over the picture, never into the cached pixels.
        cairo_t *cr = gtk_snapshot_append_cairo(snapshot, &bounds);
        Icons::playBadge(cr, (w - dw) / 2 + 15, (h + dh) / 2 - 15, 11);
        cairo_destroy(cr);
      }
      return;
    }
    graphene_rect_t all = Gx::rect(0, 0, float(w), float(h));
    cairo_t *cr = gtk_snapshot_append_cairo(snapshot, &all);
    GdkRGBA ink{1, 1, 1, 1};
    gtk_widget_get_color(cell->canvas, &ink);
    ink.alpha *= 0.75f;
    if (cell->entry && cell->entry->dir)
      Icons::folderGlyph(cr, w / 2.0, h / 2.0, ink);
    else if (cell->video)
      Icons::videoGlyph(cr, w / 2.0, h / 2.0, ink);
    else
      Icons::photoGlyph(cr, w / 2.0, h / 2.0, ink);
    cairo_destroy(cr);
  }
  GtkListItemFactory *gridFactory() {
    auto *factory = gtk_signal_list_item_factory_new();
    Gx::connect(
        factory, "setup",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer) {
          auto *cell = new Cell;
          auto *box = Gx::vbox(3);
          cell->canvas = prism_canvas_new(
              104, 84, [cell](GtkSnapshot *s, int w, int h) {
                paintThumb(cell, s, w, h);
              });
          gtk_box_append(GTK_BOX(box), cell->canvas);
          cell->name = gtk_label_new(nullptr);
          gtk_label_set_ellipsize(GTK_LABEL(cell->name),
                                  PANGO_ELLIPSIZE_MIDDLE);
          // The picture alone sets the column width (two columns in the
          // default library panel); the caption fills it and ellipsizes.
          gtk_label_set_width_chars(GTK_LABEL(cell->name), 1);
          gtk_label_set_max_width_chars(GTK_LABEL(cell->name), 1);
          gtk_widget_set_hexpand(cell->name, TRUE);
          Gx::addClass(cell->name, "prism-thumbname");
          gtk_box_append(GTK_BOX(box), cell->name);
          cell->meta = gtk_label_new(nullptr);
          gtk_label_set_ellipsize(GTK_LABEL(cell->meta), PANGO_ELLIPSIZE_END);
          gtk_label_set_width_chars(GTK_LABEL(cell->meta), 1);
          gtk_label_set_max_width_chars(GTK_LABEL(cell->meta), 1);
          Gx::addClass(cell->meta, "prism-thumbmeta");
          gtk_box_append(GTK_BOX(box), cell->meta);
          g_object_set_data_full(
              G_OBJECT(box), "prism-cell", cell,
              +[](gpointer data) { delete static_cast<Cell *>(data); });
          gtk_list_item_set_child(item, box);
        },
        nullptr);
    Gx::connect(
        factory, "bind",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer data) {
          auto *self = static_cast<Impl *>(data);
          auto *box = gtk_list_item_get_child(item);
          auto *cell =
              static_cast<Cell *>(g_object_get_data(G_OBJECT(box), "prism-cell"));
          auto *object =
              reinterpret_cast<PrismEntry *>(gtk_list_item_get_item(item));
          cell->entry = object && object->entry ? *object->entry : nullptr;
          cell->video = cell->entry && !cell->entry->dir &&
                        MediaTypes::isVideo(cell->entry->name);
          cell->thumb = {};
          g_clear_object(&cell->texture);
          self->describe(cell);
          if (cell->entry)
            gtk_widget_set_tooltip_text(box,
                                        Gx::u8(cell->entry->path).constData());
          self->bound.insert(cell);
          self->requestThumb(cell);
          gtk_widget_queue_draw(cell->canvas);
        },
        this);
    Gx::connect(
        factory, "unbind",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer data) {
          auto *self = static_cast<Impl *>(data);
          auto *box = gtk_list_item_get_child(item);
          if (!box)
            return;
          auto *cell =
              static_cast<Cell *>(g_object_get_data(G_OBJECT(box), "prism-cell"));
          self->bound.erase(cell);
          cell->entry.reset();
          cell->thumb = {};
          g_clear_object(&cell->texture);
        },
        this);
    Gx::connect(
        factory, "teardown",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer data) {
          auto *self = static_cast<Impl *>(data);
          if (auto *box = gtk_list_item_get_child(item))
            self->bound.erase(static_cast<Cell *>(
                g_object_get_data(G_OBJECT(box), "prism-cell")));
        },
        this);
    return factory;
  }
  static GtkListItemFactory *nameFactory() {
    auto *factory = gtk_signal_list_item_factory_new();
    Gx::connect(
        factory, "setup",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer) {
          auto *row = Gx::hbox(8);
          auto *state = new RowIcon;
          auto *icon = prism_cairo_canvas_new(
              20, 20, [state](cairo_t *cr, int w, int h, const GdkRGBA &ink) {
                Painter p(cr);
                p.translate((w - 20) / 2.0, (h - 20) / 2.0);
                const auto accent = Theme::rgba(Theme::palette().accent);
                p.setPen(withAlpha(ink, 0.78), 1.3);
                if (state->dir) {
                  p.setBrush(withAlpha(accent, 0.38));
                  p.roundedRect(2, 4.5, 8, 5, 1.4);
                  p.roundedRect(2, 7, 16, 9.5, 1.8);
                } else if (state->video) {
                  p.setBrush(withAlpha(ink, 0.10));
                  p.roundedRect(2, 4, 16, 12, 1.8);
                  p.setBrush(withAlpha(ink, 0.78));
                  p.polygon({8, 7, 8, 13, 13, 10});
                } else {
                  p.setBrush(withAlpha(ink, 0.10));
                  p.roundedRect(4.5, 2, 11, 16, 1.8);
                  p.line(7.5, 8.5, 12.5, 8.5);
                  p.line(7.5, 11.8, 12.5, 11.8);
                }
              });
          g_object_set_data_full(
              G_OBJECT(icon), "prism-row-icon", state,
              +[](gpointer data) { delete static_cast<RowIcon *>(data); });
          gtk_box_append(GTK_BOX(row), icon);
          auto *label = gtk_label_new(nullptr);
          gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
          gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
          gtk_widget_set_hexpand(label, TRUE);
          gtk_box_append(GTK_BOX(row), label);
          gtk_list_item_set_child(item, row);
        },
        nullptr);
    Gx::connect(
        factory, "bind",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer) {
          const auto *entry = entryOf(gtk_list_item_get_item(item));
          auto *row = gtk_list_item_get_child(item);
          if (!entry || !row)
            return;
          auto *icon = gtk_widget_get_first_child(row);
          auto *label = gtk_widget_get_last_child(row);
          auto *state = static_cast<RowIcon *>(
              g_object_get_data(G_OBJECT(icon), "prism-row-icon"));
          state->dir = entry->dir;
          state->video = !entry->dir && MediaTypes::isVideo(entry->name);
          gtk_widget_queue_draw(icon);
          gtk_label_set_text(GTK_LABEL(label), Gx::u8(entry->name).constData());
          gtk_widget_set_tooltip_text(row, Gx::u8(entry->path).constData());
          // The entry itself, for hit tests (drag and drop).
          auto *object =
              reinterpret_cast<PrismEntry *>(gtk_list_item_get_item(item));
          g_object_set_data_full(
              G_OBJECT(row), "prism-entry",
              new std::shared_ptr<Entry>(*object->entry), +[](gpointer data) {
                delete static_cast<std::shared_ptr<Entry> *>(data);
              });
        },
        nullptr);
    Gx::connect(
        factory, "unbind",
        +[](GtkSignalListItemFactory *, GtkListItem *item, gpointer) {
          if (auto *row = gtk_list_item_get_child(item))
            g_object_set_data(G_OBJECT(row), "prism-entry", nullptr);
        },
        nullptr);
    return factory;
  }
  static GtkListItemFactory *sizeFactory() {
    auto *factory = gtk_signal_list_item_factory_new();
    Gx::connect(
        factory, "setup",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer) {
          auto *label = gtk_label_new(nullptr);
          gtk_label_set_xalign(GTK_LABEL(label), 1.0f);
          Gx::addClass(label, "prism-dim");
          gtk_list_item_set_child(item, label);
        },
        nullptr);
    Gx::connect(
        factory, "bind",
        +[](GtkSignalListItemFactory *, GtkListItem *item,
                       gpointer) {
          const auto *entry = entryOf(gtk_list_item_get_item(item));
          auto *label = gtk_list_item_get_child(item);
          if (!entry || !label)
            return;
          const auto text =
              entry->dir ? QString()
                         : QLocale().formattedDataSize(entry->size, 1);
          gtk_label_set_text(GTK_LABEL(label), Gx::u8(text).constData());
        },
        nullptr);
    return factory;
  }
  // True when (x, y) in `view` coordinates lies on an item, not on the header,
  // a scrollbar or empty space below the last row.
  static bool onItem(GtkWidget *view, double x, double y) {
    for (auto *hit = gtk_widget_pick(view, x, y, GTK_PICK_DEFAULT);
         hit && hit != view; hit = gtk_widget_get_parent(hit)) {
      const QString node = Gx::qs(gtk_widget_get_css_name(hit));
      if (node == "header" || node == "scrollbar")
        return false;
      if (node == "row" || node == "child" || node == "cell")
        return true;
    }
    return false;
  }
  // The list item (column-view row or grid child) at (x, y) in `view`.
  static GtkWidget *itemAt(GtkWidget *view, double x, double y) {
    for (auto *hit = gtk_widget_pick(view, x, y, GTK_PICK_DEFAULT);
         hit && hit != view; hit = gtk_widget_get_parent(hit)) {
      const QString node = Gx::qs(gtk_widget_get_css_name(hit));
      if (node == "header" || node == "scrollbar")
        return nullptr;
      if (node == "row" || node == "child")
        return hit;
    }
    return nullptr;
  }
  // Entry shown by a list item (searched in its cells).
  static std::shared_ptr<Entry> entryIn(GtkWidget *widget) {
    if (auto *cell = static_cast<Cell *>(
            g_object_get_data(G_OBJECT(widget), "prism-cell")))
      return cell->entry;
    if (auto *held = static_cast<std::shared_ptr<Entry> *>(
            g_object_get_data(G_OBJECT(widget), "prism-entry")))
      return *held;
    for (auto *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child))
      if (auto found = entryIn(child))
        return found;
    return nullptr;
  }
  static std::shared_ptr<Entry> entryAt(GtkWidget *view, double x, double y) {
    auto *item = itemAt(view, x, y);
    return item ? entryIn(item) : nullptr;
  }
  QStringList dragFiles(GtkWidget *view, double x, double y) const {
    const auto entry = entryAt(view, x, y);
    if (!entry || entry->dir)
      return {};
    QStringList files{entry->path};
    const auto selected = q->selectedFiles();
    if (selected.contains(entry->path))
      for (const auto &path : selected)
        if (path != entry->path)
          files.append(path);
    return files;
  }
  static GdkContentProvider *contentFor(const QStringList &files) {
    if (files.isEmpty())
      return nullptr;
    GSList *list = nullptr;
    for (auto it = files.crbegin(); it != files.crend(); ++it)
      list = g_slist_prepend(
          list, g_file_new_for_path(QFile::encodeName(*it).constData()));
    GdkFileList *fileList = gdk_file_list_new_from_list(list);
    g_slist_free_full(list, g_object_unref);
    auto *provider = gdk_content_provider_new_typed(GDK_TYPE_FILE_LIST, fileList);
    g_boxed_free(GDK_TYPE_FILE_LIST, fileList);
    return provider;
  }
  static GdkDrag *&activeDrag() {
    static GdkDrag *drag = nullptr;
    return drag;
  }
  void watchDrags(GtkWidget *view) {
    auto *source = gtk_drag_source_new();
    // Copy only: another program must never move (remove) the original.
    gtk_drag_source_set_actions(source, GDK_ACTION_COPY);
    g_object_set_data(G_OBJECT(source), "prism-view", view);
    Gx::connect(
        source, "prepare",
        +[](GtkDragSource *source, double x, double y,
            gpointer data) -> GdkContentProvider * {
          auto *self = static_cast<Impl *>(data);
          if (self->stopped)
            return nullptr;
          auto *view =
              GTK_WIDGET(g_object_get_data(G_OBJECT(source), "prism-view"));
          const auto files = self->dragFiles(view, x, y);
          if (files.isEmpty())
            return nullptr;
          // Drag icon: a still picture of the row or thumbnail.
          if (auto *item = itemAt(view, x, y)) {
            auto *live = gtk_widget_paintable_new(item);
            auto *still = gdk_paintable_get_current_image(live);
            graphene_point_t in = Gx::point(float(x), float(y)), out;
            const bool mapped = gtk_widget_compute_point(view, item, &in, &out);
            gtk_drag_source_set_icon(source, still, mapped ? int(out.x) : 0,
                                     mapped ? int(out.y) : 0);
            g_object_unref(still);
            g_object_unref(live);
          }
          return contentFor(files);
        },
        this);
    Gx::connect(
        source, "drag-begin",
        +[](GtkDragSource *, GdkDrag *drag, gpointer data) {
          static_cast<Impl *>(data)->dragged = true;
          auto *&active = activeDrag();
          if (active)
            g_object_remove_weak_pointer(G_OBJECT(active),
                                         reinterpret_cast<gpointer *>(&active));
          active = drag;
          g_object_add_weak_pointer(G_OBJECT(drag),
                                    reinterpret_cast<gpointer *>(&active));
        },
        this);
    Gx::connect(
        source, "drag-end",
        +[](GtkDragSource *, GdkDrag *drag, gboolean, gpointer data) {
          auto *self = static_cast<Impl *>(data);
          self->clearDropFolder();
          auto *&active = activeDrag();
          if (active == drag) {
            g_object_remove_weak_pointer(G_OBJECT(active),
                                         reinterpret_cast<gpointer *>(&active));
            active = nullptr;
          }
        },
        this);
    gtk_widget_add_controller(view, GTK_EVENT_CONTROLLER(source));
  }
  void showDropFolder(GtkWidget *view, double x, double y) {
    auto *item = itemAt(view, x, y);
    const auto entry = item ? entryIn(item) : nullptr;
    if (!entry || !entry->dir)
      item = nullptr;
    if (item == dropRow)
      return;
    clearDropFolder();
    if (!item)
      return;
    dropRow = item;
    g_object_add_weak_pointer(G_OBJECT(dropRow),
                              reinterpret_cast<gpointer *>(&dropRow));
    gtk_widget_add_css_class(dropRow, "prism-drop-folder");
  }
  void clearDropFolder() {
    if (!dropRow)
      return;
    gtk_widget_remove_css_class(dropRow, "prism-drop-folder");
    g_object_remove_weak_pointer(G_OBJECT(dropRow),
                                 reinterpret_cast<gpointer *>(&dropRow));
    dropRow = nullptr;
  }
  void watchClicks(GtkWidget *view) {
    auto *legacy = gtk_event_controller_legacy_new();
    gtk_event_controller_set_propagation_phase(legacy, GTK_PHASE_CAPTURE);
    g_object_set_data(G_OBJECT(legacy), "prism-view", view);
    Gx::connect(
        legacy, "event",
        +[](GtkEventControllerLegacy *controller, GdkEvent *event,
                       gpointer data) -> gboolean {
          auto *self = static_cast<Impl *>(data);
          const auto type = gdk_event_get_event_type(event);
          if ((type != GDK_BUTTON_PRESS && type != GDK_BUTTON_RELEASE) ||
              gdk_button_event_get_button(event) != GDK_BUTTON_PRIMARY)
            return FALSE;
          // A press that became a drag is not a click.
          if (type == GDK_BUTTON_PRESS) {
            self->dragged = false;
            return FALSE;
          }
          if (self->dragged) {
            self->dragged = false;
            return FALSE;
          }
          if (gdk_event_get_modifier_state(event) &
              (GDK_CONTROL_MASK | GDK_SHIFT_MASK))
            return FALSE;
          auto *view = GTK_WIDGET(
              g_object_get_data(G_OBJECT(controller), "prism-view"));
          double sx = 0, sy = 0, nx = 0, ny = 0;
          if (!gdk_event_get_position(event, &sx, &sy))
            return FALSE;
          auto *native = gtk_widget_get_native(view);
          if (!native)
            return FALSE;
          gtk_native_get_surface_transform(native, &nx, &ny);
          graphene_point_t in = Gx::point(float(sx - nx),
                                                    float(sy - ny));
          graphene_point_t out;
          if (!gtk_widget_compute_point(GTK_WIDGET(native), view, &in, &out) ||
              !onItem(view, out.x, out.y))
            return FALSE;
          // The list updates its selection while handling this same release.
          Gx::later([self, guard = self->alive] {
            if (!*guard || self->stopped)
              return;
            bool isDir = false;
            const auto path = self->q->selectedPath(&isDir);
            if (!path.isEmpty() && !isDir && self->q->fileClicked)
              self->q->fileClicked(path);
          });
          return FALSE;
        },
        this);
    gtk_widget_add_controller(view, legacy);
  }
  // Right click on a file: select it (unless already selected), then ask for
  // the menu. Folders and empty space get no menu.
  void watchMenu(GtkWidget *view) {
    auto *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
    g_object_set_data(G_OBJECT(click), "prism-view", view);
    Gx::connect(
        click, "pressed",
        +[](GtkGestureClick *gesture, int, double x, double y, gpointer data) {
          auto *self = static_cast<Impl *>(data);
          if (self->stopped)
            return;
          auto *view =
              GTK_WIDGET(g_object_get_data(G_OBJECT(gesture), "prism-view"));
          const auto entry = entryAt(view, x, y);
          if (!entry || entry->dir)
            return;
          gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
          for (guint i = 0; i < self->entries.size(); ++i)
            if (self->entries[i] == entry) {
              if (!gtk_selection_model_is_selected(
                      GTK_SELECTION_MODEL(self->selection), i))
                gtk_selection_model_select_item(
                    GTK_SELECTION_MODEL(self->selection), i, TRUE);
              break;
            }
          gtk_widget_grab_focus(view);
          if (self->q->menuRequested)
            self->q->menuRequested(x, y);
        },
        this);
    gtk_widget_add_controller(view, GTK_EVENT_CONTROLLER(click));
  }
  void watchDelete(GtkWidget *view) {
    for (guint key : {GDK_KEY_Delete, GDK_KEY_KP_Delete})
      Gx::shortcut(view, key, Gx::NoModifier, [this] {
        if (!stopped && q->deleteRequested)
          q->deleteRequested();
      });
  }
  void activate(guint position) {
    if (position >= entries.size() || !q->activated)
      return;
    const auto entry = entries[position];
    q->activated(entry->path, entry->dir);
  }
  void retitle() {
    gtk_column_view_column_set_title(nameColumn,
                                     Gx::u8(Ui::tr("Nazwa")).constData());
    gtk_column_view_column_set_title(sizeColumn,
                                     Gx::u8(Ui::tr("Rozmiar")).constData());
    for (auto *cell : bound)
      describe(cell);
  }
  void build() {
    store = g_list_store_new(prism_entry_get_type());
    selection = gtk_multi_selection_new(G_LIST_MODEL(g_object_ref(store)));
    Gx::on(selection, "selection-changed", [this] {
      if (q->selectionChanged && !stopped)
        q->selectionChanged();
    });

    columnView = gtk_column_view_new(GTK_SELECTION_MODEL(g_object_ref(selection)));
    gtk_column_view_set_show_row_separators(GTK_COLUMN_VIEW(columnView), FALSE);
    gtk_column_view_set_show_column_separators(GTK_COLUMN_VIEW(columnView),
                                               FALSE);
    gtk_column_view_set_reorderable(GTK_COLUMN_VIEW(columnView), FALSE);
    nameColumn = gtk_column_view_column_new(nullptr, nameFactory());
    gtk_column_view_column_set_expand(nameColumn, TRUE);
    gtk_column_view_append_column(GTK_COLUMN_VIEW(columnView), nameColumn);
    sizeColumn = gtk_column_view_column_new(nullptr, sizeFactory());
    gtk_column_view_column_set_fixed_width(sizeColumn, 92);
    gtk_column_view_append_column(GTK_COLUMN_VIEW(columnView), sizeColumn);
    // The column view holds its columns; drop the creation references so the
    // columns die with the view (they leaked once per window before).
    g_object_unref(nameColumn);
    g_object_unref(sizeColumn);
    Ui::accessible(columnView, "Pliki i katalogi zdjęć");
    Gx::connect(columnView, "activate",
                     +[](GtkColumnView *, guint position,
                                    gpointer data) {
                       static_cast<Impl *>(data)->activate(position);
                     },
                     this);
    watchClicks(columnView);
    watchDrags(columnView);
    watchMenu(columnView);
    watchDelete(columnView);
    listScroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(listScroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(listScroll), columnView);

    gridView = gtk_grid_view_new(GTK_SELECTION_MODEL(g_object_ref(selection)),
                                 gridFactory());
    gtk_grid_view_set_min_columns(GTK_GRID_VIEW(gridView), 1);
    // GTK keeps max-columns × 30 rows of cells bound, each holding its own
    // texture, so the cap follows the panel width (fitColumns) instead of a
    // fixed 48: at 48 a five-column panel bound about 1500 cells.
    gtk_grid_view_set_max_columns(GTK_GRID_VIEW(gridView), 8);
    Ui::accessible(gridView, "Miniatury zdjęć i katalogów");
    Gx::connect(gridView, "activate",
                     +[](GtkGridView *, guint position,
                                    gpointer data) {
                       static_cast<Impl *>(data)->activate(position);
                     },
                     this);
    watchClicks(gridView);
    watchDrags(gridView);
    watchMenu(gridView);
    watchDelete(gridView);
    gridScroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(gridScroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(gridScroll), gridView);
    // Scrolling drops queued decodes for cells that left the viewport; cells
    // still visible ask again once the frame has been laid out.
    Gx::on(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(gridScroll)),
           "value-changed", [this] {
             if (stopped || !cache)
               return;
             cache->discardRequests();
             rebindDelay.start();
           });

    stack = gtk_stack_new();
    gtk_stack_set_hhomogeneous(GTK_STACK(stack), TRUE);
    gtk_stack_add_named(GTK_STACK(stack), listScroll, "list");
    gtk_stack_add_named(GTK_STACK(stack), gridScroll, "grid");
    gtk_widget_set_vexpand(stack, TRUE);
    gtk_widget_set_hexpand(stack, TRUE);
    root = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(root), stack);
    waitCard = Gx::vbox(10);
    Gx::addClass(waitCard, "prism-wait");
    gtk_widget_set_halign(waitCard, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(waitCard, GTK_ALIGN_CENTER);
    Gx::margins(waitCard, 12, 12, 12, 12);
    waitText = Ui::label({});
    gtk_label_set_wrap(GTK_LABEL(waitText), TRUE);
    gtk_label_set_xalign(GTK_LABEL(waitText), 0.5f);
    gtk_label_set_justify(GTK_LABEL(waitText), GTK_JUSTIFY_CENTER);
    gtk_label_set_max_width_chars(GTK_LABEL(waitText), 26);
    gtk_box_append(GTK_BOX(waitCard), waitText);
    waitButton = Ui::button({}, "Przerwij", {}, [this] {
      if (listing.asking())
        q->cancelListing();
      else
        scan();
    });
    gtk_widget_set_halign(waitButton, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(waitCard), waitButton);
    gtk_widget_set_visible(waitCard, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(root), waitCard);
    // Both views report their width on every allocation, so the cap is
    // ready before the grid is first shown.
    for (auto *scroll : {listScroll, gridScroll})
      Gx::on(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(scroll)),
             "notify::page-size", [this] {
               if (!stopped)
                 columnsDelay.start();
             });
    retitle();
    Ui::dynamic(columnView, [this] { retitle(); });
    g_object_add_weak_pointer(G_OBJECT(stack),
                              reinterpret_cast<gpointer *>(&stack));
  }
};

LibraryPane::LibraryPane(ThumbnailCache *thumbnails, bool photosOnly)
    : d(new Impl(this, thumbnails, photosOnly)) {
  auto *impl = d.get();
  d->listing.answered = [impl](const QString &folder, Listing result) {
    impl->listed(folder, std::move(result));
  };
  d->rescanDelay.setSingleShot(true);
  d->rescanDelay.setInterval(350);
  QObject::connect(&d->rescanDelay, &QTimer::timeout, impl,
                   [impl] { impl->scan(); });
  d->columnsDelay.setSingleShot(true);
  d->columnsDelay.setInterval(0);
  QObject::connect(&d->columnsDelay, &QTimer::timeout, impl,
                   [impl] { impl->fitColumns(); });
  d->waitDelay.setSingleShot(true);
  QObject::connect(&d->waitDelay, &QTimer::timeout, impl,
                   [impl] { impl->waited(); });
  d->rebindDelay.setSingleShot(true);
  d->rebindDelay.setInterval(16);
  QObject::connect(&d->rebindDelay, &QTimer::timeout, impl,
                   [impl] { impl->rebindThumbnails(); });
  QObject::connect(&d->changes, &QFileSystemWatcher::directoryChanged, impl,
                   [impl] {
                     if (!impl->stopped)
                       impl->rescanDelay.start();
                   });
  if (thumbnails)
    QObject::connect(thumbnails, &ThumbnailCache::changed, impl,
                     [impl] { impl->rebindThumbnails(); });
  d->build();
}
LibraryPane::~LibraryPane() {
  *d->alive = false;
  d->clearDropFolder(); // its weak pointer lives in this object
  stop();
  d->listing.wait();
  // Destroyed before its window: remove both views (and with them every
  // factory and controller that points back at this object).
  if (d->stack) {
    g_object_remove_weak_pointer(G_OBJECT(d->stack),
                                 reinterpret_cast<gpointer *>(&d->stack));
    gtk_column_view_set_model(GTK_COLUMN_VIEW(d->columnView), nullptr);
    gtk_grid_view_set_model(GTK_GRID_VIEW(d->gridView), nullptr);
    gtk_stack_remove(GTK_STACK(d->stack), d->listScroll);
    gtk_stack_remove(GTK_STACK(d->stack), d->gridScroll);
  }
  d->bound.clear();
  if (d->selection)
    g_signal_handlers_disconnect_matched(d->selection, G_SIGNAL_MATCH_ID,
                                         g_signal_lookup("selection-changed",
                                                         GTK_TYPE_SELECTION_MODEL),
                                         0, nullptr, nullptr, nullptr);
  g_clear_object(&d->selection);
  g_clear_object(&d->store);
}
void LibraryPane::stop() {
  d->stopped = true;
  d->listing.stop();
  d->rescanDelay.stop();
  d->rebindDelay.stop();
  d->columnsDelay.stop();
  d->waitDelay.stop();
  d->changes.disconnect(d.get());
  if (d->cache)
    QObject::disconnect(d->cache, nullptr, d.get(), nullptr);
}
GtkWidget *LibraryPane::widget() const { return d->root; }
bool LibraryPane::waiting() const {
  return d->listing.asking() && gtk_widget_get_visible(d->waitCard);
}
void LibraryPane::cancelListing() {
  if (d->stopped || !d->listing.asking())
    return;
  d->listing.cancel();
  d->waitDelay.stop();
  d->pendingSelect.clear();
  d->wait("Przerwano wczytywanie listy plików.", "Spróbuj ponownie");
  if (cancelled)
    cancelled();
}
GtkWidget *LibraryPane::focusWidget() const {
  return d->mode == List ? d->columnView : d->gridView;
}
LibraryPane::Mode LibraryPane::mode() const { return d->mode; }
void LibraryPane::setMode(Mode mode) {
  d->mode = mode;
  gtk_stack_set_visible_child_name(GTK_STACK(d->stack),
                                   mode == List ? "list" : "grid");
  if (mode == Thumbnails)
    d->rebindDelay.start();
}
QString LibraryPane::directory() const { return d->directory; }
void LibraryPane::setDirectory(const QString &absolutePath) {
  if (d->stopped || absolutePath == d->directory)
    return;
  if (!d->changes.directories().isEmpty())
    d->changes.removePaths(d->changes.directories());
  d->directory = absolutePath;
  d->pendingSelect.clear();
  d->entries.clear();
  d->publish({});
  // A disk that does not answer now is watched once its listing arrives. A
  // server reports no changes, and asking to watch it could hold the window.
  if (!SftpPlaces::contains(absolutePath) &&
      PathProbe::isDir(absolutePath) == PathProbe::Answer::Yes)
    d->changes.addPath(absolutePath);
  if (d->cache)
    d->cache->startOver();
  d->scan();
}
void LibraryPane::refresh() { d->scan(); }
void LibraryPane::releaseMemory() { d->textures.clear(); }
int LibraryPane::textureKiB() const { return d->textures.totalCost(); }
bool LibraryPane::idle() const { return d->listing.idle(); }
void LibraryPane::setSort(int column, bool descending) {
  if (d->sortColumn == column && d->descending == descending)
    return;
  d->sortColumn = column;
  d->descending = descending;
  const auto keep = d->selectedPaths();
  Impl::sort(d->entries, column, descending);
  d->publish(keep);
}
void LibraryPane::setPhotosOnly(bool enabled) {
  if (d->photosOnly == enabled)
    return;
  d->photosOnly = enabled;
  d->scan();
}
QStringList LibraryPane::selectedFiles() const {
  QStringList result;
  GtkBitset *set =
      gtk_selection_model_get_selection(GTK_SELECTION_MODEL(d->selection));
  GtkBitsetIter iter;
  guint position = 0;
  if (gtk_bitset_iter_init_first(&iter, set, &position))
    do {
      if (position < d->entries.size() && !d->entries[position]->dir)
        result.append(d->entries[position]->path);
    } while (gtk_bitset_iter_next(&iter, &position));
  gtk_bitset_unref(set);
  return result;
}
int LibraryPane::selectedFolderCount() const {
  int folders = 0;
  GtkBitset *set =
      gtk_selection_model_get_selection(GTK_SELECTION_MODEL(d->selection));
  GtkBitsetIter iter;
  guint position = 0;
  if (gtk_bitset_iter_init_first(&iter, set, &position))
    do {
      folders += position < d->entries.size() && d->entries[position]->dir;
    } while (gtk_bitset_iter_next(&iter, &position));
  gtk_bitset_unref(set);
  return folders;
}
QString LibraryPane::selectedPath(bool *isDirectory, qint64 *size,
                                  qint64 *modifiedMs) const {
  GtkBitset *set =
      gtk_selection_model_get_selection(GTK_SELECTION_MODEL(d->selection));
  QString result;
  if (gtk_bitset_get_size(set) == 1) {
    const guint position = gtk_bitset_get_nth(set, 0);
    if (position < d->entries.size()) {
      const auto &entry = *d->entries[position];
      result = entry.path;
      if (isDirectory)
        *isDirectory = entry.dir;
      if (size)
        *size = entry.size;
      if (modifiedMs)
        *modifiedMs = entry.modified;
    }
  }
  gtk_bitset_unref(set);
  return result;
}
void LibraryPane::select(const QString &path) {
  if (d->listing.asking()) {
    d->pendingSelect = path;
    return;
  }
  for (guint i = 0; i < d->entries.size(); ++i)
    if (d->entries[i]->path == path) {
      // Keep a multi-selection (e.g. two files chosen for comparison) intact.
      if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(d->selection),
                                           i))
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(d->selection), i,
                                        TRUE);
      // Scroll only a realized view; an unmapped one has no row geometry yet.
      if (d->mode == List && gtk_widget_get_mapped(d->columnView))
        gtk_column_view_scroll_to(GTK_COLUMN_VIEW(d->columnView), i, nullptr,
                                  GTK_LIST_SCROLL_NONE, nullptr);
      else if (d->mode == Thumbnails && gtk_widget_get_mapped(d->gridView))
        gtk_grid_view_scroll_to(GTK_GRID_VIEW(d->gridView), i,
                                GTK_LIST_SCROLL_NONE, nullptr);
      return;
    }
}
void LibraryPane::focusEntries() {
  auto *view = focusWidget();
  if (!gtk_widget_get_mapped(view))
    return;
  guint position = GTK_INVALID_LIST_POSITION;
  if (GtkBitset *chosen =
          gtk_selection_model_get_selection(GTK_SELECTION_MODEL(d->selection))) {
    if (!gtk_bitset_is_empty(chosen))
      position = gtk_bitset_get_minimum(chosen);
    gtk_bitset_unref(chosen);
  }
  if (position == GTK_INVALID_LIST_POSITION) {
    // The view's own cursor, when it has one, takes the keyboard.
    gtk_widget_grab_focus(view);
    auto *focus = gtk_root_get_focus(gtk_widget_get_root(view));
    const bool onEntry = focus && focus != view && !GTK_IS_LIST_BASE(focus) &&
                         gtk_widget_is_ancestor(focus, view);
    if (onEntry || d->entries.empty())
      return;
    position = 0;
  }
  if (position >= d->entries.size())
    return;
  // The cursor moves to the entry (GTK moves the keyboard with it only when
  // the view already has the keyboard), then the keyboard follows it.
  if (d->mode == List)
    gtk_column_view_scroll_to(GTK_COLUMN_VIEW(d->columnView), position, nullptr,
                              GTK_LIST_SCROLL_FOCUS, nullptr);
  else
    gtk_grid_view_scroll_to(GTK_GRID_VIEW(d->gridView), position,
                            GTK_LIST_SCROLL_FOCUS, nullptr);
  gtk_widget_grab_focus(view);
}
void LibraryPane::refreshThumbnails() { d->rebindThumbnails(); }
int LibraryPane::count() const { return int(d->entries.size()); }
bool LibraryPane::scanning() const { return d->listing.asking(); }
QStringList LibraryPane::names() const {
  QStringList result;
  for (const auto &e : d->entries)
    result.append(e->name);
  return result;
}
bool LibraryPane::entryAt(double x, double y) const {
  return Impl::onItem(focusWidget(), x, y);
}
QString LibraryPane::pathAt(double x, double y, bool *isDirectory) const {
  const auto entry = Impl::entryAt(focusWidget(), x, y);
  if (isDirectory)
    *isDirectory = entry && entry->dir;
  return entry ? entry->path : QString();
}
bool LibraryPane::pointOf(const QString &path, double *x, double *y) const {
  auto *view = focusWidget();
  std::function<GtkWidget *(GtkWidget *)> search =
      [&](GtkWidget *widget) -> GtkWidget * {
    const QString node = Gx::qs(gtk_widget_get_css_name(widget));
    if ((node == "row" || node == "child") && gtk_widget_get_mapped(widget)) {
      const auto entry = Impl::entryIn(widget);
      if (entry && entry->path == path)
        return widget;
    }
    for (auto *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child))
      if (auto *found = search(child))
        return found;
    return nullptr;
  };
  auto *item = search(view);
  graphene_rect_t bounds;
  if (!item || !gtk_widget_compute_bounds(item, view, &bounds))
    return false;
  *x = bounds.origin.x + bounds.size.width / 2;
  *y = bounds.origin.y + bounds.size.height / 2;
  return true;
}
QStringList LibraryPane::dragFiles(double x, double y) const {
  return d->dragFiles(focusWidget(), x, y);
}
GdkContentProvider *LibraryPane::dragContent(double x, double y) const {
  return Impl::contentFor(dragFiles(x, y));
}
bool LibraryPane::ownsDrag(GdkDrag *drag) {
  return drag && drag == Impl::activeDrag();
}
void LibraryPane::showDropFolder(double x, double y) {
  d->showDropFolder(focusWidget(), x, y);
}
void LibraryPane::clearDropFolder() { d->clearDropFolder(); }
bool LibraryPane::activateRow(int row) {
  if (row < 0 || row >= count())
    return false;
  d->activate(guint(row));
  return true;
}
void LibraryPane::selectRows(const QList<int> &rows) {
  gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(d->selection));
  for (int row : rows)
    if (row >= 0 && row < count())
      gtk_selection_model_select_item(GTK_SELECTION_MODEL(d->selection),
                                      guint(row), FALSE);
}

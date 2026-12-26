#include "server.h"
#include "dialogs.h"
#include "ui_text.h"
#include <QRegularExpression>
#include <algorithm>
#include <vector>
namespace {
QString entryText(GtkWidget *entry) {
  return Gx::qs(gtk_editable_get_text(GTK_EDITABLE(entry)));
}
void setEntry(GtkWidget *entry, const QString &text) {
  gtk_editable_set_text(GTK_EDITABLE(entry), Gx::u8(text).constData());
}
GtkWidget *wrapped(const char *cssClass) {
  auto *label = Ui::label({}, cssClass);
  gtk_label_set_wrap(GTK_LABEL(label), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_max_width_chars(GTK_LABEL(label), 64);
  return label;
}
} // namespace

struct ServerAccess::Impl {
  struct Server {
    std::unique_ptr<SftpLink> link;
    SftpPlace place;
    SftpLink::State before = SftpLink::State::Off;
    bool slow = false;
  };
  static constexpr int width = 580, listHeight = 260;
  ServerAccess *q = nullptr;
  GtkWindow *parent = nullptr;
  SftpLink::Setup setup;
  std::vector<std::unique_ptr<Server>> servers;
  Server *busy = nullptr; // the one being connected or opened by the user
  bool stopped = false;
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);
  QString lastQuestion; // of this login: the same again is a wrong password
  Dialogs::Shell s;
  GtkWidget *list = nullptr, *scroll = nullptr, *address = nullptr,
            *folder = nullptr, *port = nullptr, *message = nullptr,
            *detail = nullptr, *copy = nullptr, *connect = nullptr,
            *cancel = nullptr, *disconnect = nullptr, *forget = nullptr;
  GtkWidget *secret = nullptr; // the open question for a password
  std::function<void(bool)> answerSecret;
  QList<SftpPlace> saved;

  // --------------------------------------------------------- connections ---
  static QString folderOf(const SftpPlace &place) {
    return SftpPlaces::root() + "/" + place.name();
  }
  Server *serverOf(const QString &connection) const {
    for (const auto &server : servers)
      if (server->link->state() != SftpLink::State::Off &&
          server->link->folder() == connection)
        return server.get();
    return nullptr;
  }
  Server *serverFor(const SftpPlace &place) {
    if (auto *known = serverOf(folderOf(place)))
      return known;
    for (const auto &server : servers)
      if (server->link->state() == SftpLink::State::Off)
        return server.get();
    servers.push_back(std::make_unique<Server>());
    auto *server = servers.back().get();
    server->link = std::make_unique<SftpLink>(setup);
    auto *link = server->link.get();
    link->opened = [this, server](const QString &path) {
      if (busy != server)
        return;
      busy = nullptr;
      SftpPlaces::remember(server->place);
      q->hide();
      if (q->opened)
        q->opened(path);
    };
    link->failed = [this, server](const QString &text, const QString &more) {
      if (busy == server)
        busy = nullptr;
      closeQuestion();
      say(text.isEmpty() ? QString("Nie połączono.") : text, more,
          setup.tools.rootOnly && more.startsWith("doas "));
      raise();
    };
    link->asked = [this, server](const AskPass::Question &question) {
      ask(server, question);
    };
    link->questionGone = [this] {
      closeQuestion();
      progress();
    };
    link->changed = [this, server] { changed(server); };
    return server;
  }
  void open(const SftpPlace &place) {
    if (stopped)
      return;
    if (busy)
      q->cancel();
    auto *server = serverFor(place);
    server->place = place;
    busy = server;
    lastQuestion.clear();
    progress();
    server->link->open(place);
    refresh();
  }
  void changed(Server *server) {
    using State = SftpLink::State;
    const State now = server->link->state(), before = server->before;
    const bool slow = server->link->slow(), wasSlow = server->slow;
    server->before = now;
    server->slow = slow;
    if (stopped)
      return;
    const auto report = [&](const QString &text) {
      if (q->status)
        q->status(QString(text).arg(server->place.address()));
    };
    if (now == State::Again && before == State::On)
      report("Połączenie z serwerem %1 zostało przerwane. Łączę ponownie…");
    else if (now == State::Lost)
      report("Połączenie z serwerem %1 zostało przerwane. Połącz się ponownie: "
             "Ctrl+Alt+U.");
    else if (now == State::On && before == State::Again) {
      report("Serwer %1 jest znów połączony.");
      if (q->restored)
        q->restored(server->link->folder());
    } else if (now == State::On && slow && !wasSlow)
      report("Serwer %1 nie odpowiada. Czekam; rozłączysz go w oknie "
             "Ctrl+Alt+U.");
    else if (now == State::On && !slow && wasSlow)
      report("Serwer %1 znów odpowiada.");
    refresh();
  }

  // ----------------------------------------------------------- questions ---
  void closeQuestion() {
    secret = nullptr;
    answerSecret = {};
    Dialogs::dismissAll(s.window);
  }
  void ask(Server *server, const AskPass::Question &question) {
    if (busy != server || stopped) {
      server->link->answer({});
      return;
    }
    raise();
    const auto reply = [this, live = alive, server](bool yes) {
      if (!*live)
        return;
      server->link->answer(yes ? std::optional<QByteArray>("yes")
                               : std::nullopt);
      if (busy)
        progress();
    };
    switch (question.kind) {
    case AskPass::Question::Notice:
      say("Potwierdź logowanie na kluczu sprzętowym (dotknij go).",
          question.text);
      return;
    case AskPass::Question::Confirm:
      Dialogs::message(s.window, "Klucz SSH",
                       "Program SSH pyta, czy wolno użyć klucza.",
                       question.text, {"&Anuluj", "&Zezwól"}, 0, 0,
                       [reply](int index) { reply(index == 1); });
      return;
    case AskPass::Question::Server: {
      static const QRegularExpression print("(\\S+) key fingerprint is:? (\\S+)");
      const auto match = print.match(question.text);
      Dialogs::message(
          s.window, "Nowy serwer",
          "Łączysz się z tym serwerem pierwszy raz. Porównaj odcisk jego "
          "klucza z tym, który podaje właściciel serwera. Gdy się zgadza, "
          "serwer zostanie zapamiętany i to pytanie się nie powtórzy.",
          match.hasMatch() ? server->place.address() + "\n" +
                                 match.captured(1) + " " +
                                 match.captured(2).remove(
                                     QRegularExpression("\\.$"))
                           : question.text,
          {"&Anuluj", "&Zaufaj i połącz"}, 0, 0,
          [reply](int index) { reply(index == 1); });
      return;
    }
    case AskPass::Question::Secret:
      askSecret(server, question.text);
    }
  }
  void askSecret(Server *server, const QString &text) {
    const bool again = lastQuestion == text;
    lastQuestion = text;
    const bool key = text.contains("passphrase", Qt::CaseInsensitive);
    auto open = Dialogs::askSecret(
        s.window, "Logowanie",
        again ? "Hasło nie zostało przyjęte. Spróbuj ponownie."
        : key ? "Klucz SSH jest chroniony hasłem. Program nigdzie go nie "
                "zapisuje. Puste pole pomija ten klucz."
              : "Serwer prosi o hasło. Program nigdzie go nie zapisuje.",
        text, "&Zaloguj",
        [this, live = alive, server](std::optional<QByteArray> given) {
          if (!*live)
            return;
          secret = nullptr;
          answerSecret = {};
          server->link->answer(std::move(given));
          if (busy)
            progress();
        });
    secret = open.entry;
    answerSecret = std::move(open.done);
  }

  // -------------------------------------------------------------- window ---
  void say(const QString &text, const QString &more = {}, bool command = false) {
    Ui::text(message, text);
    Ui::literal(detail, more);
    gtk_widget_set_visible(detail, !more.isEmpty());
    gtk_widget_set_visible(copy, command);
    refresh();
  }
  void progress() { say("Łączę z serwerem…"); }
  void raise() {
    const bool shown = q->visible();
    if (!shown) {
      listSaved();
      // As high as its content is now, not as it was the last time.
      gtk_window_set_default_size(s.window, width, -1);
    }
    refresh();
    gtk_window_present(s.window);
    if (!shown)
      gtk_widget_grab_focus(address);
  }
  void idle() {
    setup.tools = setup.ssh.isEmpty() ? SftpTools::find() : setup.tools;
    if (setup.tools.ready())
      say("Zdjęcia i filmy z serwera są tylko do odczytu. Program używa kluczy "
          "i ustawień z ~/.ssh, a gdy trzeba, pyta o hasło.");
    else
      say("Ta funkcja potrzebuje programów sshfs i ssh. Zainstaluj je tym "
          "poleceniem, a potem otwórz to okno ponownie:",
          SftpTools::installCommand(), true);
  }
  std::optional<SftpPlace> typed() const {
    auto place = SftpPlace::parse(entryText(address));
    if (!place)
      return {};
    const QString inside = SftpPlace::tidyFolder(entryText(folder));
    if (!inside.isEmpty())
      place->folder = inside;
    const QString number = entryText(port).trimmed();
    if (!number.isEmpty()) {
      bool ok = false;
      place->port = number.toInt(&ok);
      if (!ok || place->port < 1)
        return {};
    }
    if (!place->valid())
      return {};
    return place;
  }
  void show(const SftpPlace &place) {
    auto bare = place;
    bare.port = 0;
    setEntry(address, bare.address());
    setEntry(folder, place.folder);
    setEntry(port, place.port ? QString::number(place.port) : QString());
  }
  void connectTyped() {
    if (!gtk_widget_get_sensitive(connect))
      return;
    if (const auto place = typed())
      open(*place);
    else
      say("Wpisz adres w postaci użytkownik@serwer. Port to liczba od 1 do "
          "65535, a hasło podasz w osobnym oknie.");
  }
  // Buttons follow what is typed and what is connected.
  void refresh() {
    if (!s.window || stopped)
      return;
    const auto place = typed();
    auto *server = place ? serverOf(folderOf(*place)) : nullptr;
    gtk_widget_set_sensitive(connect, setup.tools.ready() && !busy);
    gtk_widget_set_visible(cancel, busy != nullptr);
    gtk_widget_set_visible(disconnect, server && server != busy);
    gtk_widget_set_visible(forget, place && !busy && saved.contains(*place));
  }
  void listSaved() {
    saved = SftpPlaces::read();
    gtk_list_box_remove_all(GTK_LIST_BOX(list));
    for (const auto &place : std::as_const(saved)) {
      Dialogs::Choice choice;
      choice.icon = "server";
      choice.name = place.address();
      choice.detail = place.folder.isEmpty() ? Ui::tr("Katalog domowy")
                                             : place.folder;
      auto *server = serverOf(folderOf(place));
      if (server && server->link->state() == SftpLink::State::On)
        choice.state = "Połączono";
      gtk_list_box_append(GTK_LIST_BOX(list), Dialogs::choiceRow(choice));
    }
    gtk_widget_set_visible(scroll, !saved.isEmpty());
    // Whole rows: the rest of the window must not squeeze the list.
    int height = 0;
    gtk_widget_measure(list, GTK_ORIENTATION_VERTICAL, -1, nullptr, &height,
                       nullptr, nullptr);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll),
                                               std::min(height, listHeight));
  }
  void build() {
    s = Dialogs::shell(parent, "Połącz z serwerem · ky-prism", "BIBLIOTEKA",
                       "Połącz z serwerem (SFTP)", width, -1, false);
    *s.close = [this] {
      q->cancel();
      q->hide();
    };
    list = gtk_list_box_new();
    Gx::addClass(list, "prism-choices");
    Ui::accessible(list, "Zapisane serwery");
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), FALSE);
    Gx::on(list, "row-selected", [this] {
      auto *row = gtk_list_box_get_selected_row(GTK_LIST_BOX(list));
      const int index = row ? gtk_list_box_row_get_index(row) : -1;
      if (index >= 0 && index < saved.size())
        show(saved.at(index));
    });
    Gx::on(list, "row-activated", [this] { connectTyped(); });
    scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(
        GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll),
                                               listHeight);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
    gtk_box_append(GTK_BOX(s.body), scroll);
    const auto field = [&](GtkWidget *into, const char *caption,
                           const char *hint, bool wide) {
      auto *column = Gx::vbox(4);
      gtk_widget_set_hexpand(column, wide);
      gtk_box_append(GTK_BOX(column), Ui::label(caption, "prism-dim"));
      auto *entry = gtk_entry_new();
      Ui::placeholder(entry, hint);
      Ui::accessible(entry, caption);
      gtk_widget_set_hexpand(entry, wide);
      gtk_box_append(GTK_BOX(column), entry);
      gtk_box_append(GTK_BOX(into), column);
      Gx::on(entry, "activate", [this] { connectTyped(); });
      Gx::on(entry, "changed", [this] { refresh(); });
      return entry;
    };
    auto *first = Gx::hbox(10);
    address = field(first, "Serwer", "użytkownik@serwer", true);
    port = field(first, "Port", "22", false);
    gtk_editable_set_width_chars(GTK_EDITABLE(port), 6);
    gtk_editable_set_max_width_chars(GTK_EDITABLE(port), 6);
    gtk_box_append(GTK_BOX(s.body), first);
    folder = field(s.body, "Folder na serwerze",
                   "puste: katalog domowy, np. Zdjęcia albo /srv/foto", true);
    message = wrapped("prism-dim");
    gtk_box_append(GTK_BOX(s.body), message);
    detail = wrapped("prism-card");
    gtk_label_set_selectable(GTK_LABEL(detail), TRUE);
    gtk_widget_set_can_focus(detail, FALSE);
    gtk_box_append(GTK_BOX(s.body), detail);
    copy = Ui::button("clipboard", "&Kopiuj polecenie", {}, [this] {
      gdk_clipboard_set_text(gtk_widget_get_clipboard(detail),
                             gtk_label_get_text(GTK_LABEL(detail)));
    });
    gtk_widget_set_halign(copy, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(s.body), copy);
    auto *row = Gx::hbox(8);
    connect = Ui::button("server", "&Połącz", {}, [this] { connectTyped(); });
    Gx::addClass(connect, "suggested");
    gtk_box_append(GTK_BOX(row), connect);
    cancel = Ui::button({}, "Przer&wij łączenie", {}, [this] { q->cancel(); });
    gtk_box_append(GTK_BOX(row), cancel);
    disconnect = Ui::button({}, "&Rozłącz", {}, [this] {
      if (const auto place = typed())
        q->disconnect(folderOf(*place));
    });
    gtk_box_append(GTK_BOX(row), disconnect);
    forget = Ui::button("trash", "&Usuń z listy", {}, [this] {
      if (const auto place = typed()) {
        SftpPlaces::forget(*place);
        listSaved();
        refresh();
      }
    });
    gtk_box_append(GTK_BOX(row), forget);
    auto *space = Gx::hbox();
    gtk_widget_set_hexpand(space, TRUE);
    gtk_box_append(GTK_BOX(row), space);
    auto close = s.close;
    gtk_box_append(GTK_BOX(row),
                   Ui::button({}, "&Zamknij", {}, [close] { (*close)(); }));
    gtk_box_append(GTK_BOX(s.body), row);
  }
};

ServerAccess::ServerAccess(GtkWindow *parent, SftpLink::Setup setup)
    : d(new Impl) {
  d->q = this;
  d->parent = parent;
  d->setup = std::move(setup);
  d->build();
  d->idle();
}
ServerAccess::~ServerAccess() {
  shutdown();
  d->servers.clear();
  gtk_window_destroy(d->s.window);
}
void ServerAccess::present() {
  if (d->stopped)
    return;
  if (!visible() && !d->busy)
    d->idle(); // looks for the programs again
  d->raise();
}
void ServerAccess::hide() {
  gtk_widget_set_visible(GTK_WIDGET(d->s.window), FALSE);
}
bool ServerAccess::openPath(const QString &path) {
  const auto place = SftpPlaces::placeOf(path);
  if (!place || d->stopped)
    return false;
  present();
  connectTo(*place);
  return true;
}
void ServerAccess::connectTo(const SftpPlace &place) {
  d->show(place);
  d->connectTyped();
}
void ServerAccess::cancel() {
  if (!d->busy)
    return;
  auto *server = d->busy;
  d->busy = nullptr;
  d->closeQuestion();
  if (server->link->state() != SftpLink::State::On)
    server->link->close();
  if (!d->stopped)
    d->say("Przerwano łączenie z serwerem.");
}
void ServerAccess::disconnect(const QString &path) {
  auto *server = d->serverOf(SftpPlaces::connectionOf(path));
  if (!server || d->stopped)
    return;
  if (d->busy == server)
    cancel();
  const QString folder = server->link->folder();
  server->link->close();
  d->changed(server);
  d->listSaved();
  if (d->setup.tools.rootOnly)
    d->say("Folder podłączył root. Odłącz go tym poleceniem:",
           "doas umount '" + QString(folder).replace("'", "'\\''") + "'", true);
  else
    d->say("Rozłączono.");
  if (left)
    left(folder);
}
void ServerAccess::shutdown() {
  if (d->stopped)
    return;
  d->stopped = true;
  *d->alive = false;
  d->busy = nullptr;
  d->closeQuestion();
  for (const auto &server : d->servers)
    server->link->close();
}
bool ServerAccess::connecting() const { return d->busy != nullptr; }
bool ServerAccess::visible() const {
  return gtk_widget_get_visible(GTK_WIDGET(d->s.window));
}
GtkWindow *ServerAccess::window() const { return d->s.window; }
QString ServerAccess::messageText() const {
  return Gx::qs(gtk_label_get_text(GTK_LABEL(d->message)));
}
bool ServerAccess::answerForTest(const QByteArray &text) {
  if (!d->secret || !d->answerSecret)
    return false;
  gtk_editable_set_text(GTK_EDITABLE(d->secret), text.constData());
  auto done = d->answerSecret;
  done(true);
  return true;
}

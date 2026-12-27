#pragma once
#include "gtkbase.h"
#include <QList>
#include <QStringList>
#include <functional>
#include <memory>
#include <optional>

class Favorites;
struct UsbEntry;

namespace Dialogs {
// Frameless glass dialog window with a draggable header and a close button.
// A height of -1 follows the content; any other number, however small, makes
// GTK squeeze scrolled content down to its minimum.
struct Shell {
  GtkWindow *window = nullptr;
  GtkWidget *root = nullptr, *header = nullptr, *body = nullptr,
            *heading = nullptr;
  // Invoked by the close button, Esc and Ctrl+W. Default: hide the window.
  std::shared_ptr<Gx::Callback> close = std::make_shared<Gx::Callback>();
};
Shell shell(GtkWindow *parent, const QString &title, const QString &eyebrow,
            const QString &heading, int width, int height, bool modal);
// Modal question. `done` receives the pressed button index, or `cancel` when
// the dialog is dismissed.
void message(GtkWindow *parent, const QString &title, const QString &text,
             const QString &detail, const QStringList &buttons,
             int defaultButton, int cancelButton,
             std::function<void(int)> done);
// Commands for the user's own terminal, each with a button that copies it.
struct Command {
  QString caption, text; // the caption through the catalogue
};
void commands(GtkWindow *parent, const QString &title, const QString &text,
              const QList<Command> &list, const QString &note);
// Modal choice of one row; -1 when cancelled. Name and detail are shown
// verbatim, the state and its tip through the catalogue; a state that needs a
// tip is drawn dimmed.
struct Choice {
  QString icon, name, detail, state, stateTip;
};
void choose(GtkWindow *parent, const QString &title, const QString &text,
            const QList<Choice> &choices, const QString &button,
            std::function<void(int)> done);
GtkWidget *choiceRow(const Choice &choice); // a row of such a list
// Modal question for a password. The entry keeps it in memory that is wiped
// and never swapped out; nothing when cancelled. Owners that go away use
// dismissAll(). `done(true)` accepts what is typed, as the button does.
struct Secret {
  GtkWidget *entry;
  std::function<void(bool)> done;
};
Secret askSecret(GtkWindow *parent, const QString &title, const QString &text,
                 const QString &detail, const QString &button,
                 std::function<void(std::optional<QByteArray>)> done);
// The same for the attached drives.
void chooseDrive(GtkWindow *parent, const QList<UsbEntry> &drives,
                 std::function<void(int)> done);
// System (portal) choosers; empty string when cancelled.
void chooseFolder(GtkWindow *parent, const QString &title,
                  const QString &initial, std::function<void(QString)> done);
void chooseSaveFile(GtkWindow *parent, const QString &title,
                    const QString &folder, const QString &name,
                    std::function<void(QString)> done);
// Photo picker with thumbnails and a preview of the selected file.
void choosePhoto(GtkWindow *parent, const QString &title,
                 const QString &directory, std::function<void(QString)> done);
// Close every one-shot dialog (question, choice, photo picker) opened for
// `parent` without running its callback: used when the parent goes away.
void dismissAll(GtkWindow *parent);
// Destroys closed photo choosers whose workers are still running; waits.
void finishClosing();
// Test hook: number of dialog shells currently alive.
int openShells();
} // namespace Dialogs

class AboutDialog {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  explicit AboutDialog(GtkWindow *parent);
  ~AboutDialog();
  void showPage(int page);
  void hide();
  bool animating() const;
  int currentPage() const;
  bool visible() const;
};

class BookmarksDialog {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  BookmarksDialog(std::function<QString()> currentDirectory, GtkWindow *parent);
  ~BookmarksDialog();
  void present();
  void hide();
  void refresh();
  int rowCount() const;
  std::function<void(const QString &)> openRequested;
  std::function<void()> changed;
};

class FavoritesDialog {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  FavoritesDialog(Favorites *favorites, GtkWindow *parent);
  ~FavoritesDialog();
  void present();
  void hide();
  int rowCount() const;
  std::function<void(const QString &)> openRequested;
};

class FileOpsDialog {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  FileOpsDialog(const QString &photo, const QString &directory,
                GtkWindow *parent);
  ~FileOpsDialog();
  void setSources(const QStringList &sources);
  void present();
  void hide();
  void cancelForShutdown();
  bool active() const;
  // Tests drive the worker without a system chooser.
  void setDestinationForTest(const QString &path);
  void runForTest();
  QString messageText() const;
  // The dialog finished and may be destroyed by its owner.
  std::function<void()> closed;
};

class UsbAccess {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  explicit UsbAccess(GtkWindow *parent);
  ~UsbAccess();
  void open();
  void shutdown();
  std::function<void(const QString &)> opened, failed;
};

#include "file_ops.h"
#include "browser_history.h"
#include <QApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QMessageBox>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
void check(bool ok, const char *s) {
  if (!ok)
    throw std::runtime_error(s);
}
void write(const QString &path, const QByteArray &data) {
  QFile file(path);
  check(file.open(QIODevice::WriteOnly), "create fixture");
  check(file.write(data) == data.size(), "write fixture");
}
QByteArray read(const QString &path) {
  QFile file(path);
  check(file.open(QIODevice::ReadOnly), "read fixture");
  return file.readAll();
}
template <typename F> void refuses(F fn) {
  bool rejected = false;
  try {
    fn();
  } catch (const std::exception &) {
    rejected = true;
  }
  check(rejected, "unsafe operation accepted");
}
int main(int argc, char **argv) {
  QApplication app(argc, argv);
  try {
    QTemporaryDir tmp;
    check(tmp.isValid(), "tempdir");
    qputenv("XDG_DATA_HOME", (tmp.path() + "/data").toUtf8());
    auto token = std::make_shared<std::atomic_bool>(false);
    auto source = tmp.path() + "/photo.jpg", dest = tmp.path() + "/copy.jpg";
    QByteArray bytes(3 * 1024 * 1024, 'q');
    write(source, bytes);
    FileOps::copy(source, dest, token);
    check(read(dest) == bytes && read(source) == bytes, "copy changed bytes");
    refuses([&] { FileOps::copy(source, dest, token); });
    auto batch = tmp.path() + "/batch";
    QDir().mkpath(batch);
    auto polish = tmp.path() + "/Zażółć [#] $(literal).jpg";
    write(polish, "polskie znaki");
    FileOps::copyBatch({source, polish}, batch, token);
    check(read(batch + "/photo.jpg") == bytes &&
              read(batch + "/Zażółć [#] $(literal).jpg") == "polskie znaki",
          "multi-file bytes/names");
    auto collision = tmp.path() + "/collision";
    QDir().mkpath(collision);
    write(collision + "/Zażółć [#] $(literal).jpg", "keep");
    refuses([&] { FileOps::copyBatch({source, polish}, collision, token); });
    check(!QFileInfo::exists(collision + "/photo.jpg"),
          "batch known collision published partial copies");
    refuses([&] {
      FileOps::copy(source + QChar::Null + "suffix", tmp.path() + "/nul.jpg",
                    token);
    });

    token->store(true);
    refuses([&] { FileOps::copy(source, tmp.path() + "/cancel.jpg", token); });
    check(!QFileInfo::exists(tmp.path() + "/cancel.jpg"),
          "cancel published destination");
    token->store(false);
    bool cancelled = false;
    refuses([&] {
      FileOps::copy(source, tmp.path() + "/mid-cancel.jpg", token,
                    [&](auto, auto) {
                      token->store(true);
                      cancelled = true;
                    });
    });
    check(cancelled && !QFileInfo::exists(tmp.path() + "/mid-cancel.jpg"),
          "cancel after write");
    token->store(false);
    auto changed = tmp.path() + "/changed.jpg";
    refuses([&] {
      FileOps::copy(source, changed, token,
                    [&](auto, auto) { write(source, "changed"); });
    });
    check(!QFileInfo::exists(changed), "mutated input published");
    write(source, bytes);
    auto raced = tmp.path() + "/race.jpg";
    refuses([&] {
      FileOps::copy(source, raced, token,
                    [&](auto, auto) { write(raced, "keep existing"); });
    });
    check(read(raced) == "keep existing", "destination race overwrote file");
    auto root = tmp.path() + "/duplicates";
    for (const char *folder : {"a", "b", "c", "d", ".hidden", "$RECYCLE.BIN",
                               ".Trash-1000/files", "@eaDir", "closed"})
      QDir().mkpath(root + "/" + folder);
    // `days` old, so that the order in a group is known.
    const auto aged = [](const QString &path, int days) {
      QFile file(path);
      check(file.open(QIODevice::ReadWrite) &&
                file.setFileTime(QDateTime::currentDateTime().addDays(-days),
                                 QFileDevice::FileModificationTime),
            "file time");
    };
    auto a = root + "/a/photo.jpg", b = root + "/b/photo.jpg",
         c = root + "/c/renamed.JPG", d = root + "/d/photo.jpg",
         numbered = root + "/a/photo (1).jpg";
    for (const auto &path : {a, b, c, numbered})
      write(path, "same");
    write(d, "diff");
    aged(b, 9);
    aged(a, 5);
    aged(c, 2);
    aged(numbered, 30); // the oldest, but plainly a copy
    // None of these is a second photograph.
    for (const char *path :
         {".hidden/photo.jpg", "$RECYCLE.BIN/$R1.jpg", ".hidden.jpg",
          ".Trash-1000/files/photo.jpg", "@eaDir/photo.jpg", "a/note.txt",
          "b/note.txt"})
      write(root + "/" + path, "same");
    write(root + "/a/empty.jpg", "");
    write(root + "/b/empty.jpg", "");
    QFile::link(a, root + "/symlink.jpg");
    check(!::link(QFile::encodeName(d).constData(),
                  QFile::encodeName(root + "/a/hardlink.jpg").constData()),
          "hard link");
    auto scan = FileOps::findDuplicates(root, token);
    auto groups = scan.groups;
    check(groups.size() == 1 && groups[0].paths == QStringList{b, a, c, numbered},
          "same content under any name, the original first");
    check(groups[0].name == "photo.jpg" && groups[0].stamps.size() == 4 && !groups[0].video &&
              groups[0].stamps[0].modified() < groups[0].stamps[1].modified(),
          "group header");
    check(scan.files == 6 && !scan.unreadable && !scan.changed,
          "photographs and films only");
    // A folder without access is left out and told of, not the end of it.
    const auto closed = root + "/closed";
    if (::geteuid() != 0) {
      QFile::setPermissions(closed, {});
      scan = FileOps::findDuplicates(root, token);
      check(scan.groups.size() == 1 && scan.unreadable == 1, "closed folder");
      QFile::setPermissions(closed, QFile::ReadOwner | QFile::WriteOwner |
                                        QFile::ExeOwner);
    }
    // Same size, same beginning and end, one other byte in the middle.
    {
      const auto large = tmp.path() + "/large";
      QDir().mkpath(large);
      QByteArray film(300000, 'x');
      write(large + "/1.mp4", film);
      write(large + "/2.mp4", film);
      film[150000] = 'y';
      write(large + "/3.mp4", film);
      write(large + "/small1.png", "tiny");
      write(large + "/small2.png", "tiny");
      write(large + "/small3.png", "tiny");
      qint64 last = 0, all = 0;
      const auto sorted = FileOps::duplicates(large, token, [&](auto n, auto t) {
        if (t > 0) {
          last = n;
          all = t;
        }
      });
      check(sorted.size() == 2 && sorted[0].size == 300000 &&
                sorted[0].paths.size() == 2 && sorted[1].paths.size() == 3 &&
                last <= all,
            "the whole content decides, the largest saving first");
      auto stop = std::make_shared<std::atomic_bool>(true);
      refuses([&] { FileOps::findDuplicates(large, stop); });
      check(!FileOps::trashCopies(sorted, {sorted[0].paths[0]}, stop).trashed &&
                QFileInfo::exists(sorted[0].paths[0]),
            "cancelled move");
    }
    // One always stays: all chosen, nothing moves.
    const auto everything = [&] {
      return QFileInfo::exists(a) && QFileInfo::exists(b) &&
             QFileInfo::exists(c) && QFileInfo::exists(numbered);
    };
    // What the disk holds now; every file touched since a search is refused.
    const auto look = [&] {
      groups = FileOps::duplicates(root, token);
      check(groups.size() == 1, "one group");
    };
    check(FileOps::changedCopies(groups, token).isEmpty(), "nothing changed");
    auto report = FileOps::trashCopies(groups, {a, b, c, numbered}, token);
    check(!report.trashed && report.skipped == 4 && everything(),
          "two chosen copies vouched for each other");
    // The copies that should stay changed since the question.
    write(b, "diff");
    check(FileOps::changedCopies(groups, token) == QStringList{b},
          "the changed copy is told");
    report = FileOps::trashCopies(groups, {a, c, numbered}, token);
    check(!report.trashed && report.skipped == 3 && everything(),
          "last original removed");
    // ... or became another name of the very same file.
    check(QFile::remove(b) && !::link(QFile::encodeName(a).constData(),
                                      QFile::encodeName(b).constData()),
          "second name");
    // The group as if it had been read after that: only the check that the
    // staying copy is another file protects `a` now.
    {
      auto linked = groups;
      struct stat st{};
      check(!lstat(QFile::encodeName(a).constData(), &st), "stat");
      auto &stamp = linked[0].stamps[linked[0].paths.indexOf(a)];
      stamp.changeSec = qint64(st.st_ctim.tv_sec);
      stamp.changeNsec = qint64(st.st_ctim.tv_nsec);
      report = FileOps::trashCopies(linked, {a, c, numbered}, token);
    }
    check(QFileInfo::exists(a) && report.trashed == 2 && report.skipped == 1,
          "the only file removed for its second name");
    check(QFile::remove(b), "second name removed");
    write(b, "same");
    write(c, "same");
    // Not of the group, or changed while it was compared.
    refuses([&] { FileOps::trash(groups.first(), d, token); });
    for (const char *content : {"evil", "same"}) { // written anew counts too
      write(a, "same");
      look();
      report = FileOps::trashCopies(groups, {a}, token, [&](auto done, auto) {
        if (!done) {
          QThread::msleep(20);
          write(a, content);
        }
      });
      check(!report.trashed && report.skipped == 1 && read(a) == content,
            "changed selected file removed");
    }
    // Destructive path tested ONLY inside our disposable temporary directory.
    report = FileOps::trashCopies(groups, {a}, token);
    check(!report.trashed && report.skipped == 1 && QFileInfo::exists(a),
          "written since the search: not what was chosen");
    look();
    report = FileOps::trashCopies(groups, {a, c}, token);
    check(report.trashed == 2 &&
              QSet<QString>(report.trashedPaths.cbegin(),
                            report.trashedPaths.cend()) == QSet<QString>{a, c} &&
              report.error.isEmpty() && !QFileInfo::exists(a) &&
              !QFileInfo::exists(c) && read(b) == "same",
          "trash selected copies failed");
    check(FileOps::duplicates(root, token).isEmpty(), "one copy is no group");
    refuses([&] { FileOps::trash(groups.first(), b, token); });
    check(QFileInfo::exists(b), "last remaining copy removed");
    BrowserHistory history;
    history.visit("/a");
    history.visit("/b");
    history.visit("/b");
    history.visit("/c");
    check(history.move(-1) == "/b" && history.forwardAvailable(),
          "back history");
    history.visit("/d");
    check(!history.forwardAvailable() && history.move(-1) == "/b",
          "branch history");
    for (int i = 0; i < 150; ++i)
      history.visit(QString::number(i));
    int count = 1;
    while (history.backAvailable()) {
      history.move(-1);
      ++count;
    }
    check(count == 100, "history memory bound");
    FolderBookmarks::change(root, true);
    FolderBookmarks::change(root, true);
    check(FolderBookmarks::read() == QStringList{root}, "bookmark idempotent");
    FolderBookmarks::change(root, false);
    check(FolderBookmarks::read().isEmpty(), "bookmark removal");
    write(FolderBookmarks::filename(), "not json");
    refuses([&] { FolderBookmarks::change(root, true); });
    check(read(FolderBookmarks::filename()) == "not json",
          "corrupt bookmarks overwritten");
    // Real dialog events: choose destination, rapid repeated clicks, complete
    // copy, close.
    {
      auto dialog = new FileDialog(source, false, root);
      dialog->show();
      auto choose = dialog->findChild<QPushButton *>("chooseDestination");
      auto action = dialog->findChild<QPushButton *>("fileAction");
      check(choose && action && !action->isEnabled(),
            "copy dialog initial state");
      QString uiCopy = tmp.path() + "/UI-copy.jpg";
      QTimer::singleShot(0, [&] {
        for (auto widget : QApplication::topLevelWidgets())
          if (auto picker = qobject_cast<QFileDialog *>(widget)) {
            picker->selectFile(uiCopy);
            QMetaObject::invokeMethod(picker, "accept", Qt::QueuedConnection);
          }
      });
      choose->click();
      check(action->isEnabled(), "copy destination selection");
      for (int i = 0; i < 100; ++i)
        action->click();
      QElapsedTimer wait;
      wait.start();
      while ((!QFileInfo::exists(uiCopy) || !action->isEnabled()) &&
             wait.elapsed() < 4000) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
      }
      check(QFileInfo::exists(uiCopy) && read(uiCopy) == bytes,
            "copy dialog worker completion");
      dialog->close();
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    // Exercise duplicate tree indexes and both paths of the separate
    // confirmation dialog.
    QDir().mkpath(root + "/e");
    QDir().mkpath(root + "/f");
    QString e = root + "/e/photo.jpg", f = root + "/f/photo.jpg";
    write(e, "UI duplicate");
    write(f, "UI duplicate");
    {
      auto dialog = new FileDialog({}, true, root);
      dialog->show();
      auto choose = dialog->findChild<QPushButton *>("chooseDestination");
      auto action = dialog->findChild<QPushButton *>("fileAction");
      QTimer::singleShot(0, [&] {
        for (auto widget : QApplication::topLevelWidgets())
          if (auto picker = qobject_cast<QFileDialog *>(widget)) {
            picker->setDirectory(QFileInfo(root).absolutePath());
            picker->selectFile(root);
            QMetaObject::invokeMethod(picker, "accept", Qt::QueuedConnection);
          }
      });
      choose->click();
      auto tree = dialog->findChild<QTreeView *>();
      check(tree, "duplicate tree");
      auto waitUntil = [&](auto predicate) {
        QElapsedTimer wait;
        wait.start();
        while (!predicate() && wait.elapsed() < 4000) {
          QCoreApplication::processEvents();
          QThread::msleep(2);
        }
        check(predicate(), "duplicate dialog timeout");
      };
      waitUntil([&] {
        return choose->isEnabled() && tree->model()->rowCount() == 1;
      });
      auto group = tree->model()->index(0, 0);
      check(tree->model()->rowCount(group) == 2, "duplicate model child rows");
      auto child = tree->model()->index(0, 0, group);
      check(child.parent() == group, "duplicate model parent");
      tree->selectionModel()->setCurrentIndex(
          child,
          QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
      check(action->isEnabled(), "duplicate selection action");
      QTimer::singleShot(0, [] {
        for (auto widget : QApplication::topLevelWidgets())
          if (auto box = qobject_cast<QMessageBox *>(widget)) {
            check(box->defaultButton() == box->button(QMessageBox::Cancel),
                  "confirmation must default to cancel");
            box->button(QMessageBox::Cancel)->click();
          }
      });
      action->click();
      check(QFileInfo::exists(e) && QFileInfo::exists(f),
            "cancel confirmation removed file");
      QTimer::singleShot(0, [] {
        for (auto widget : QApplication::topLevelWidgets())
          if (auto box = qobject_cast<QMessageBox *>(widget))
            box->button(QMessageBox::Yes)->click();
      });
      action->click();
      waitUntil([&] {
        return choose->isEnabled() && tree->model()->rowCount() == 0;
      });
      check(QFileInfo::exists(e) != QFileInfo::exists(f),
            "confirmation did not move exactly one duplicate to trash");
      dialog->close();
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    // Open/close animations and queued callbacks: no accumulating dialog
    // objects.
    QWidget parent;
    for (int i = 0; i < 30; ++i) {
      auto dialog = new FileDialog(source, i % 2, root, &parent);
      dialog->show();
      QCoreApplication::processEvents();
      if (i == 0) {
        QElapsedTimer fade;
        fade.start();
        while (fade.elapsed() < 220) {
          QCoreApplication::processEvents();
          QThread::msleep(2);
        }
        check(dialog->graphicsEffect() == nullptr,
              "dialog fade did not finish");
      }
      dialog->close();
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    check(parent.findChildren<FileDialog *>().isEmpty(),
          "dialog leak on close");
    std::cout
        << "PASS: atomic byte copy, cancel, mutation, destination race, "
           "duplicates, safe trash, history, bookmarks, dialog lifetime\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}

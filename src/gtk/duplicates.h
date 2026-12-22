#pragma once
#include "gtkbase.h"
#include <QStringList>
#include <functional>
#include <memory>

// "Znajdź duplikaty": photographs and films with exactly the same content in a
// folder and below it. Every group shows its picture once and lists where the
// copies are; the chosen ones go to the system trash after one question. One
// copy of a group can never be chosen.
class DuplicatesDialog {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  DuplicatesDialog(const QString &directory, GtkWindow *parent);
  ~DuplicatesDialog();
  void present();
  void hide();
  void cancelForShutdown();
  bool active() const;  // searching or moving to the trash
  bool writing() const; // moving to the trash
  bool canStart() const;
  bool animating() const;
  // The dialog finished and may be destroyed by its owner.
  std::function<void()> closed;
  // Files that just went to the trash.
  std::function<void(const QStringList &)> trashed;
  // Tests drive the window without a system chooser.
  void selectFolderForTest(const QString &path);
  void startForTest();
  void toggleForTest(const QString &path);
  void markSpareForTest();
  void askForTest();
  int groupCount() const;
  int rowCount() const;
  QStringList marked() const;
  QString messageText() const;
};

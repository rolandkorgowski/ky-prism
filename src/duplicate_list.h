#pragma once
#include "file_ops_core.h"
#include <QDateTime>
// The found duplicates as a file on the user's own disk. For a folder on an
// SSH server the file is also a program for its owner: ky-prism itself never
// deletes anything there. Sent to the server's sh by the owner, it says what
// it would delete; with one more word it deletes. Before each file it checks
// on the server what cannot be seen from here: that the copy that stays is
// there, is another file and holds the same bytes.
struct DuplicateList {
  QList<DuplicateGroup> groups;
  QSet<QString> chosen; // to be deleted; never all of a group
  QString root;         // the folder that was searched

  struct Written {
    QByteArray text;
    int chosen = 0;  // copies the file would delete
    int left = 0;    // names with control characters: only a remark is written
  };
  bool onServer() const;
  QString suggestedName(const QDate &day) const;
  // `name`: of the file, for the commands written in it.
  Written write(const QString &name, const QDateTime &when) const;
  // Never over another file. Throws; then there is no file.
  Written save(const QString &path, const std::shared_ptr<std::atomic_bool> &) const;
  // For the user's terminal, in any shell: the trial, or the real thing.
  QString command(const QString &path, bool remove) const;
};

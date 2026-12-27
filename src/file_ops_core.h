#pragma once
// Toolkit-independent copy / duplicate / trash operations (QtCore only).
#include "favorites.h"
#include <QFile>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <atomic>
#include <memory>
// A file as it was read. Its bytes are the same while all of this is. The
// inode is left out: FAT and exFAT give a file a new one whenever the system
// reads its entry again. A replaced file shows in the time of the last change.
struct FileStamp {
  qint64 size = 0, modSec = 0, modNsec = 0, changeSec = 0, changeNsec = 0;
  qint64 modified() const { return modSec * 1000 + modNsec / 1000000; }
  bool operator==(const FileStamp &) const = default;
};
// Files with exactly the same bytes, whatever their names. The first path is
// the likely original: no "(1)" or "kopia" in its name, then the oldest.
struct DuplicateGroup {
  QString name, md5; // name: of the first path
  qint64 size = 0;   // of each copy, in bytes
  bool video = false; // told by the content, not by the name
  QStringList paths;
  QList<FileStamp> stamps; // of each path, when it was read
  void remove(const QString &path) {
    if (const auto i = paths.indexOf(path); i >= 0) {
      paths.removeAt(i);
      stamps.removeAt(i);
    }
    if (!paths.isEmpty())
      name = paths.first().mid(paths.first().lastIndexOf('/') + 1);
  }
};
// How many duplicates, that is copies beyond the one that stays in each group.
struct DuplicateCount {
  int groups = 0, copies = 0;
  qint64 bytes = 0;
  void add(const DuplicateGroup &group, qsizetype spare) {
    if (spare < 1)
      return;
    ++groups;
    copies += int(spare);
    bytes += group.size * spare;
  }
};
struct DuplicateSummary {
  DuplicateCount all, photos, videos;
  void add(const DuplicateGroup &group, qsizetype spare) {
    all.add(group, spare);
    (group.video ? videos : photos).add(group, spare);
  }
};
struct DuplicateScan {
  QList<DuplicateGroup> groups; // those that free the most space first
  int files = 0;      // photographs and films looked at
  int unreadable = 0; // folders and files without access, left out
  int changed = 0;    // files that changed while they were read, left out
  // Folders on a server only:
  int links = 0;             // to files and folders, left out
  bool linksUnknown = false; // sshfs here does not tell links from files
};
struct FileResult {
  QList<DuplicateGroup> groups;
  QString error, message;
  bool cancelled = false;
};
// One file of a copy into a folder (drag and drop), examined before anything
// is written.
struct CopyItem {
  enum State {
    Fresh,     // no file of that name yet: plain copy
    Exists,    // a different regular file of that name: overwrite only on request
    Identical, // a regular file with the same bytes: nothing to write
    SameFile,  // the source itself (same device and inode): nothing to write
    Blocked    // a link, folder or special file of that name, or a bad source
  };
  QString source, target, note;
  State state = Fresh;
  qint64 sourceSize = 0, sourceModified = 0, targetSize = 0,
         targetModified = 0; // modification times in ms since the epoch
  // Identity of the existing target when it was examined. An overwrite goes
  // ahead only while the target still has exactly this identity.
  quint64 targetDevice = 0, targetInode = 0;
  qint64 targetChangeSec = 0, targetChangeNsec = 0, targetModSec = 0,
         targetModNsec = 0;
};
struct CopyReport {
  int copied = 0, replaced = 0, unchanged = 0, skipped = 0;
  QString error, failedFile; // failedFile: name of the file that stopped it

  bool cancelled = false;
};
// One file the user asked to move to the trash (Delete), examined before the
// confirmation. Only regular files are ever moved; links, folders and special
// files stay where they are.
struct TrashItem {
  QString path, note; // note: why a blocked file stays where it is
  bool blocked = false;
  qint64 size = 0, modified = 0; // bytes; ms since the epoch
  // Identity when the file was examined. The file is moved only while it
  // still has exactly this identity.
  quint64 device = 0, inode = 0;
  qint64 changeSec = 0, changeNsec = 0, modSec = 0, modNsec = 0;
};
struct TrashReport {
  int trashed = 0, skipped = 0;  // skipped: changed or gone since the question
  QStringList trashedPaths;       // original paths, now in the trash
  QStringList skippedNotes;       // "name — reason" of the skipped files
  QString error, failedFile;      // failedFile: name of the file that stopped it
  bool cancelled = false;
};
// A change made while a file is copied: `removed` bytes of the source at `at`
// give way to `added`.
struct FileSplice {
  qint64 at = 0, removed = 0;
  QByteArray added;
};
class FileOps {
public:
  static void copy(const QString &source, const QString &destination,
                   const std::shared_ptr<std::atomic_bool> &,
                   const Progress & = {});
  // Like copy(), with changes. `plan` looks at the opened source and names
  // them, by place and apart; every other byte is copied as it is. `check`
  // sees the complete copy under its temporary name and throws to refuse it.
  static void copyChanged(const QString &source, const QString &destination,
                          const std::function<QList<FileSplice>(QFile &)> &plan,
                          const std::function<void(const QString &)> &check,
                          const std::shared_ptr<std::atomic_bool> &,
                          const Progress & = {});
  // A new file made from `source` by `write`, which gets the temporary name to
  // write to, published as a copy is: complete, on disk, never over a file.
  static void create(const QString &source, const QString &destination,
                     const std::function<void(const QString &)> &write,
                     const std::shared_ptr<std::atomic_bool> &);
  static void copyBatch(const QStringList &, const QString &directory,
                        const std::shared_ptr<std::atomic_bool> &,
                        const Progress & = {});
  // Classifies every source against `directory`; writes nothing. Fails for
  // an invalid request (no sources, two sources with one name, no folder).
  static QList<CopyItem> examineCopy(const QStringList &sources,
                                     const QString &directory,
                                     const std::shared_ptr<std::atomic_bool> &,
                                     const Progress & = {});
  // Copies the examined items. Fresh files are published without ever
  // replacing anything; Exists items are replaced only when `overwrite` is
  // true, atomically (complete copy on disk first, then rename) and only if
  // the target is still the file that was examined. Stops at the first
  // error; finished files stay.
  static CopyReport copyItems(const QList<CopyItem> &, bool overwrite,
                              const std::shared_ptr<std::atomic_bool> &,
                              const Progress & = {});
  // Photographs and films with the same content in a folder and below it.
  // Left out: links, empty and hidden files, hidden and trash folders, and
  // further names of one file (hard links, folders mounted twice): moving
  // such a name away frees nothing.
  // Progress: (entries, -1) while listing, then (bytes, all bytes).
  static DuplicateScan
  findDuplicates(const QString &folder, const std::shared_ptr<std::atomic_bool> &,
                 const Progress & = {});
  static QList<DuplicateGroup>
  duplicates(const QString &root, const std::shared_ptr<std::atomic_bool> &,
             const Progress & = {});
  // The paths of the groups that are gone or were touched since they were
  // read, looked up on the disk now. What the groups say without them is true.
  // Progress: files looked up, of all.
  static QStringList changedCopies(const QList<DuplicateGroup> &,
                                   const std::shared_ptr<std::atomic_bool> &,
                                   const Progress & = {});
  // Moves the chosen copies to the system trash, called only after the GUI's
  // confirmation. Never deletes permanently. Each file goes only if it was not
  // touched since the search and after it was compared, byte by byte, with a
  // copy of its group that was not chosen: two chosen copies never vouch for
  // each other, and one always stays.
  // A copy that changed is skipped; stops at the first error of the trash.
  static TrashReport trashCopies(const QList<DuplicateGroup> &,
                                 const QSet<QString> &chosen,
                                 const std::shared_ptr<std::atomic_bool> &,
                                 const Progress & = {});
  // The same for one copy; throws when it stays where it is.
  static void trash(const DuplicateGroup &, const QString &selected,
                    const std::shared_ptr<std::atomic_bool> &,
                    const Progress & = {});
  // Delete: classifies the files the user chose (absolute paths); changes
  // nothing. Fails for an invalid request (no files or more than 4096).
  static QList<TrashItem> examineTrash(const QStringList &paths,
                                       const std::shared_ptr<std::atomic_bool> &);
  // Moves the examined files to the system trash, called only after the
  // GUI's confirmation. Never deletes anything permanently and never copies:
  // the trash is reached by a rename (or a link) on the same disk, so each
  // file is at any moment either in its folder or in the trash. A file that
  // changed since it was examined stays where it is. Stops at the first error;
  // files moved before it stay in the trash, where they can be restored.
  static TrashReport trashItems(const QList<TrashItem> &,
                                const std::shared_ptr<std::atomic_bool> &,
                                const Progress & = {});
};

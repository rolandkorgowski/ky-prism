#pragma once
#include <QByteArray>
#include <QList>
#include <QString>
#include <atomic>
#include <functional>
// A folder on an SSH server (sftp_link.h) while it is searched.
//
// Links on the server look like what they point to: one file would be found
// twice, and a folder with a link to the one above would never end. Only a
// listing that comes straight from the server tells them apart: sshfs gives
// the type of files and folders, and none for links. A listing that it still
// remembers (for 2 seconds) has no types at all.
//
// Everything is asked through one open folder. When the connection breaks it
// answers no more, also after a new connection took its place, so a list with
// holes is never taken for a whole one.
class ServerFiles {
public:
  enum class Kind : unsigned char { File, Folder, Link };
  struct Entry {
    QByteArray name;
    Kind kind = Kind::File;
    qint64 size = 0, modified = 0; // of files and, when links are not told, folders
  };
  enum class Answer {
    Told,    // links are told apart
    Blind,   // they are not: links are given as files and folders
    Refused, // no access
  };
  // For so long sshfs may answer from memory (dcache_dir_timeout).
  static constexpr int rememberedMs = 3500;
  // Tests: as with an sshfs that never tells links.
  static inline std::atomic_bool blindForTest{false};
  explicit ServerFiles(const QString &folder); // throws
  ~ServerFiles();
  ServerFiles(const ServerFiles &) = delete;
  ServerFiles &operator=(const ServerFiles &) = delete;
  // Throws when the connection was broken since this object was made.
  void check() const;
  // The folder `below` this one, without hidden names and without files that
  // are not `wanted`. `unread` counts files without access. Any thread.
  // Unless `blind`, a listing that does not tell links gives no entries.
  Answer list(const QByteArray &below,
              const std::function<bool(const QByteArray &name)> &wanted,
              bool blind, QList<Entry> &entries, int &unread) const;
  // Everything below the folder, several folders at a time: each costs a few
  // answers of the server. The functions are called one at a time, from any of
  // the threads; what they throw ends the walk.
  struct Walk {
    std::function<bool(const QByteArray &name)> wanted;  // of a file
    std::function<bool(const QByteArray &name)> skipped; // of a folder
    std::function<void()> goOn;                          // throws to cancel
    std::function<void(qint64 entries)> seen;
    std::function<void(const QByteArray &below, qint64 size)> found;
    int threads = 6; // of the ten that sshfs has
  };
  struct Walked {
    int links = 0, unreadable = 0; // left out
    bool linksUnknown = false;     // links may be among the files
  };
  Walked walk(const Walk &) const;

private:
  // The same for one folder reached by two ways; empty without files.
  static QByteArray fingerprint(const QList<Entry> &entries);
  int root = -1;
};

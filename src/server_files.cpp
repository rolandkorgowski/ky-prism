#include "server_files.h"
#include "spread.h"
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QFile>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <dirent.h>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

ServerFiles::ServerFiles(const QString &folder)
    : root(::open(QFile::encodeName(folder).constData(),
                  O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
  if (root < 0)
    throw std::runtime_error("Brak dostępu do: " + folder.toStdString());
}
ServerFiles::~ServerFiles() { ::close(root); }
void ServerFiles::check() const {
  // A name that was never asked about: nothing on this side remembers it.
  static std::atomic_uint number{0};
  const auto name = ".ky-prism-" + QByteArray::number(::getpid()) + "-" +
                    QByteArray::number(++number);
  struct stat st{};
  if (!::fstatat(root, name.constData(), &st, AT_SYMLINK_NOFOLLOW) ||
      errno == ENOENT || errno == EACCES)
    return;
  throw std::runtime_error("Połączenie z serwerem zostało przerwane, więc lista "
                           "byłaby niepełna. Połącz się i szukaj ponownie.");
}
ServerFiles::Answer
ServerFiles::list(const QByteArray &below,
                  const std::function<bool(const QByteArray &)> &wanted,
                  bool blind, QList<Entry> &entries, int &unread) const {
  entries.clear();
  const int folder = ::openat(root, below.isEmpty() ? "." : below.constData(),
                              O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  DIR *dir = folder < 0 ? nullptr : ::fdopendir(folder);
  if (!dir) {
    if (folder >= 0)
      ::close(folder);
    check();
    return Answer::Refused;
  }
  struct Close {
    DIR *dir;
    ~Close() { ::closedir(dir); }
  } atTheEnd{dir};
  bool told = false;
  QList<bool> typed;
  errno = 0;
  while (const dirent *next = ::readdir(dir)) {
    const auto type = blindForTest ? decltype(next->d_type)(DT_UNKNOWN)
                                   : next->d_type;
    told |= type != DT_UNKNOWN; // "." is a folder in every fresh listing
    const QByteArray name(next->d_name);
    if (!name.startsWith('.') &&
        (type == DT_UNKNOWN || type == DT_DIR || type == DT_REG)) {
      entries.append(
          {name, type == DT_DIR ? Kind::Folder : Kind::File, 0, 0});
      typed.append(type != DT_UNKNOWN);
    }
    errno = 0;
  }
  if (errno) { // the rest of the folder is missing
    check();
    return Answer::Refused;
  }
  if (!told && !blind) {
    entries.clear();
    return Answer::Blind;
  }
  qsizetype kept = 0;
  for (qsizetype i = 0; i < entries.size(); ++i) {
    auto entry = entries.at(i);
    if (told && !typed.at(i))
      entry.kind = Kind::Link;
    else if (!told || (entry.kind == Kind::File && wanted(entry.name))) {
      struct stat st{};
      if (::fstatat(folder, entry.name.constData(), &st, AT_SYMLINK_NOFOLLOW)) {
        // Gone in the meantime, or without access.
        check();
        unread += wanted(entry.name);
        continue;
      }
      if (S_ISDIR(st.st_mode))
        entry.kind = Kind::Folder;
      else if (!S_ISREG(st.st_mode) || !wanted(entry.name))
        continue;
      entry.size = qint64(st.st_size);
      entry.modified = qint64(st.st_mtime);
    } else if (entry.kind == Kind::File)
      continue;
    entries[kept++] = entry;
  }
  entries.resize(kept);
  return told ? Answer::Told : Answer::Blind;
}
QByteArray ServerFiles::fingerprint(const QList<Entry> &entries) {
  auto sorted = entries;
  std::sort(sorted.begin(), sorted.end(),
            [](const Entry &a, const Entry &b) { return a.name < b.name; });
  QCryptographicHash all(QCryptographicHash::Md5);
  bool files = false;
  for (const auto &entry : std::as_const(sorted)) {
    files |= entry.kind == Kind::File;
    all.addData(entry.name + '/' + QByteArray::number(int(entry.kind)) + '/' +
                QByteArray::number(entry.size) + '/' +
                QByteArray::number(entry.modified) + '/');
  }
  return files ? all.result() : QByteArray();
}
ServerFiles::Walked ServerFiles::walk(const Walk &how) const {
  struct Folder {
    QByteArray below;
    QList<QByteArray> above; // what the folders above hold; when links look
                             // like folders, one of them may come again
  };
  Walked all;
  std::vector<Folder> level{{}}, next, again;
  std::mutex guard;
  QDeadlineTimer forgotten;
  qint64 entries = 0;
  int rounds = 0;
  bool told = false;
  while (!level.empty() || !again.empty()) {
    if (level.empty()) {
      // sshfs still remembered these: asked again when it no longer does.
      if (++rounds > 8) {
        all.unreadable += int(again.size());
        break;
      }
      while (!forgotten.hasExpired()) {
        how.goOn();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      level.swap(again);
    }
    // Some versions of sshfs never tell links. What it shows is taken then.
    const bool blind = !told && rounds >= 2;
    spread(qsizetype(level.size()), how.threads, [&](qsizetype i) {
      const Folder &folder = level[size_t(i)];
      {
        const std::lock_guard lock(guard);
        how.goOn();
      }
      QList<Entry> inside;
      int unread = 0;
      const auto answer = list(folder.below, how.wanted, blind, inside, unread);
      const std::lock_guard lock(guard);
      all.unreadable += unread;
      if (answer == Answer::Refused) {
        ++all.unreadable;
        return;
      }
      if (answer == Answer::Blind && !blind) {
        again.push_back(folder);
        forgotten.setRemainingTime(blindForTest ? 10 : rememberedMs);
        return;
      }
      QList<QByteArray> above;
      if (answer == Answer::Told)
        told = true;
      else {
        all.linksUnknown = true;
        const auto mark = fingerprint(inside);
        if ((!mark.isEmpty() && folder.above.contains(mark)) ||
            folder.above.size() > 30) {
          ++all.links;
          return;
        }
        above = folder.above;
        above.append(mark);
      }
      entries += inside.size();
      for (const auto &entry : std::as_const(inside)) {
        const QByteArray below =
            folder.below.isEmpty() ? entry.name : folder.below + "/" + entry.name;
        if (entry.kind == Kind::Link)
          ++all.links;
        else if (entry.kind == Kind::File)
          how.found(below, entry.size);
        else if (!how.skipped(entry.name))
          next.push_back({below, above});
      }
      how.seen(entries);
    });
    level.clear();
    level.swap(next);
  }
  check();
  return all;
}

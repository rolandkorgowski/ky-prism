// Toolkit-independent copy / duplicate / trash operations (QtCore only).
#include "file_ops_core.h"
#include "media_types.h"
#include "server_files.h"
#include "sftp_place.h"
#include "spread.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTemporaryFile>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/syscall.h>
#endif
#include <stdexcept>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>
namespace {
void fail(const QString &s) { throw std::runtime_error(s.toStdString()); }
void checkCancel(const std::shared_ptr<std::atomic_bool> &t) {
  if (t->load())
    fail("Anulowano.");
}
bool same(const struct stat &a, const struct stat &b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
         a.st_size == b.st_size && a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
         a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
         a.st_ctim.tv_sec == b.st_ctim.tv_sec &&
         a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}
bool regular(const QString &p) {
  QFileInfo i(p);
  return i.isFile() && !i.isSymLink();
}
bool identicalBytes(const QString &a, const QString &b,
                    const std::shared_ptr<std::atomic_bool> &t,
                    const Progress &progress) {
  QFile x(a), y(b);
  if (!x.open(QIODevice::ReadOnly) || !y.open(QIODevice::ReadOnly))
    return false;
  struct stat xs{}, ys{}, xe{}, ye{}, xn{}, yn{};
  if (fstat(x.handle(), &xs) || fstat(y.handle(), &ys) ||
      xs.st_size != ys.st_size)
    return false;
  QByteArray xb(1024 * 1024, Qt::Uninitialized),
      yb(xb.size(), Qt::Uninitialized);
  QElapsedTimer clock;
  clock.start();
  qint64 compared = 0;
  while (true) {
    checkCancel(t);
    auto n = x.read(xb.data(), xb.size()), m = y.read(yb.data(), yb.size());
    if (n < 0 || n != m || std::memcmp(xb.data(), yb.data(), size_t(n)))
      return false;
    if (!n)
      break;
    compared += n;
    if (progress && clock.elapsed() >= 100) {
      progress(compared, -3);
      clock.restart();
    }
  }
  return !fstat(x.handle(), &xe) && !fstat(y.handle(), &ye) &&
         !lstat(QFile::encodeName(a).constData(), &xn) &&
         !lstat(QFile::encodeName(b).constData(), &yn) && same(xs, xe) &&
         same(ys, ye) && same(xe, xn) && same(ye, yn);
}
} // namespace
namespace {
// umask() can only be read by setting it, so it is read once while the
// program starts, before any worker thread exists.
const mode_t creationMask = [] {
  const mode_t mask = ::umask(022);
  ::umask(mask);
  return mask;
}();
void checkPath(const QString &path) {
  if (path.isEmpty() || path.contains(QChar::Null) || path.size() > 8192)
    fail("Nieprawidłowa ścieżka.");
}
// The source is still the file that was opened, untouched.
void checkUnchanged(QFile &input, const struct stat &before,
                    const QString &source) {
  struct stat after{}, named{};
  if (fstat(input.handle(), &after) ||
      lstat(QFile::encodeName(source).constData(), &named) ||
      !same(before, after) || !same(after, named))
    fail("Źródło zmieniło się podczas kopiowania. Kopii nie zapisano.");
}
// Gives a complete copy its permission bits and the source's modification
// time and forces it to disk.
void seal(QTemporaryFile &temp, const struct stat &before, mode_t mode,
          const std::shared_ptr<std::atomic_bool> &token) {
  checkCancel(token);
  if (!temp.flush())
    fail("Nie można utrwalić kopii na dysku.");
  // Best effort after the last write: FAT and exFAT media ignore or refuse
  // permissions and times, which must not fail the copy.
  (void)::fchmod(temp.handle(), mode);
  const struct timespec times[2] = {before.st_atim, before.st_mtim};
  (void)::futimens(temp.handle(), times);
  if (fsync(temp.handle()))
    fail("Nie można utrwalić kopii na dysku.");
  checkCancel(token);
}
// Copies the open source into `temp` (created in the target folder), with the
// changes when there are any, and checks that the source did not change
// meanwhile. Until the caller publishes it, the copy has a hidden temporary
// name, so an interruption at any point (cancel, crash, power cut) never
// leaves a half-written file under the target name.
void writeCopy(QFile &input, const struct stat &before, const QString &source,
               QTemporaryFile &temp, mode_t mode,
               const std::shared_ptr<std::atomic_bool> &token,
               const Progress &progress,
               const QList<FileSplice> &changes = {}) {
  QByteArray buffer(1024 * 1024, Qt::Uninitialized);
  qint64 done = 0;
  qsizetype next = 0;
  QElapsedTimer clock;
  clock.start();
  while (true) {
    checkCancel(token);
    qint64 most = buffer.size();
    if (next < changes.size()) {
      const auto &change = changes[next];
      if (change.at < done || change.removed < 0 ||
          change.removed > before.st_size - change.at)
        fail("Nieprawidłowa zmiana kopii.");
      if (change.at == done) {
        if (temp.write(change.added) != change.added.size())
          fail("Błąd zapisu kopii (sprawdź miejsce na dysku).");
        done += change.removed;
        if (change.removed && !input.seek(done))
          fail("Błąd odczytu źródła.");
        ++next;
        continue;
      }
      most = std::min(most, change.at - done);
    }
    auto n = input.read(buffer.data(), most);
    if (n < 0)
      fail("Błąd odczytu źródła.");
    if (!n)
      break;
    if (temp.write(buffer.constData(), n) != n)
      fail("Błąd zapisu kopii (sprawdź miejsce na dysku).");
    done += n;
    if (progress && clock.elapsed() >= 100) {
      progress(done, before.st_size);
      clock.restart();
    }
  }
  if (progress)
    progress(done, before.st_size);
  checkUnchanged(input, before, source);
  if (done != before.st_size || next != changes.size())
    fail("Źródło zmieniło się podczas kopiowania. Kopii nie zapisano.");
  seal(temp, before, mode, token);
}
bool syncDirectory(const QString &path) {
  int directory = ::open(QFile::encodeName(path).constData(),
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (directory < 0)
    return false;
  const int result = fsync(directory);
  ::close(directory);
  return !result;
}
bool sameTarget(const struct stat &t, const CopyItem &item) {
  return S_ISREG(t.st_mode) && quint64(t.st_dev) == item.targetDevice &&
         quint64(t.st_ino) == item.targetInode &&
         qint64(t.st_size) == item.targetSize &&
         qint64(t.st_mtim.tv_sec) == item.targetModSec &&
         qint64(t.st_mtim.tv_nsec) == item.targetModNsec &&
         qint64(t.st_ctim.tv_sec) == item.targetChangeSec &&
         qint64(t.st_ctim.tv_nsec) == item.targetChangeNsec;
}
qint64 milliseconds(const struct timespec &t) {
  return qint64(t.tv_sec) * 1000 + qint64(t.tv_nsec) / 1000000;
}
// Replaces item.target with a copy of item.source. The old file stays
// untouched until the complete copy is on disk; rename() then swaps the
// names in one atomic step, so after a power cut the target is either the
// old file or the new one, never a mix.
void replaceFile(const CopyItem &item,
                 const std::shared_ptr<std::atomic_bool> &token,
                 const Progress &progress) {
  checkCancel(token);
  checkPath(item.source);
  checkPath(item.target);
  if (!regular(item.source))
    fail("Źródło musi być zwykłym plikiem, bez dowiązania.");
  QFile input(item.source);
  if (!input.open(QIODevice::ReadOnly))
    fail("Nie można odczytać źródła: " + input.errorString());
  struct stat before{}, existing{};
  if (fstat(input.handle(), &before) || !S_ISREG(before.st_mode))
    fail("Nieprawidłowe źródło.");
  const QFileInfo target(item.target);
  const auto targetName = QFile::encodeName(target.absoluteFilePath());
  const QString changed =
      QString("Plik w folderze zmienił się od pytania, więc go nie nadpisano: %1")
          .arg(target.fileName());
  if (lstat(targetName.constData(), &existing) || !sameTarget(existing, item))
    fail(changed);
  if (existing.st_dev == before.st_dev && existing.st_ino == before.st_ino)
    return; // the source itself: nothing to write
  QTemporaryFile temp(target.absolutePath() + "/.prism-copy-XXXXXX");
  if (!temp.open())
    fail("Nie można zapisać kopii w tym katalogu.");
  // The replacement keeps the permission bits of the file it replaces.
  writeCopy(input, before, item.source, temp, existing.st_mode & 0777, token,
            progress);
  struct stat now{};
  if (lstat(targetName.constData(), &now) || !sameTarget(now, item))
    fail(changed);
  if (::rename(QFile::encodeName(temp.fileName()).constData(),
               targetName.constData()))
    fail(QString("Nie można zastąpić pliku %1. Pozostał bez zmian.")
             .arg(target.fileName()));
  temp.setAutoRemove(false);
  if (!syncDirectory(target.absolutePath()))
    fail("Plik zastąpiono, ale system nie potwierdził utrwalenia katalogu.");
}
// A new file in the folder of `destination`: `fill` completes and seals it
// under a temporary name, then it gets its own, never over another file.
void newFile(const QString &source, const QString &destination,
             const std::shared_ptr<std::atomic_bool> &token,
             const std::function<void(QFile &, const struct stat &,
                                      QTemporaryFile &, mode_t)> &fill) {
  checkCancel(token);
  checkPath(source);
  checkPath(destination);
  if (!regular(source))
    fail("Źródło musi być zwykłym plikiem, bez dowiązania.");
  QFile input(source);
  if (!input.open(QIODevice::ReadOnly))
    fail("Nie można odczytać źródła: " + input.errorString());
  struct stat before{};
  if (fstat(input.handle(), &before) || !S_ISREG(before.st_mode))
    fail("Nieprawidłowe źródło.");
  QFileInfo target(destination);
  if (target.exists() || target.isSymLink())
    fail("Plik docelowy już istnieje. Wybierz inną nazwę.");
  QTemporaryFile temp(target.absolutePath() + "/.prism-copy-XXXXXX");
  if (!temp.open())
    fail("Nie można zapisać kopii w tym katalogu.");
  // A new copy gets the source's read/write bits, limited by the umask.
  fill(input, before, temp, before.st_mode & 0666 & ~creationMask);
  // Publish without overwriting: renameat2 works on Linux filesystems including
  // removable media.
  auto temporaryName = QFile::encodeName(temp.fileName()),
       targetName = QFile::encodeName(target.absoluteFilePath());
#ifdef __linux__
  int published =
      int(::syscall(SYS_renameat2, AT_FDCWD, temporaryName.constData(),
                    AT_FDCWD, targetName.constData(), RENAME_NOREPLACE));
#else
  // BSD: link() is the portable no-overwrite publish (fails with EEXIST);
  // the temporary name is removed afterwards.
  int published = -1;
  errno = ENOSYS;
#endif
  bool linked = false;
  if (!published)
    temp.setAutoRemove(false);
  else if (errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP) {
    published = ::link(temporaryName.constData(), targetName.constData());
    linked = !published;
  }
  if (published)
    fail("Nie zapisano kopii — cel istnieje lub system plików nie pozwala na "
         "bezpieczny zapis.");
  if (linked) {
    // The copy now has both names; drop the temporary one before the folder
    // is synced, so no hidden second name survives a power cut.
    temp.close();
    temp.remove();
  }
  if (!syncDirectory(target.absolutePath()))
    fail("Kopia powstała, ale system nie potwierdził utrwalenia katalogu.");
}
} // namespace
void FileOps::copy(const QString &source, const QString &destination,
                   const std::shared_ptr<std::atomic_bool> &token,
                   const Progress &progress) {
  newFile(source, destination, token,
          [&](QFile &input, const struct stat &before, QTemporaryFile &temp,
              mode_t mode) {
            writeCopy(input, before, source, temp, mode, token, progress);
          });
}
void FileOps::copyChanged(const QString &source, const QString &destination,
                          const std::function<QList<FileSplice>(QFile &)> &plan,
                          const std::function<void(const QString &)> &check,
                          const std::shared_ptr<std::atomic_bool> &token,
                          const Progress &progress) {
  newFile(source, destination, token,
          [&](QFile &input, const struct stat &before, QTemporaryFile &temp,
              mode_t mode) {
            const auto changes = plan(input);
            if (!input.seek(0))
              fail("Błąd odczytu źródła.");
            writeCopy(input, before, source, temp, mode, token, progress,
                      changes);
            check(temp.fileName());
          });
}
void FileOps::create(const QString &source, const QString &destination,
                     const std::function<void(const QString &)> &write,
                     const std::shared_ptr<std::atomic_bool> &token) {
  newFile(source, destination, token,
          [&](QFile &input, const struct stat &before, QTemporaryFile &temp,
              mode_t mode) {
            write(temp.fileName());
            checkUnchanged(input, before, source);
            seal(temp, before, mode, token);
          });
}
QList<CopyItem> FileOps::examineCopy(const QStringList &sources,
                                     const QString &directory,
                                     const std::shared_ptr<std::atomic_bool> &token,
                                     const Progress &progress) {
  if (sources.isEmpty() || sources.size() > 4096)
    fail("Wybierz 1–4096 plików i istniejący katalog docelowy.");
  checkPath(directory);
  const QFileInfo folder(directory);
  if (!folder.isDir())
    fail("Wybierz 1–4096 plików i istniejący katalog docelowy.");
  const QDir into(folder.absoluteFilePath());
  QSet<QString> names;
  QList<CopyItem> items;
  QElapsedTimer clock;
  clock.start();
  for (const auto &path : sources) {
    checkCancel(token);
    checkPath(path);
    const QFileInfo info(path);
    const QString name = info.fileName();
    if (name.isEmpty() || name == "." || name == "..")
      fail("Nieprawidłowe źródło.");
    if (names.contains(name))
      fail("Dwa źródła mają tę samą nazwę: " + name);
    names.insert(name);
    CopyItem item;
    item.source = info.absoluteFilePath();
    item.target = into.filePath(name);
    struct stat source{}, target{};
    if (lstat(QFile::encodeName(item.source).constData(), &source) ||
        !S_ISREG(source.st_mode)) {
      item.state = CopyItem::Blocked;
      item.note = "źródło jest dowiązaniem lub nie jest zwykłym plikiem";
      items.append(item);
      continue;
    }
    item.sourceSize = qint64(source.st_size);
    item.sourceModified = milliseconds(source.st_mtim);
    if (lstat(QFile::encodeName(item.target).constData(), &target)) {
      if (errno == ENOENT)
        item.state = CopyItem::Fresh;
      else {
        item.state = CopyItem::Blocked;
        item.note = "nie można sprawdzić pliku w folderze";
      }
    } else if (S_ISLNK(target.st_mode)) {
      item.state = CopyItem::Blocked;
      item.note = "w folderze jest dowiązanie o tej nazwie";
    } else if (S_ISDIR(target.st_mode)) {
      item.state = CopyItem::Blocked;
      item.note = "w folderze jest katalog o tej nazwie";
    } else if (!S_ISREG(target.st_mode)) {
      item.state = CopyItem::Blocked;
      item.note = "w folderze jest plik specjalny o tej nazwie";
    } else if (target.st_dev == source.st_dev &&
               target.st_ino == source.st_ino) {
      item.state = CopyItem::SameFile;
    } else {
      item.targetSize = qint64(target.st_size);
      item.targetModified = milliseconds(target.st_mtim);
      item.targetDevice = quint64(target.st_dev);
      item.targetInode = quint64(target.st_ino);
      item.targetModSec = qint64(target.st_mtim.tv_sec);
      item.targetModNsec = qint64(target.st_mtim.tv_nsec);
      item.targetChangeSec = qint64(target.st_ctim.tv_sec);
      item.targetChangeNsec = qint64(target.st_ctim.tv_nsec);
      item.state = item.targetSize == item.sourceSize &&
                           identicalBytes(item.source, item.target, token, {})
                       ? CopyItem::Identical
                       : CopyItem::Exists;
    }
    items.append(item);
    if (progress && clock.elapsed() >= 100) {
      progress(items.size(), sources.size());
      clock.restart();
    }
  }
  return items;
}
CopyReport FileOps::copyItems(const QList<CopyItem> &items, bool overwrite,
                              const std::shared_ptr<std::atomic_bool> &token,
                              const Progress &progress) {
  CopyReport report;
  qint64 total = 0, done = 0;
  QString folder;
  for (const auto &item : items) {
    const bool writes = item.state == CopyItem::Fresh ||
                        (overwrite && item.state == CopyItem::Exists);
    if (writes) {
      if (item.sourceSize < 0 ||
          item.sourceSize > std::numeric_limits<qint64>::max() - total) {
        report.error = "Nieprawidłowy łączny rozmiar.";
        return report;
      }
      total += item.sourceSize;
      folder = QFileInfo(item.target).absolutePath();
    }
  }
  if (!folder.isEmpty()) {
    // A replaced file frees its space only after the rename, so every copy
    // needs room of its own.
    QStorageInfo disk(folder);
    if (disk.isValid() && disk.isReady() && disk.bytesAvailable() < total) {
      report.error = "Za mało wolnego miejsca na kopie.";
      return report;
    }
  }
  QElapsedTimer clock;
  clock.start();
  QString current;
  try {
    for (const auto &item : items) {
      checkCancel(token);
      current = QFileInfo(item.target).fileName();
      auto step = [&](qint64 n, qint64) {
        if (progress && clock.elapsed() >= 100) {
          progress(done + n, total);
          clock.restart();
        }
      };
      switch (item.state) {
      case CopyItem::Fresh:
        copy(item.source, item.target, token, step);
        done += item.sourceSize;
        ++report.copied;
        break;
      case CopyItem::Exists:
        if (!overwrite) {
          ++report.skipped;
          break;
        }
        replaceFile(item, token, step);
        done += item.sourceSize;
        ++report.replaced;
        break;
      case CopyItem::Identical:
      case CopyItem::SameFile:
        ++report.unchanged;
        break;
      case CopyItem::Blocked:
        ++report.skipped;
        break;
      }
    }
  } catch (const std::exception &e) {
    report.cancelled = token->load();
    report.error = QString::fromUtf8(e.what());
    report.failedFile = current;
    return report;
  }
  if (progress)
    progress(total, total);
  return report;
}
namespace {
// Folders with deleted files or with thumbnails made by other programs. Those
// of Linux begin with a dot and are left out as hidden ones.
bool skippedFolder(const QString &name) {
  static const QSet<QString> names{"$recycle.bin", "recycler", "recycled",
                                   "#recycle", "@eadir", "lost+found",
                                   "system volume information"};
  return names.contains(name.toLower());
}
// "IMG_1 (1).jpg", "kopia-IMG_1.jpg", "IMG_1 — kopia.jpg", "IMG_1 copy 2.jpg"
bool copyName(const QString &path) {
  static const QRegularExpression copy(
      "(\\(\\d+\\)|\\((kopia|copy)[^)]*\\)|[-_ \u2014\u2013](kopia|copy)[-_ ]?\\d*)$"
      "|^(kopia|copy of|copy)[-_ ]",
      QRegularExpression::CaseInsensitiveOption |
          QRegularExpression::UseUnicodePropertiesOption);
  return copy.match(QFileInfo(path).completeBaseName()).hasMatch();
}
FileStamp stampOf(const struct stat &st) {
  return {qint64(st.st_size), qint64(st.st_mtim.tv_sec),
          qint64(st.st_mtim.tv_nsec), qint64(st.st_ctim.tv_sec),
          qint64(st.st_ctim.tv_nsec)};
}
// Still a regular file, and the one that was read.
bool untouched(const QString &path, const FileStamp &stamp) {
  struct stat st{};
  return !lstat(QFile::encodeName(path).constData(), &st) &&
         S_ISREG(st.st_mode) && stampOf(st) == stamp;
}
struct Candidate {
  QString path;
  FileStamp stamp;
};
// 1 a film, 0 a photograph, -1 not told by the first bytes.
int filmByContent(const QByteArray &head) {
  const auto at = [&](qsizetype i, const char *text) {
    return head.mid(i, qsizetype(std::strlen(text))) == text;
  };
  if (at(0, "\xff\xd8\xff") || at(0, "\x89PNG") || at(0, "FUJIFILM") ||
      (at(0, "RIFF") && at(8, "WEBP")))
    return 0;
  if (at(0, "II*") || head.startsWith(QByteArray("MM\0*", 4)) ||
      at(0, "II+") || at(0, "IIU") || at(0, "IIRO") || at(0, "IIRS") ||
      at(0, "MMOR"))
    return 0;
  if (at(4, "ftyp")) {
    static const QSet<QByteArray> pictures{"heic", "heix", "heim", "heis",
                                           "hevc", "hevx", "mif1", "msf1",
                                           "avif", "avis", "miaf", "crx "};
    return !pictures.contains(head.mid(8, 4));
  }
  if (at(4, "moov") || at(4, "mdat") || at(4, "wide") || at(4, "pnot") ||
      at(0, "\x1a\x45\xdf\xa3") || at(0, "\x30\x26\xb2\x75") ||
      (at(0, "RIFF") && at(8, "AVI ")) ||
      head.startsWith(QByteArray("\0\0\1\xba", 4)) ||
      head.startsWith(QByteArray("\0\0\1\xb3", 4)))
    return 1;
  return -1;
}
// The first and the last bytes: enough to tell nearly all different files of
// one size apart, without reading them whole.
QByteArray sample(const QString &path, qint64 size, bool server, int *film) {
  constexpr qint64 part = 16 * 1024;
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
    return {};
  const qint64 rest = std::min(std::max<qint64>(0, size - part), part);
#if defined(__linux__) && defined(POSIX_FADV_RANDOM)
  // Both parts in one go, and nothing around them.
  if (server && rest) {
    posix_fadvise(file.handle(), 0, 0, POSIX_FADV_RANDOM);
    posix_fadvise(file.handle(), off_t(size - rest), off_t(rest),
                  POSIX_FADV_WILLNEED);
  }
#else
  (void)server;
#endif
  QByteArray bytes = file.read(std::min(size, part));
  *film = filmByContent(bytes);
  if (rest) {
    if (!file.seek(size - rest))
      return {};
    bytes += file.read(rest);
  }
  if (bytes.size() != std::min(size, 2 * part))
    return {};
  return QCryptographicHash::hash(bytes, QCryptographicHash::Md5);
}
// Progress from any of these threads, ten times a second.
class Pace {
  const Progress &progress;
  std::mutex guard;
  QElapsedTimer clock;

public:
  explicit Pace(const Progress &to) : progress(to) { clock.start(); }
  void tell(qint64 done, qint64 total) {
    if (!progress)
      return;
    const std::lock_guard lock(guard);
    if (clock.elapsed() < 100)
      return;
    progress(done, total);
    clock.restart();
  }
};
constexpr int mostFiles = 500000;
void tooMany() {
  fail("Limit 500 000 zdjęć i filmów. Wybierz mniejszy katalog.");
}
using Sizes = QHash<qint64, QStringList>;

void listDisk(const QString &root, const std::shared_ptr<std::atomic_bool> &token,
              Pace &pace, Sizes &sizes, DuplicateScan &scan, qint64 &entries) {
  QStringList folders{root};
  while (!folders.isEmpty()) {
    QDirIterator it(folders.takeLast(), QDir::Files | QDir::Dirs |
                                            QDir::NoDotAndDotDot |
                                            QDir::NoSymLinks);
    while (it.hasNext()) {
      checkCancel(token);
      const QString path = it.next();
      const auto info = it.fileInfo();
      pace.tell(++entries, -1);
      if (info.isDir()) {
        // A server below a folder of the disk is searched on its own only.
        if (skippedFolder(info.fileName()) || SftpPlaces::contains(path))
          continue;
        if (info.isReadable() && info.isExecutable())
          folders.append(path);
        else
          ++scan.unreadable;
        continue;
      }
      if (!info.isFile() || !MediaTypes::isMedia(path) || info.size() <= 0)
        continue;
      if (!info.isReadable()) {
        ++scan.unreadable;
        continue;
      }
      if (++scan.files > mostFiles)
        tooMany();
      sizes[info.size()].append(path);
    }
  }
}
} // namespace
DuplicateScan
FileOps::findDuplicates(const QString &folder,
                        const std::shared_ptr<std::atomic_bool> &token,
                        const Progress &progress) {
  if (!QFileInfo(folder).isDir() || QFileInfo(folder).isSymLink())
    fail("Wskaż zwykły katalog do przeszukania.");
  if (!QFileInfo(folder).isReadable() || !QFileInfo(folder).isExecutable())
    fail("Brak dostępu do: " + folder);
  const QString root = QDir::cleanPath(QFileInfo(folder).absoluteFilePath());
  std::unique_ptr<ServerFiles> server;
  if (SftpPlaces::contains(root))
    server = std::make_unique<ServerFiles>(root);
  // A server mostly keeps us waiting, so several files are read at once; sshfs
  // has ten threads, the others are for the window. A disk is read by one, in
  // order.
  const int threads = server ? 6 : 1;
  DuplicateScan scan;
  Pace pace(progress);
  // 1. Same size. The list alone is read here, no file is opened.
  Sizes sizes;
  qint64 entries = 0;
  if (server) {
    ServerFiles::Walk walk;
    walk.threads = threads;
    walk.wanted = [](const QByteArray &name) {
      return MediaTypes::isMedia(QFile::decodeName(name));
    };
    walk.skipped = [](const QByteArray &name) {
      return skippedFolder(QFile::decodeName(name));
    };
    walk.goOn = [&] { checkCancel(token); };
    walk.seen = [&](qint64 count) { pace.tell(entries = count, -1); };
    walk.found = [&](const QByteArray &below, qint64 size) {
      if (size <= 0)
        return;
      if (++scan.files > mostFiles)
        tooMany();
      sizes[size].append(root + "/" + QFile::decodeName(below));
    };
    const auto walked = server->walk(walk);
    scan.links = walked.links;
    scan.linksUnknown = walked.linksUnknown;
    scan.unreadable = walked.unreadable;
  } else
    listDisk(root, token, pace, sizes, scan, entries);
  // 2. One name of each file, and the same beginning and end.
  struct Look {
    Candidate file;
    qint64 size = 0;
    QByteArray bytes;
    int film = -1;
    enum { Skipped, Changed, Unreadable, Read } state = Skipped;
  };
  std::vector<Look> looks;
  for (auto size = sizes.cbegin(); size != sizes.cend(); ++size)
    if (size.value().size() > 1)
      for (const auto &path : size.value())
        looks.push_back({{path, {}}, size.key(), {}, -1, Look::Skipped});
  sizes.clear();
  QSet<QPair<quint64, quint64>> seen; // of one size
  qint64 seenSize = -1;
  spread(qsizetype(looks.size()), threads, [&](qsizetype i) {
    checkCancel(token);
    pace.tell(entries, -1);
    auto &look = looks[size_t(i)];
    struct stat st{};
    if (lstat(QFile::encodeName(look.file.path).constData(), &st) ||
        !S_ISREG(st.st_mode) || st.st_size != look.size) {
      look.state = Look::Changed;
      return;
    }
    if (!server) { // the numbers of a server's files are made up on this side
      if (seenSize != look.size)
        seen.clear();
      seenSize = look.size;
      const QPair<quint64, quint64> identity(st.st_dev, st.st_ino);
      if (seen.contains(identity))
        return;
      seen.insert(identity);
    }
    look.file.stamp = stampOf(st);
    look.bytes = sample(look.file.path, look.size, server != nullptr, &look.film);
    look.state = look.bytes.isEmpty() ? Look::Unreadable : Look::Read;
  });
  struct Alike {
    int film = -1;
    QList<Candidate> files;
  };
  QList<Alike> alike;
  qint64 total = 0;
  for (size_t first = 0, last = 0; first < looks.size(); first = last) {
    QHash<QByteArray, Alike> samples;
    const qint64 size = looks[first].size;
    for (last = first; last < looks.size() && looks[last].size == size; ++last) {
      const auto &look = looks[last];
      scan.changed += look.state == Look::Changed;
      scan.unreadable += look.state == Look::Unreadable;
      if (look.state != Look::Read)
        continue;
      auto &same = samples[look.bytes];
      same.film = look.film;
      same.files.append(look.file);
    }
    for (const auto &same : std::as_const(samples))
      if (same.files.size() > 1) {
        alike.append(same);
        total += size * same.files.size();
      }
  }
  looks = {};
  // 3. The whole content.
  struct Whole {
    const Candidate *file;
    QString md5;
    enum { Fine, Changed, Unreadable } state = Fine;
  };
  std::vector<Whole> wholes;
  for (const auto &same : std::as_const(alike))
    for (const auto &file : same.files)
      wholes.push_back({&file, {}, Whole::Fine});
  std::atomic<qint64> done{0};
  spread(qsizetype(wholes.size()), threads, [&](qsizetype i) {
    checkCancel(token);
    auto &whole = wholes[size_t(i)];
    const auto &file = *whole.file;
    qint64 counted = 0;
    try {
      qint64 read = 0;
      whole.md5 = FavoriteStore::hash(
          file.path, token,
          [&](qint64 n, qint64) {
            done += n - counted;
            counted = n;
            pace.tell(std::min(done.load(), total), total);
          },
          &read);
      // The stamp is older than the reading: it covers all that was read.
      if (read != file.stamp.size || !untouched(file.path, file.stamp))
        whole.state = Whole::Changed;
    } catch (const std::exception &) {
      checkCancel(token);
      if (server)
        server->check();
      whole.state = QFileInfo(file.path).isReadable() ? Whole::Changed
                                                      : Whole::Unreadable;
    }
    done += file.stamp.size - counted;
  });
  size_t at = 0;
  for (const auto &same : std::as_const(alike)) {
    QHash<QString, QList<Candidate>> contents;
    for (const auto &file : same.files) {
      const auto &whole = wholes[at++];
      scan.changed += whole.state == Whole::Changed;
      scan.unreadable += whole.state == Whole::Unreadable;
      if (whole.state == Whole::Fine)
        contents[whole.md5].append(file);
    }
    for (auto content = contents.begin(); content != contents.end(); ++content) {
      auto &copies = content.value();
      if (copies.size() < 2)
        continue;
      std::sort(copies.begin(), copies.end(),
                [](const Candidate &a, const Candidate &b) {
                  return std::tuple(copyName(a.path), a.stamp.modSec,
                                    a.stamp.modNsec, a.path.size(), a.path) <
                         std::tuple(copyName(b.path), b.stamp.modSec,
                                    b.stamp.modNsec, b.path.size(), b.path);
                });
      DuplicateGroup group;
      group.name = QFileInfo(copies.first().path).fileName();
      group.md5 = content.key();
      group.size = copies.first().stamp.size;
      group.video =
          same.film < 0 ? MediaTypes::isVideo(group.name) : same.film > 0;
      for (const auto &copy : std::as_const(copies)) {
        group.paths.append(copy.path);
        group.stamps.append(copy.stamp);
      }
      scan.groups.append(group);
    }
  }
  checkCancel(token);
  if (server)
    server->check(); // files that failed because of it are not "changed"
  std::sort(scan.groups.begin(), scan.groups.end(),
            [](const DuplicateGroup &a, const DuplicateGroup &b) {
              return std::tuple(-a.size * (a.paths.size() - 1), a.paths.first()) <
                     std::tuple(-b.size * (b.paths.size() - 1), b.paths.first());
            });
  return scan;
}
QList<DuplicateGroup>
FileOps::duplicates(const QString &root,
                    const std::shared_ptr<std::atomic_bool> &token,
                    const Progress &progress) {
  return findDuplicates(root, token, progress).groups;
}
QStringList
FileOps::changedCopies(const QList<DuplicateGroup> &groups,
                       const std::shared_ptr<std::atomic_bool> &token,
                       const Progress &progress) {
  QStringList changed;
  QElapsedTimer clock;
  clock.start();
  qint64 seen = 0, total = 0;
  for (const auto &group : groups)
    total += group.paths.size();
  for (const auto &group : groups)
    for (qsizetype i = 0; i < group.paths.size(); ++i) {
      checkCancel(token);
      if (!untouched(group.paths.at(i), group.stamps.value(i)))
        changed.append(group.paths.at(i));
      ++seen;
      if (progress && clock.elapsed() >= 100) {
        progress(seen, total);
        clock.restart();
      }
    }
  return changed;
}
TrashReport FileOps::trashCopies(const QList<DuplicateGroup> &groups,
                                 const QSet<QString> &chosen,
                                 const std::shared_ptr<std::atomic_bool> &token,
                                 const Progress &progress) {
  TrashReport r;
  qint64 total = 0, done = 0;
  for (const auto &group : groups)
    for (const auto &path : group.paths)
      if (chosen.contains(path))
        total += group.size;
  const auto compared = [&](qint64 n, qint64) {
    if (progress)
      progress(done + std::min(n, total - done), total);
  };
  bool prepared = false;
  for (const auto &group : groups) {
    QStringList staying;
    for (const auto &path : group.paths)
      if (!chosen.contains(path))
        staying.append(path);
    for (const auto &path : group.paths) {
      if (!chosen.contains(path))
        continue;
      if (token->load()) {
        r.cancelled = true;
        return r;
      }
      const QString name = QFileInfo(path).fileName();
      const QByteArray native = QFile::encodeName(path);
      const auto skip = [&](const char *why) {
        ++r.skipped;
        r.skippedNotes << QString("%1 — %2").arg(name, QString::fromUtf8(why));
        done += group.size;
      };
      struct stat before{}, now{};
      if (lstat(native.constData(), &before)) {
        skip("pliku już nie ma");
        continue;
      }
      if (!S_ISREG(before.st_mode) ||
          stampOf(before) != group.stamps.value(group.paths.indexOf(path))) {
        skip("plik zmienił się od wyszukiwania");
        continue;
      }
      if (progress)
        progress(done, total);
      // A copy that stays, is another file and holds the same bytes now.
      QString witness;
      for (qsizetype i = 0; i < staying.size() && witness.isEmpty(); ++i) {
        const auto &other = staying.at(i);
        struct stat st{};
        if (lstat(QFile::encodeName(other).constData(), &st) ||
            !S_ISREG(st.st_mode) ||
            (st.st_dev == before.st_dev && st.st_ino == before.st_ino))
          continue;
        try {
          if (identicalBytes(path, other, token, compared)) {
            witness = other;
            staying.move(i, 0); // asked first for the next copy
          }
        } catch (const std::exception &) {
          if (!token->load())
            continue; // cannot be read: it vouches for nothing
          r.cancelled = true;
          return r;
        }
      }
      if (witness.isEmpty()) {
        skip("nie ma drugiej takiej samej kopii, która zostaje");
        continue;
      }
      if (lstat(native.constData(), &now) || !same(before, now)) {
        skip("plik zmienił się przed przeniesieniem");
        continue;
      }
      // Qt needs the data folder of the home trash ($XDG_DATA_HOME).
      if (!prepared && !QDir().mkpath(QStandardPaths::writableLocation(
                           QStandardPaths::GenericDataLocation))) {
        r.error = "Nie można przygotować katalogu danych kosza.";
        r.failedFile = name;
        return r;
      }
      prepared = true;
      QFile file(path);
      if (!file.moveToTrash()) {
        r.error = QString("Nie można przenieść pliku do kosza (%1). Plik "
                          "pozostał na miejscu.")
                      .arg(file.errorString());
        r.failedFile = name;
        return r;
      }
      ++r.trashed;
      r.trashedPaths << path;
      done += group.size;
      if (progress)
        progress(done, total);
      // Written to in the instant between the last look and the move: the
      // trash holds what it was then, and nothing more is moved.
      if (const auto inTrash = file.fileName(); inTrash != path) {
        struct stat kept{};
        if (!lstat(QFile::encodeName(inTrash).constData(), &kept) &&
            kept.st_dev == before.st_dev && kept.st_ino == before.st_ino &&
            (kept.st_size != before.st_size ||
             kept.st_mtim.tv_sec != before.st_mtim.tv_sec ||
             kept.st_mtim.tv_nsec != before.st_mtim.tv_nsec)) {
          r.error = "Plik zmienił się w chwili przenoszenia. Jest w koszu "
                    "i można go przywrócić.";
          r.failedFile = name;
          return r;
        }
      }
      // One folder reached by two ways: the other name went with the file.
      if (lstat(QFile::encodeName(witness).constData(), &now)) {
        r.error = "Druga kopia zniknęła razem z tym plikiem. Plik jest w koszu "
                  "i można go przywrócić.";
        r.failedFile = name;
        return r;
      }
    }
  }
  return r;
}
void FileOps::trash(const DuplicateGroup &group, const QString &selected,
                    const std::shared_ptr<std::atomic_bool> &token,
                    const Progress &progress) {
  checkCancel(token);
  if (!group.paths.contains(selected))
    fail("Wybrany plik nie należy już do tej grupy.");
  const auto r = trashCopies({group}, {selected}, token, progress);
  if (!r.error.isEmpty())
    fail(r.error);
  checkCancel(token);
  if (!r.trashed)
    fail("Pozostawiono plik: " + r.skippedNotes.value(0));
}
namespace {
bool sameItem(const struct stat &t, const TrashItem &item) {
  return S_ISREG(t.st_mode) && quint64(t.st_dev) == item.device &&
         quint64(t.st_ino) == item.inode && qint64(t.st_size) == item.size &&
         qint64(t.st_mtim.tv_sec) == item.modSec &&
         qint64(t.st_mtim.tv_nsec) == item.modNsec &&
         qint64(t.st_ctim.tv_sec) == item.changeSec &&
         qint64(t.st_ctim.tv_nsec) == item.changeNsec;
}
} // namespace
QList<TrashItem>
FileOps::examineTrash(const QStringList &paths,
                      const std::shared_ptr<std::atomic_bool> &token) {
  if (paths.isEmpty() || paths.size() > 4096)
    fail("Wybierz od 1 do 4096 plików.");
  QList<TrashItem> items;
  QSet<QString> seen;
  for (const auto &original : paths) {
    checkCancel(token);
    TrashItem item;
    item.path = original;
    item.blocked = true;
    if (original.isEmpty() || original.contains(QChar::Null) ||
        original.size() > 8192 || QDir::isRelativePath(original)) {
      item.note = "nieprawidłowa ścieżka";
      items.append(item);
      continue;
    }
    item.path = QDir::cleanPath(original);
    if (seen.contains(item.path))
      continue;
    seen.insert(item.path);
    struct stat st{};
    const QByteArray native = QFile::encodeName(item.path);
    const QString folder = QFileInfo(item.path).absolutePath();
    if (lstat(native.constData(), &st))
      item.note = errno == ENOENT ? "pliku już nie ma" : "nie można sprawdzić pliku";
    else if (S_ISLNK(st.st_mode))
      item.note = "to dowiązanie, nie plik";
    else if (S_ISDIR(st.st_mode))
      item.note = "to folder, a foldery nie trafiają do kosza";
    else if (!S_ISREG(st.st_mode))
      item.note = "to plik specjalny";
    // Moving a name out of a folder needs the right to change that folder.
    else if (::access(QFile::encodeName(folder).constData(), W_OK | X_OK))
      item.note = "brak uprawnień do zmiany folderu";
    else {
      item.blocked = false;
      item.size = qint64(st.st_size);
      item.modified = milliseconds(st.st_mtim);
      item.device = quint64(st.st_dev);
      item.inode = quint64(st.st_ino);
      item.modSec = qint64(st.st_mtim.tv_sec);
      item.modNsec = qint64(st.st_mtim.tv_nsec);
      item.changeSec = qint64(st.st_ctim.tv_sec);
      item.changeNsec = qint64(st.st_ctim.tv_nsec);
    }
    items.append(item);
  }
  return items;
}
TrashReport FileOps::trashItems(const QList<TrashItem> &items,
                                const std::shared_ptr<std::atomic_bool> &token,
                                const Progress &progress) {
  TrashReport r;
  qint64 total = 0, done = 0;
  for (const auto &item : items)
    total += !item.blocked;
  bool prepared = false;
  for (const auto &item : items) {
    if (item.blocked)
      continue;
    if (token->load()) {
      r.cancelled = true;
      break;
    }
    if (progress)
      progress(done, total);
    const QString name = QFileInfo(item.path).fileName();
    const QByteArray native = QFile::encodeName(item.path);
    // The very file that was shown in the question, or nothing.
    struct stat now{};
    if (lstat(native.constData(), &now)) {
      ++r.skipped;
      r.skippedNotes << QString("%1 — pliku już nie ma").arg(name);
      continue;
    }
    if (!sameItem(now, item)) {
      ++r.skipped;
      r.skippedNotes << QString("%1 — plik zmienił się od pytania").arg(name);
      continue;
    }
    // Qt needs the data folder of the home trash ($XDG_DATA_HOME).
    if (!prepared && !QDir().mkpath(QStandardPaths::writableLocation(
                         QStandardPaths::GenericDataLocation))) {
      r.error = "Nie można przygotować katalogu danych kosza.";
      r.failedFile = name;
      break;
    }
    prepared = true;
    // QFile::moveToTrash follows the freedesktop.org trash specification:
    // the information file is written first, then the file is renamed (or
    // linked and its old name removed) into the trash of the same disk.
    // It never copies, so it cannot leave a half-written file.
    QFile file(item.path);
    if (!file.moveToTrash()) {
      r.error = QString("Nie można przenieść pliku do kosza (%1). Plik pozostał "
                        "na miejscu.")
                    .arg(file.errorString());
      r.failedFile = name;
      break;
    }
    ++done;
    // Qt (6.7+) links the file into the trash, then removes its old name.
    // Without the right to change the folder that removal fails silently:
    // the file never left the folder.
    struct stat left{}, moved{};
    if (!lstat(native.constData(), &left) &&
        quint64(left.st_dev) == item.device &&
        quint64(left.st_ino) == item.inode) {
      // The trash entry is then only a second name of the very same file.
      // Removing that name (and its information file) keeps the trash from
      // listing a file that is still in its folder; the file is untouched.
      const QString extra = file.fileName();
      struct stat second{};
      if (extra != item.path &&
          !lstat(QFile::encodeName(extra).constData(), &second) &&
          second.st_dev == left.st_dev && second.st_ino == left.st_ino &&
          left.st_nlink >= 2 &&
          ::unlink(QFile::encodeName(extra).constData()) == 0) {
        const QFileInfo trashed(extra);
        const QString info = QDir::cleanPath(trashed.absolutePath() + "/../info/" +
                                             trashed.fileName() + ".trashinfo");
        if (QFileInfo(info).isFile() && !QFileInfo(info).isSymLink())
          QFile::remove(info);
      }
      r.error = "Plik pozostał w folderze (brak uprawnień do zmiany folderu).";
      r.failedFile = name;
      break;
    }
    ++r.trashed;
    r.trashedPaths << item.path;
    if (lstat(QFile::encodeName(file.fileName()).constData(), &moved) ||
        quint64(moved.st_ino) != item.inode) {
      r.error = "W koszu jest inny plik niż sprawdzony. Sprawdź kosz.";
      r.failedFile = name;
      break;
    }
  }
  if (progress)
    progress(done, total);
  return r;
}
// Virtual hierarchy: no thumbnail work or one-widget-per-file allocation on the
// GUI thread.
void FileOps::copyBatch(const QStringList &sources, const QString &directory,
                        const std::shared_ptr<std::atomic_bool> &token,
                        const Progress &progress) {
  if (sources.isEmpty() || sources.size() > 4096 ||
      directory.contains(QChar::Null) || !QFileInfo(directory).isDir())
    fail("Wybierz 1–4096 plików i istniejący katalog docelowy.");
  QSet<QString> names;
  qint64 total = 0, done = 0;
  // Check all names before publishing any file. A concurrent collision is also
  // rejected atomically by copy(), never overwritten.
  for (const auto &src : sources) {
    checkCancel(token);
    QFileInfo f(src);
    auto name = f.fileName();
    if (src.contains(QChar::Null) || !regular(src) || name.isEmpty())
      fail("Nieprawidłowe źródło.");
    if (names.contains(name))
      fail("Dwa źródła mają tę samą nazwę: " + name);
    names.insert(name);
    const auto dst = QDir(directory).filePath(name);
    if (QFileInfo::exists(dst) || QFileInfo(dst).isSymLink())
      fail("Cel już istnieje: " + dst);
    if (f.size() < 0 || f.size() > std::numeric_limits<qint64>::max() - total)
      fail("Nieprawidłowy łączny rozmiar.");
    total += f.size();
  }
  QStorageInfo disk(directory);
  if (disk.isValid() && disk.isReady() && disk.bytesAvailable() < total)
    fail("Za mało wolnego miejsca na kopie.");
  QElapsedTimer clock;
  clock.start();
  int completed = 0;
  try {
    for (const auto &src : sources) {
      checkCancel(token);
      auto size = QFileInfo(src).size();
      copy(src, QDir(directory).filePath(QFileInfo(src).fileName()), token,
           [&](qint64 n, qint64) {
             if (progress && clock.elapsed() >= 100) {
               progress(done + n, total);
               clock.restart();
             }
           });
      done += size;
      ++completed;
    }
  } catch (const std::exception &e) {
    fail(
        QString(
            "Zapisano %1 z %2 plików. Ukończone kopie pozostają w katalogu. %3")
            .arg(completed)
            .arg(sources.size())
            .arg(QString::fromUtf8(e.what())));
  }
  if (progress)
    progress(total, total);
}

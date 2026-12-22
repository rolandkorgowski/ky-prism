// Duplicates on a large set of real JPEG photographs and MP4 films. What the
// search finds, what the totals say and what moves to the trash is compared
// with a second, separate count: SHA-256 of every file, read here. Files are
// changed, replaced and deleted between the search and the move, as another
// program could do it. HOME and XDG_DATA_HOME point into a temporary folder,
// so the user's own trash is never touched.
// PRISM_DUPLICATES_SCALE=10 makes the set ten times as large.
#include "file_ops_core.h"
#include "video_source.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QProcess>
#include <QRandomGenerator>
#include <QSet>
#include <QTemporaryDir>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <vector>
#include <vips/vips8>

namespace {
void check(bool ok, const char *what) {
  if (!ok)
    throw std::runtime_error(what);
}
void write(const QString &path, const QByteArray &data) {
  QFile file(path);
  check(file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
            file.write(data) == data.size(),
        "write fixture");
}
QByteArray read(const QString &path) {
  QFile file(path);
  check(file.open(QIODevice::ReadOnly), "read file");
  return file.readAll();
}
struct stat statOf(const QString &path) {
  struct stat st{};
  check(!lstat(QFile::encodeName(path).constData(), &st), "lstat");
  return st;
}
void setTimes(const QString &path, const struct stat &like) {
  const timespec times[2] = {like.st_atim, like.st_mtim};
  check(!utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, 0),
        "restore times");
}
// The separate count: path → SHA-256 of all its bytes.
QMap<QString, QByteArray> contents(const QString &root) {
  QMap<QString, QByteArray> all;
  QDirIterator it(root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
  while (it.hasNext()) {
    const auto path = it.next();
    all[path] = QCryptographicHash::hash(read(path), QCryptographicHash::Sha256);
  }
  return all;
}
using Groups = QSet<QSet<QString>>;
Groups groupsOf(const QMap<QString, QByteArray> &files) {
  QHash<QByteArray, QSet<QString>> same;
  for (auto file = files.begin(); file != files.end(); ++file)
    same[file.value()].insert(file.key());
  Groups result;
  for (const auto &paths : std::as_const(same))
    if (paths.size() > 1)
      result.insert(paths);
  return result;
}
struct Totals {
  int groups = 0, copies = 0;
  qint64 bytes = 0;
  bool operator==(const Totals &) const = default;
};
// The totals, counted here without the program's own code.
Totals totals(const Groups &groups, const QSet<QString> &films, int kind) {
  Totals all;
  for (const auto &paths : groups) {
    if (kind >= 0 && films.contains(*paths.begin()) != (kind == 1))
      continue;
    ++all.groups;
    all.copies += int(paths.size()) - 1;
    all.bytes += (paths.size() - 1) * QFileInfo(*paths.begin()).size();
  }
  return all;
}
Totals told(const DuplicateCount &count) {
  return {count.groups, count.copies, count.bytes};
}
Groups pathsOf(const QList<DuplicateGroup> &groups) {
  Groups result;
  for (const auto &group : groups)
    result.insert(QSet<QString>(group.paths.cbegin(), group.paths.cend()));
  return result;
}
void compareWithDisk(const DuplicateScan &scan, const Groups &expected,
                     const QSet<QString> &films) {
  check(!scan.unreadable && !scan.changed, "everything was read");
  check(scan.groups.size() == expected.size() && pathsOf(scan.groups) == expected,
        "the groups are exactly those of the separate count");
  DuplicateSummary summary;
  for (const auto &group : scan.groups) {
    summary.add(group, group.paths.size() - 1);
    check(group.stamps.size() == group.paths.size(), "a stamp of each copy");
    for (const auto &path : group.paths)
      check(QFileInfo(path).size() == group.size &&
                films.contains(path) == group.video,
            "size and kind of each copy");
  }
  check(told(summary.all) == totals(expected, films, -1), "totals");
  check(told(summary.photos) == totals(expected, films, 0), "totals of photographs");
  check(told(summary.videos) == totals(expected, films, 1), "totals of films");
}

// ------------------------------------------------------------- fixtures ---
QByteArray photograph(int seed) {
  const int w = 320, h = 240;
  std::vector<uchar> pixels(size_t(w * h * 3));
  QRandomGenerator noise(quint32(seed) + 1);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      for (int c = 0; c < 3; ++c)
        pixels[size_t((y * w + x) * 3 + c)] = uchar(std::clamp(
            128 + 90 * std::sin((x * (c + 1) + seed * 37) / 60.0) *
                      std::cos(y / (30.0 + seed)) +
                double(noise.bounded(12)),
            0.0, 255.0));
  auto image = vips::VImage::new_from_memory(pixels.data(), pixels.size(), w, h, 3,
                                             VIPS_FORMAT_UCHAR);
  void *data = nullptr;
  size_t size = 0;
  image.write_to_buffer(".jpg[Q=80]", &data, &size);
  QByteArray bytes(static_cast<const char *>(data), qsizetype(size));
  g_free(data);
  return bytes;
}
QByteArray film(const QString &directory, int seed) {
  const auto ffmpeg = VideoSource::ffmpeg();
  const auto path = directory + QString("/film%1.mp4").arg(seed);
  if (!ffmpeg.isEmpty()) {
    QProcess encoder;
    encoder.start(ffmpeg,
                  {"-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                   QString("testsrc2=size=160x120:rate=25:duration=%1").arg(seed + 1),
                   "-c:v", "mpeg4", "-q:v", "6", path});
    if (encoder.waitForFinished(60000) && !encoder.exitCode() &&
        QFileInfo(path).size() > 10000)
      return read(path);
  }
  // No ffmpeg here: the boxes of an MP4 around other bytes.
  std::cout << "bez ffmpeg: film zastępczy" << std::endl;
  QByteArray bytes("\0\0\0\x18" "ftypisom\0\0\2\0isommp41", 24);
  QByteArray body(30000 + seed * 1000, char('a' + seed));
  const quint32 size = quint32(body.size()) + 8;
  for (int shift = 24; shift >= 0; shift -= 8)
    bytes += char((size >> shift) & 0xff);
  return bytes + "mdat" + body;
}
// Still a readable photograph or film of the same size for every `number`.
// `deep`: different only in the middle, past the 16 KiB read first.
QByteArray variant(const QByteArray &base, bool isFilm, int number, bool deep) {
  const auto mark = QByteArray::number(number).rightJustified(12, '0');
  const QByteArray padding(17000, 'p');
  const QByteArray text = deep ? padding + mark + padding : mark + padding;
  if (isFilm) { // a "free" box at the end
    const quint32 size = quint32(text.size()) + 8;
    QByteArray box;
    for (int shift = 24; shift >= 0; shift -= 8)
      box += char((size >> shift) & 0xff);
    return base + box + "free" + text;
  }
  const quint32 size = quint32(text.size()) + 2; // a comment after the first marker
  return base.left(2) + "\xff\xfe" + char(size >> 8) + char(size & 0xff) + text +
         base.mid(2);
}
} // namespace

int main(int argc, char **argv) {
  QTemporaryDir tmp;
  if (!tmp.isValid())
    return 2;
  // Before anything reads them: the trash must be inside the test folder for
  // every Qt version (before 6.7 Qt chooses it by the disk of HOME).
  qputenv("HOME", tmp.path().toUtf8());
  qputenv("XDG_DATA_HOME", (tmp.path() + "/data").toUtf8());
  QCoreApplication app(argc, argv);
  if (VIPS_INIT(argv[0]))
    return 2;
  int result = 0;
  try {
    const int scale = std::max(1, qEnvironmentVariableIntValue("PRISM_DUPLICATES_SCALE"));
    const QString root = tmp.path() + "/zdjęcia i filmy",
                  trash = tmp.path() + "/data/Trash/files";
    auto token = std::make_shared<std::atomic_bool>(false);
    QElapsedTimer clock;
    clock.start();

    // --- the set: a known number of copies under names of all sorts ---
    QList<QByteArray> photoBases, filmBases;
    for (int i = 0; i < 6; ++i)
      photoBases << photograph(i);
    for (int i = 0; i < 3; ++i)
      filmBases << film(tmp.path(), i);
    QStringList folders;
    for (const char *name : {"2024", "2025/wakacje", "2025/kopia", "karta SD/DCIM",
                             "z telefonu", "Zażółć gęślą"})
      folders << root + "/" + QString::fromUtf8(name);
    for (const auto &folder : folders)
      QDir().mkpath(folder);
    QRandomGenerator dice(20261222);
    QSet<QString> films;
    int files = 0, wantedGroups = 0, wantedCopies = 0;
    const auto place = [&](const QByteArray &bytes, bool isFilm, int number) {
      // 0, 1, 2 or 3 copies beyond the first, most often none.
      const int roll = dice.bounded(10), copies = roll < 6 ? 0 : roll < 8 ? 1
                                                           : roll < 9 ? 2 : 3;
      const QString end = isFilm ? ".mp4" : ".jpg";
      for (int copy = 0; copy <= copies; ++copy) {
        const QString name =
            copy == 0 ? QString("IMG_%1").arg(number)
            : copy == 1 ? QString("IMG_%1 (1)").arg(number)
            : copy == 2 ? QString("kopia-IMG_%1").arg(number)
                        : QString("zupełnie inna %1").arg(number);
        // Now and then the name says the other kind; the content decides.
        const QString suffix = copy == 3 && number % 2 ? (isFilm ? ".jpg" : ".mp4")
                                                       : end;
        const QString path =
            folders.at((number + copy * dice.bounded(1, 6)) % folders.size()) + "/" +
            name + suffix;
        write(path, bytes);
        if (isFilm)
          films.insert(path);
        ++files;
      }
      wantedGroups += copies > 0;
      wantedCopies += copies;
    };
    int number = 0;
    for (int i = 0; i < 1500 * scale; ++i, ++number)
      place(variant(photoBases.at(i % photoBases.size()), false, number, i % 3 == 0),
            false, number);
    for (int i = 0; i < 300 * scale; ++i, ++number)
      place(variant(filmBases.at(i % filmBases.size()), true, number, i % 3 == 0),
            true, number);
    // The fixtures are what they claim to be.
    check(vips::VImage::new_from_file(
              QFile::encodeName(root + "/2024/IMG_0.jpg").constData())
                  .width() == 320,
          "the photographs can be read");

    // --- the search against the separate count ---
    auto before = contents(root);
    const auto expected = groupsOf(before);
    qint64 volume = 0;
    for (auto file = before.begin(); file != before.end(); ++file)
      volume += QFileInfo(file.key()).size();
    check(before.size() == files && expected.size() == wantedGroups &&
              totals(expected, films, -1).copies == wantedCopies,
          "the separate count knows the set");
    const auto prepared = clock.restart();
    auto scan = FileOps::findDuplicates(root, token);
    const auto searched = clock.restart();
    check(scan.files == files, "every file was looked at");
    compareWithDisk(scan, expected, films);
    check(contents(root) == before, "the search changes nothing");
    check(FileOps::changedCopies(scan.groups, token).isEmpty(),
          "nothing changed since the search");

    // --- between the search and the yes another program changes files ---
    QSet<QString> chosen, touched, spoiled;
    QMap<QString, QByteArray> after = before; // what must be on the disk
    int kind = 0;
    for (int i = 0; i < scan.groups.size(); ++i) {
      const auto &group = scan.groups.at(i);
      for (qsizetype copy = 1; copy < group.paths.size(); ++copy)
        chosen.insert(group.paths.at(copy));
      if (i % 7)
        continue;
      const auto change = [&](const QString &path, int how) {
        const auto was = statOf(path);
        const auto original = read(path);
        auto bytes = original;
        const auto middle = bytes.size() / 2;
        bytes[middle] = char(bytes.at(middle) ^ 1);
        if (how == 0) { // same size and time, one other bit
          write(path, bytes);
          setTimes(path, was);
        } else if (how == 1) { // another file under the name, same size and time
          write(path + ".tmp", bytes);
          setTimes(path + ".tmp", was);
          check(!std::rename(QFile::encodeName(path + ".tmp").constData(),
                             QFile::encodeName(path).constData()),
                "replace");
        } else if (how == 2) { // longer
          bytes += "x";
          write(path, bytes);
        } else if (how == 3) { // written anew with the same bytes: not what
                               // was agreed to, whatever a comparison says
          touched.insert(path);
          write(path, original);
          return;
        } else { // gone
          check(QFile::remove(path), "delete");
          after.remove(path);
          touched.insert(path);
          return;
        }
        touched.insert(path);
        after[path] = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
      };
      // By turns a chosen copy and the copy that was to stay.
      const bool staying = kind % 2;
      const int how = (kind / 2) % 5;
      change(group.paths.at(staying ? 0 : 1), how);
      // Nothing vouches for the others now: they must not move. The same bytes
      // written anew still do.
      if (staying && how != 3)
        for (const auto &path : group.paths)
          spoiled.insert(path);
      ++kind;
    }
    check(kind >= 40, "every kind of change, several times");
    const auto changed = FileOps::changedCopies(scan.groups, token);
    check(changed.size() == touched.size() &&
              QSet<QString>(changed.cbegin(), changed.cend()) == touched,
          "exactly the changed files are told");

    // --- the move, although files changed after the question ---
    QSet<QString> moving;
    for (const auto &path : std::as_const(chosen))
      if (!touched.contains(path) && !spoiled.contains(path))
        moving.insert(path);
    clock.restart();
    auto report = FileOps::trashCopies(scan.groups, chosen, token);
    const auto moved = clock.restart();
    check(report.error.isEmpty() && !report.cancelled, "the move ends well");
    check(report.trashed == moving.size() &&
              QSet<QString>(report.trashedPaths.cbegin(),
                            report.trashedPaths.cend()) == moving &&
              report.skipped == chosen.size() - moving.size(),
          "only chosen, unchanged copies with one that stays were moved");
    for (const auto &path : std::as_const(moving))
      after.remove(path);
    check(contents(root) == after, "nothing else on the disk is different");
    const auto count = [](const QList<QByteArray> &hashes) {
      QHash<QByteArray, int> all;
      for (const auto &hash : hashes)
        ++all[hash];
      return all;
    };
    QList<QByteArray> movedHashes;
    for (const auto &path : std::as_const(moving))
      movedHashes << before.value(path);
    check(count(contents(trash).values()) == count(movedHashes),
          "the trash holds every moved file, whole");
    const auto left = after.values();
    const QSet<QByteArray> onDisk(left.cbegin(), left.cend());
    for (const auto &hash : std::as_const(movedHashes))
      check(onDisk.contains(hash), "one copy of each moved file is still there");

    // --- a new search tells the new state; stopped half way ---
    scan = FileOps::findDuplicates(root, token);
    compareWithDisk(scan, groupsOf(after), films);
    check(!scan.groups.isEmpty(), "the skipped copies are found again");
    chosen.clear();
    for (const auto &group : std::as_const(scan.groups)) // this time the first goes
      for (qsizetype copy = 0; copy + 1 < group.paths.size(); ++copy)
        chosen.insert(group.paths.at(copy));
    auto stop = std::make_shared<std::atomic_bool>(false);
    report = FileOps::trashCopies(scan.groups, chosen, stop,
                                  [&](qint64 done, qint64 total) {
                                    if (done > total / 2)
                                      stop->store(true);
                                  });
    check(report.cancelled && report.trashed > 0 && report.trashed < chosen.size(),
          "stopped half way");
    for (const auto &path : std::as_const(report.trashedPaths))
      check(after.remove(path) == 1, "moved once");
    check(contents(root) == after, "a stopped move leaves the rest");
    scan = FileOps::findDuplicates(root, token);
    compareWithDisk(scan, groupsOf(after), films);
    chosen.clear();
    for (const auto &group : std::as_const(scan.groups))
      for (qsizetype copy = 1; copy < group.paths.size(); ++copy)
        chosen.insert(group.paths.at(copy));
    report = FileOps::trashCopies(scan.groups, chosen, token);
    check(report.trashed == chosen.size() && !report.skipped, "the rest was moved");
    after = contents(root);
    scan = FileOps::findDuplicates(root, token);
    compareWithDisk(scan, {}, films);
    const auto last = after.values();
    check(QSet<QByteArray>(last.cbegin(), last.cend()) == onDisk &&
              last.size() == onDisk.size(),
          "every photograph and film is there exactly once, none was lost");
    std::cout << "duplicates: " << files << " plików ("
              << volume / 1000000 << " MB), " << wantedGroups << " grup, "
              << wantedCopies << " duplikatów; przygotowanie " << prepared
              << " ms, wyszukiwanie " << searched << " ms, kosz (" << moving.size()
              << ") " << moved << " ms" << std::endl;
  } catch (const std::exception &e) {
    std::cerr << "FAIL: " << e.what() << std::endl;
    result = 1;
  }
  vips_shutdown();
  return result;
}

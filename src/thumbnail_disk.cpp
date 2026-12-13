#include "thumbnail_disk.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QSaveFile>
#include <QStandardPaths>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <zlib.h>
namespace {
constexpr qsizetype headerSize = 56;
constexpr quint64 diskLimit = 1024ULL * 1024 * 1024;
QString filename(const QString &dir, const QString &key) {
  return dir + '/' +
         QString::fromLatin1(
             QCryptographicHash::hash(("ky-prism-thumb-v3/" + key).toUtf8(),
                                      QCryptographicHash::Sha256)
                 .toHex()) +
         ".kthumb";
}
void append(QByteArray &out, quint32 n) {
  auto big = qToBigEndian(n);
  out.append(reinterpret_cast<const char *>(&big), 4);
}
void prune(const QString &dir) {
  static QMutex lock;
  if (!lock.tryLock())
    return;
  struct Unlock {
    QMutex &lock;
    ~Unlock() { lock.unlock(); }
  } unlock{lock};
  auto entries = QDir(dir).entryInfoList(
      {"*.kthumb"}, QDir::Files | QDir::NoSymLinks, QDir::Time);
  quint64 bytes = 0;
  for (const auto &entry : entries) {
    bytes += quint64(entry.size());
    if (bytes > diskLimit)
      QFile::remove(entry.absoluteFilePath());
  }
}
} // namespace
QString ThumbnailDisk::root() {
  if (qEnvironmentVariable("PRISM_THUMB_DISK_CACHE") == "0")
    return {};
  return qEnvironmentVariable(
      "PRISM_THUMB_CACHE_DIR",
      QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) +
          "/ky-prism/thumbnails-v3");
}
namespace {
// Photo records: "KYTHM003", w, h, raw, compressed, SHA-256 of the pixels.
// Video records: "KYTHV001", the same fields, the duration (ms, -1 unknown)
// and a SHA-256 over the pixels and the duration.
constexpr qsizetype videoHeaderSize = headerSize + 8;
QImage readRecord(const QString &dir, const QString &key, bool video,
                  qint64 *durationMs) {
  if (dir.isEmpty())
    return {};
  const qsizetype header = video ? videoHeaderSize : headerSize;
  const auto name = filename(dir, key);
  QFileInfo info(name);
  if (!info.isFile() || info.isSymLink() || info.size() < header ||
      info.size() > 2 * 1024 * 1024)
    return {};
  QFile file(name);
  if (!file.open(QIODevice::ReadOnly))
    return {};
  const auto bytes = file.read(2 * 1024 * 1024 + 1);
  if (bytes.size() < header ||
      bytes.first(8) != QByteArray(video ? "KYTHV001" : "KYTHM003", 8))
    return {};
  auto number = [&](int offset) {
    return qFromBigEndian<quint32>(bytes.constData() + offset);
  };
  const auto w = number(8), h = number(12), raw = number(16),
             compressed = number(20);
  if (!w || !h || w > 512 || h > 512 || raw != w * h * 4 ||
      compressed != quint32(bytes.size() - header))
    return {};
  QImage image(int(w), int(h), QImage::Format_RGBA8888);
  if (image.isNull())
    return {};
  uLongf length = raw;
  if (uncompress(image.bits(), &length,
                 reinterpret_cast<const Bytef *>(bytes.constData() + header),
                 compressed) != Z_OK ||
      length != raw)
    return {};
  QCryptographicHash hash(QCryptographicHash::Sha256);
  hash.addData(
      QByteArrayView(reinterpret_cast<const char *>(image.constBits()), raw));
  if (video)
    hash.addData(QByteArrayView(bytes).sliced(headerSize, 8));
  if (hash.result() != bytes.mid(24, 32))
    return {};
  if (video) {
    const auto duration = qFromBigEndian<qint64>(bytes.constData() + headerSize);
    if (duration < -1)
      return {};
    *durationMs = duration;
  }
  return image;
}
// Atomic, owner-only write into the private cache directory.
void store(const QString &dir, const QString &name, const QByteArray &bytes) {
  const bool exists = QFileInfo::exists(dir);
  if (!QDir().mkpath(dir) || QFileInfo(dir).isSymLink())
    return;
  if (!exists &&
      !QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner |
                                      QFile::ExeOwner))
    return;
  QSaveFile out(name);
  out.setDirectWriteFallback(false);
  if (!out.open(QIODevice::WriteOnly) ||
      !out.setPermissions(QFile::ReadOwner | QFile::WriteOwner) ||
      out.write(bytes) != bytes.size() || !out.commit())
    return;
  static std::atomic_uint writes{0};
  if (writes.fetch_add(1) % 32 == 0)
    prune(dir);
}
void writeRecord(const QString &dir, const QString &key, const QImage &image,
                 bool video, qint64 durationMs) {
  if (dir.isEmpty() || image.isNull() || image.width() > 512 ||
      image.height() > 512 || image.format() != QImage::Format_RGBA8888)
    return;
  const quint32 raw = image.width() * image.height() * 4;
  uLongf length = compressBound(raw);
  QByteArray compressed(qsizetype(length), Qt::Uninitialized);
  if (compress2(reinterpret_cast<Bytef *>(compressed.data()), &length,
                image.constBits(), raw, Z_BEST_SPEED) != Z_OK)
    return;
  compressed.resize(qsizetype(length));
  QByteArray duration(8, Qt::Uninitialized);
  qToBigEndian<qint64>(std::max<qint64>(durationMs, -1), duration.data());
  QByteArray bytes(video ? "KYTHV001" : "KYTHM003", 8);
  append(bytes, image.width());
  append(bytes, image.height());
  append(bytes, raw);
  append(bytes, quint32(length));
  QCryptographicHash hash(QCryptographicHash::Sha256);
  hash.addData(
      QByteArrayView(reinterpret_cast<const char *>(image.constBits()), raw));
  if (video)
    hash.addData(duration);
  bytes += hash.result();
  if (video)
    bytes += duration;
  bytes += compressed;
  store(dir, filename(dir, key), bytes);
}
// Failure records: "KYTHF001", the time written (s), the strikes, a SHA-256
// of the tool identity and a SHA-256 over those 52 bytes: 84 bytes in all.
constexpr qsizetype failureSize = 84;
constexpr qint64 failureLifetime = 30LL * 24 * 3600;
QString failureName(const QString &dir, const QString &key) {
  return filename(dir, "video-failure/" + key);
}
qint64 seconds(qint64 now) {
  return now > 0 ? now : QDateTime::currentSecsSinceEpoch();
}
// Strikes of a valid, unexpired record for these tools; 0 otherwise.
quint32 strikes(const QString &dir, const QString &key, const QByteArray &tools,
                qint64 now) {
  if (dir.isEmpty())
    return 0;
  const auto name = failureName(dir, key);
  QFileInfo info(name);
  if (!info.isFile() || info.isSymLink() || info.size() != failureSize)
    return 0;
  QFile file(name);
  if (!file.open(QIODevice::ReadOnly))
    return 0;
  const auto bytes = file.read(failureSize + 1);
  if (bytes.size() != failureSize || !bytes.startsWith("KYTHF001") ||
      QCryptographicHash::hash(bytes.first(52), QCryptographicHash::Sha256) !=
          bytes.mid(52) ||
      bytes.mid(20, 32) !=
          QCryptographicHash::hash(tools, QCryptographicHash::Sha256))
    return 0;
  const auto written = qFromBigEndian<qint64>(bytes.constData() + 8);
  const qint64 age = seconds(now) - written;
  // A record from the future (a clock set back) is not trusted either.
  if (age > failureLifetime || age < -24 * 3600)
    return 0;
  return std::min<quint32>(qFromBigEndian<quint32>(bytes.constData() + 16), 2);
}
} // namespace
QImage ThumbnailDisk::read(const QString &dir, const QString &key) {
  return readRecord(dir, key, false, nullptr);
}
void ThumbnailDisk::write(const QString &dir, const QString &key,
                          const QImage &image) {
  writeRecord(dir, key, image, false, -1);
}
QImage ThumbnailDisk::readVideo(const QString &dir, const QString &key,
                                qint64 *durationMs) {
  qint64 duration = -1;
  auto image = readRecord(dir, key, true, &duration);
  if (durationMs)
    *durationMs = image.isNull() ? -1 : duration;
  return image;
}
void ThumbnailDisk::writeVideo(const QString &dir, const QString &key,
                               const QImage &image, qint64 durationMs) {
  writeRecord(dir, key, image, true, durationMs);
}
bool ThumbnailDisk::videoFailed(const QString &dir, const QString &key,
                                const QByteArray &tools, qint64 now) {
  return strikes(dir, key, tools, now) >= 2;
}
void ThumbnailDisk::recordVideoFailure(const QString &dir, const QString &key,
                                       const QByteArray &tools, bool slow,
                                       qint64 now) {
  if (dir.isEmpty())
    return;
  const quint32 count = slow ? std::min<quint32>(strikes(dir, key, tools, now) + 1, 2) : 2;
  QByteArray bytes("KYTHF001", 8);
  QByteArray number(8, Qt::Uninitialized);
  qToBigEndian<qint64>(seconds(now), number.data());
  bytes += number;
  append(bytes, count);
  bytes += QCryptographicHash::hash(tools, QCryptographicHash::Sha256);
  bytes += QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
  store(dir, failureName(dir, key), bytes);
}
void ThumbnailDisk::forgetVideoFailure(const QString &dir, const QString &key) {
  if (!dir.isEmpty())
    QFile::remove(failureName(dir, key));
}

#include "thumbnail_disk.h"
#include "pixel_simd.h"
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
#include <cstring>
#include <memory>
#include <vips/vips8>
#include <zlib.h>
namespace {
constexpr qsizetype headerSize = 56;
// 1 GiB: about 30,000 thumbnails. PRISM_THUMB_DISK_MIB sets another limit.
qint64 diskLimit() {
  bool ok = false;
  const int mib = qEnvironmentVariableIntValue("PRISM_THUMB_DISK_MIB", &ok);
  return (ok ? std::clamp(mib, 16, 65536) : 1024) * 1024LL * 1024;
}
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
// Removes the oldest records when the directory is over its limit, down to
// 95 % of it, so that the next removal is a while away. Returns what is left.
qint64 prune(const QString &dir) {
  const auto entries = QDir(dir).entryInfoList(
      {"*.kthumb"}, QDir::Files | QDir::NoSymLinks, QDir::Time);
  const qint64 limit = diskLimit();
  qint64 bytes = 0;
  for (const auto &entry : entries)
    bytes += entry.size();
  if (bytes <= limit)
    return bytes;
  for (auto entry = entries.crbegin();
       entry != entries.crend() && bytes > limit / 20 * 19; ++entry)
    if (QFile::remove(entry->absoluteFilePath()))
      bytes -= entry->size();
  return bytes;
}
// Listing tens of thousands of records takes long enough to matter, so what
// the directory holds is counted along and listed again only over the limit,
// or after 2048 writes: another window writes there too.
void written(const QString &dir, qint64 size) {
  static QMutex counting, pruning;
  static QString counted;
  static qint64 held = -1;
  static int writes = 0;
  {
    QMutexLocker lock(&counting);
    if (counted != dir) {
      counted = dir;
      held = -1;
    }
    if (held >= 0) {
      held += size;
      if (held <= diskLimit() && ++writes < 2048)
        return;
    }
  }
  if (!pruning.tryLock())
    return;
  const qint64 left = prune(dir);
  pruning.unlock();
  QMutexLocker lock(&counting);
  if (counted == dir) {
    held = left;
    writes = 0;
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
// Photo records: "KYTHM004", w, h, the size of the decoded RGB pixels, the
// size of the JPEG, SHA-256 of these 24 bytes and the JPEG, then the JPEG.
// A photo with transparency: "KYTHM003", w, h, the size of the RGBA pixels,
// their size compressed, SHA-256 of the pixels, the pixels (zlib). Versions
// up to 0.19.2 wrote every photo this way, ten times as large; they still read.
// Video records: "KYTHV002" and "KYTHV001", the same fields with the duration
// (ms, -1 unknown) before the picture and at the end of the hashed bytes.
constexpr qsizetype videoHeaderSize = headerSize + 8;
constexpr qsizetype recordLimit = 2 * 1024 * 1024;
// Thumbnails are small and four are made at once: one thread each.
void singleThread(const vips::VImage &image) {
#ifdef VIPS_META_CONCURRENCY
  vips_image_set_int(image.get_image(), VIPS_META_CONCURRENCY, 1);
#else
  Q_UNUSED(image);
#endif
}
bool opaque(const QImage &image) {
  for (int y = 0; y < image.height(); ++y) {
    const uchar *line = image.constScanLine(y);
    uchar all = 255;
    for (int x = 0; x < image.width(); ++x)
      all &= line[x * 4 + 3];
    if (all != 255)
      return false;
  }
  return true;
}
// Quality 80 with halved colour resolution: about 30 KB instead of 385 KB
// (240 real thumbnails, PSNR 36 dB on average, 27 dB for the noisiest one).
// Empty when it cannot be encoded.
QByteArray toJpeg(const QImage &image) {
  using vips::VImage;
  try {
    auto rgba = VImage::new_from_memory(
        const_cast<uchar *>(image.constBits()), size_t(image.sizeInBytes()),
        image.width(), image.height(), 4, VIPS_FORMAT_UCHAR);
    auto rgb = rgba.extract_band(0, VImage::option()->set("n", 3))
                   .copy(VImage::option()->set("interpretation",
                                               VIPS_INTERPRETATION_sRGB));
    singleThread(rgb);
    void *data = nullptr;
    size_t length = 0;
    rgb.write_to_buffer(".jpg", &data, &length,
                        VImage::option()
                            ->set("Q", 80)
                            ->set("optimize_coding", true)
                            ->set("subsample_mode", VIPS_FOREIGN_SUBSAMPLE_ON)
                            ->set("keep", VIPS_FOREIGN_KEEP_NONE));
    const std::unique_ptr<void, decltype(&g_free)> owner(data, &g_free);
    return QByteArray(static_cast<const char *>(data), qsizetype(length));
  } catch (const std::exception &) {
    vips_error_clear();
    return {};
  }
}
QImage fromJpeg(const char *data, qsizetype length, int w, int h) {
  using vips::VImage;
  try {
    VipsImage *loaded = nullptr;
    if (vips_jpegload_buffer(const_cast<char *>(data), size_t(length), &loaded,
                             "access", VIPS_ACCESS_SEQUENTIAL, "fail_on",
                             VIPS_FAIL_ON_ERROR, nullptr))
      throw vips::VError();
    VImage image(loaded);
    if (image.width() != w || image.height() != h || image.bands() != 3 ||
        image.format() != VIPS_FORMAT_UCHAR)
      return {};
    singleThread(image);
    size_t bytes = 0;
    const std::unique_ptr<void, decltype(&g_free)> rgb(
        image.write_to_memory(&bytes), &g_free);
    QImage rgba(w, h, QImage::Format_RGBA8888);
    if (rgba.isNull() || bytes != size_t(w) * size_t(h) * 3)
      return {};
    PixelSimd::rgbToRgba(static_cast<const unsigned char *>(rgb.get()),
                         rgba.bits(), size_t(w) * size_t(h));
    return rgba;
  } catch (const std::exception &) {
    vips_error_clear();
    return {};
  }
}
// large: the record is an opaque picture in the old format.
QImage readRecord(const QString &dir, const QString &key, bool video,
                  qint64 *durationMs, bool *large) {
  if (dir.isEmpty())
    return {};
  const qsizetype header = video ? videoHeaderSize : headerSize;
  const auto name = filename(dir, key);
  QFileInfo info(name);
  if (!info.isFile() || info.isSymLink() || info.size() < header ||
      info.size() > recordLimit)
    return {};
  QFile file(name);
  if (!file.open(QIODevice::ReadOnly))
    return {};
  const auto bytes = file.read(recordLimit + 1);
  if (bytes.size() < header)
    return {};
  const auto magic = bytes.first(8);
  const bool jpeg = magic == (video ? "KYTHV002" : "KYTHM004");
  if (!jpeg && magic != (video ? "KYTHV001" : "KYTHM003"))
    return {};
  auto number = [&](int offset) {
    return qFromBigEndian<quint32>(bytes.constData() + offset);
  };
  const auto w = number(8), h = number(12), raw = number(16),
             compressed = number(20);
  if (!w || !h || w > 512 || h > 512 || raw != w * h * (jpeg ? 3 : 4) ||
      compressed != quint32(bytes.size() - header))
    return {};
  const auto payload = QByteArrayView(bytes).sliced(header);
  const auto duration = QByteArrayView(bytes).sliced(headerSize, video ? 8 : 0);
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QImage image;
  if (jpeg) {
    // Checked before the decoder sees a single byte.
    hash.addData(QByteArrayView(bytes).first(24));
    hash.addData(payload);
    hash.addData(duration);
    if (hash.result() != bytes.mid(24, 32))
      return {};
    image = fromJpeg(payload.data(), payload.size(), int(w), int(h));
    if (image.isNull())
      return {};
  } else {
    image = QImage(int(w), int(h), QImage::Format_RGBA8888);
    if (image.isNull())
      return {};
    uLongf length = raw;
    if (uncompress(image.bits(), &length,
                   reinterpret_cast<const Bytef *>(payload.data()),
                   compressed) != Z_OK ||
        length != raw)
      return {};
    hash.addData(QByteArrayView(
        reinterpret_cast<const char *>(image.constBits()), raw));
    hash.addData(duration);
    if (hash.result() != bytes.mid(24, 32))
      return {};
    *large = opaque(image);
  }
  if (video) {
    const auto ms = qFromBigEndian<qint64>(duration.data());
    if (ms < -1)
      return {};
    *durationMs = ms;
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
  written(dir, bytes.size());
}
void writeRecord(const QString &dir, const QString &key, const QImage &image,
                 bool video, qint64 durationMs) {
  if (dir.isEmpty() || image.isNull() || image.width() > 512 ||
      image.height() > 512 || image.format() != QImage::Format_RGBA8888)
    return;
  const quint32 pixels = quint32(image.width()) * quint32(image.height());
  QByteArray duration;
  if (video) {
    duration.resize(8);
    qToBigEndian<qint64>(std::max<qint64>(durationMs, -1), duration.data());
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QByteArray payload = opaque(image) ? toJpeg(image) : QByteArray();
  const bool jpeg = !payload.isEmpty();
  const quint32 raw = pixels * (jpeg ? 3 : 4);
  if (!jpeg) {
    uLongf length = compressBound(raw);
    payload.resize(qsizetype(length));
    if (compress2(reinterpret_cast<Bytef *>(payload.data()), &length,
                  image.constBits(), raw, Z_BEST_SPEED) != Z_OK)
      return;
    payload.resize(qsizetype(length));
  }
  QByteArray bytes(jpeg ? (video ? "KYTHV002" : "KYTHM004")
                        : (video ? "KYTHV001" : "KYTHM003"),
                   8);
  append(bytes, quint32(image.width()));
  append(bytes, quint32(image.height()));
  append(bytes, raw);
  append(bytes, quint32(payload.size()));
  if (jpeg) {
    hash.addData(bytes);
    hash.addData(payload);
  } else
    hash.addData(QByteArrayView(
        reinterpret_cast<const char *>(image.constBits()), raw));
  hash.addData(duration);
  bytes += hash.result();
  bytes += duration;
  bytes += payload;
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
// A record of an older version is written again in the small format as it is
// read, so a full cache makes room without losing what it holds.
QImage ThumbnailDisk::read(const QString &dir, const QString &key) {
  bool large = false;
  auto image = readRecord(dir, key, false, nullptr, &large);
  if (large && !image.isNull())
    writeRecord(dir, key, image, false, -1);
  return image;
}
void ThumbnailDisk::write(const QString &dir, const QString &key,
                          const QImage &image) {
  writeRecord(dir, key, image, false, -1);
}
QImage ThumbnailDisk::readVideo(const QString &dir, const QString &key,
                                qint64 *durationMs) {
  qint64 duration = -1;
  bool large = false;
  auto image = readRecord(dir, key, true, &duration, &large);
  if (large && !image.isNull())
    writeRecord(dir, key, image, true, duration);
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

#pragma once
#include <QImage>
#include <QString>
namespace ThumbnailDisk {
QString root();
QImage read(const QString &directory, const QString &key);
void write(const QString &directory, const QString &key, const QImage &);
// Video thumbnails carry the duration in ms (-1: unknown) in their own
// record type; a photo record never reads as a video one and back.
QImage readVideo(const QString &directory, const QString &key,
                 qint64 *durationMs);
void writeVideo(const QString &directory, const QString &key, const QImage &,
                qint64 durationMs);
} // namespace ThumbnailDisk

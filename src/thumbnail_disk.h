#pragma once
#include <QByteArray>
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
// Videos the tools could not read ("KYTHF001"): remembered for 30 days and
// only with the same `tools` (VideoSource::toolIdentity()), so a broken file
// costs its time limit once instead of in every session and window. A slow
// failure (time limit, a tool killed) counts from its second time, so a busy
// disk or machine never marks a good file at once. `now`: seconds since the
// epoch, 0 for the current time (tests).
bool videoFailed(const QString &directory, const QString &key,
                 const QByteArray &tools, qint64 now = 0);
void recordVideoFailure(const QString &directory, const QString &key,
                        const QByteArray &tools, bool slow, qint64 now = 0);
void forgetVideoFailure(const QString &directory, const QString &key);
} // namespace ThumbnailDisk

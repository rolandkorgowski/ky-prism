#pragma once
// Video files without a video library in this process: every byte of an
// untrusted video is parsed by ffprobe/ffmpeg in a separate, resource-limited
// child process with a time limit, so a broken or hostile file can at worst
// fail to produce a thumbnail. Toolkit-independent (QtCore/QtGui only).
#include <QImage>
#include <QString>
#include <atomic>
#include <memory>

namespace VideoSource {
using Token = std::shared_ptr<std::atomic_bool>;

struct Info {
  qint64 durationMs = -1; // -1: unknown
  int width = 0, height = 0;
  double sampleAspect = 1.0;
  QString codec, container;
};
struct Thumbnail {
  QImage image; // RGBA8888, at most edge × edge
  qint64 durationMs = -1;
};

// Absolute paths of the tools found in PATH, empty when missing.
// PRISM_FFMPEG / PRISM_FFPROBE override them (tests); "0" disables.
QString ffmpeg();
QString ffprobe();
bool available();
// Tests: replace the tools for the rest of the process.
void setTools(const QString &ffmpeg, const QString &ffprobe);

// Content check before any parser sees the file: a regular file (never a
// FIFO or a device, opened without blocking) whose first bytes are one of the
// supported containers. Empty when it looks like a video, else the reason.
QString checkFile(const QString &path);
// ffprobe: duration, first video stream. Throws std::runtime_error.
Info probe(const QString &path, const Token &cancel, int timeoutMs = 5000);
// One frame at about a tenth of the duration (a keyframe), fitted into
// edge × edge with the display aspect and rotation. Null image when the file
// has no decodable frame there. Throws on timeout, cancel or a failed tool.
QImage frame(const QString &path, const Info &info, int edge, qint64 atMs,
             const Token &cancel, int timeoutMs = 8000);
qint64 seekPoint(qint64 durationMs);
// checkFile + probe + frame (with one retry at the start of the file).
Thumbnail thumbnail(const QString &path, int edge, const Token &cancel);
// "0:07", "12:34", "1:02:03".
QString durationText(qint64 ms);
} // namespace VideoSource

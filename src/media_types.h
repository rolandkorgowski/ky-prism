#pragma once
// The one list of file types ky-prism shows: photographs (decoded by
// libvips/LibRaw) and videos (thumbnails from a sandboxed ffmpeg process,
// playback in the GTK window). Toolkit-independent (QtCore only).
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <atomic>

namespace MediaTypes {
inline const QSet<QString> &photos() {
  static const QSet<QString> types{
      "jpg", "jpeg", "tif", "tiff", "png", "webp", "heic", "heif", "hif",
      "avif", "raw", "cr2", "cr3", "nef", "nrw", "arw", "dng", "raf",
      "rw2", "orf", "pef", "srw", "3fr", "fff", "iiq", "kdc", "mos"};
  return types;
}
inline const QSet<QString> &videos() {
  static const QSet<QString> types{"mp4", "m4v",  "mov", "mpeg", "mpg",
                                   "mkv", "webm", "avi", "wmv",  "3gp"};
  return types;
}
inline QString suffix(const QString &path) {
  const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
  const qsizetype dot = path.lastIndexOf(QLatin1Char('.'));
  return dot > slash ? path.mid(dot + 1).toLower() : QString();
}
inline bool isVideo(const QString &path) {
  return videos().contains(suffix(path));
}
inline bool isPhoto(const QString &path) {
  return photos().contains(suffix(path));
}
// The "video preview" setting: off, videos are not listed, browsed or
// opened, so neither ffmpeg nor GStreamer ever starts. On by default.
inline std::atomic_bool &videoPreviewSwitch() {
  static std::atomic_bool enabled{true};
  return enabled;
}
inline bool videosEnabled() { return videoPreviewSwitch().load(); }
inline void setVideosEnabled(bool enabled) { videoPreviewSwitch().store(enabled); }
// Photos, and videos while the preview is on.
inline bool isMedia(const QString &path) {
  const auto ext = suffix(path);
  return photos().contains(ext) || (videos().contains(ext) && videosEnabled());
}
// Case-insensitive match of the name's extension against the shown types.
inline const QRegularExpression &mediaPattern() {
  static const QRegularExpression all(
      "\\.(jpe?g|tiff?|png|webp|heic|heif|hif|avif|raw|cr[23]|fff|nef|nrw|"
      "arw|dng|raf|rw2|orf|pef|srw|3fr|iiq|kdc|mos|"
      "mp4|m4v|mov|mpe?g|mkv|webm|avi|wmv|3gp)$",
      QRegularExpression::CaseInsensitiveOption);
  static const QRegularExpression photosOnly(
      "\\.(jpe?g|tiff?|png|webp|heic|heif|hif|avif|raw|cr[23]|fff|nef|nrw|"
      "arw|dng|raf|rw2|orf|pef|srw|3fr|iiq|kdc|mos)$",
      QRegularExpression::CaseInsensitiveOption);
  return videosEnabled() ? all : photosOnly;
}
} // namespace MediaTypes

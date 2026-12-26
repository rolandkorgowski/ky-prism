#pragma once
// What decoding a whole JPEG photograph into memory needs, whether the NVIDIA
// card or all processor cores do it.
#include <QByteArray>
#include <QFile>
#include <QSize>
#include <QString>
#include <QtGlobal>
#include <atomic>
#include <memory>
#include <vips/vips8>
namespace JpegFile {
using Token = std::shared_ptr<std::atomic_bool>;
constexpr quint64 mostPixels = 250000000;
// Cores this program may use, but not more than `most`.
int threads(int most);
// The first MiB of the file, more when the notes in front of the pixels are
// longer.
QByteArray beginning(const QString &path);
QByteArray beginning(QFile &file); // opened, at its start
// The whole file in memory of our own: avoids SIGBUS when an original is cut
// short meanwhile. Throws, also when cancelled. A large file for the photo
// someone waits for may be read by several `readers`. Throws when it is longer
// than `most`.
QByteArray read(const QString &path, const Token &token, int readers = 1,
                quint64 most = 512 * 1024 * 1024);
// The longest file worth reading for a photograph: its pixels and some notes
// (a film behind the picture, for example). `fits` counts on it.
quint64 longest(const vips::VImage &header);
// Whether three components hold RGB itself, by the rule of libjpeg (JFIF, then
// Adobe's marker, then the names of the components).
bool storesRgb(const QByteArray &jpeg);
// Whether a whole photograph of this size (3 bytes a pixel) is a small part of
// the free memory; of all memory when only that is known (not Linux).
bool fits(const vips::VImage &header);
void copyProfile(const vips::VImage &header, vips::VImage &image);
// Room for a large 8-bit RGB picture. Huge pages where the system has them:
// with small ones the first write to 300 MB costs more than the copying.
struct Pixels {
  int width, height;
  size_t bytes;
  uchar *data = nullptr;
  explicit Pixels(QSize size);
  Pixels(const Pixels &) = delete;
  Pixels &operator=(const Pixels &) = delete;
  ~Pixels();
  // Hands the memory over to an image with the colours of `header`.
  vips::VImage image(const vips::VImage &header);
};
} // namespace JpegFile

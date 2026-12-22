#pragma once
#include <QSize>
#include <QString>
#include <atomic>
#include <memory>
#include <vips/vips8>
// The overview of a large uncompressed TIFF, as cameras, scanners and photo
// programs write them: hundreds of MB that libtiff reads row by row with one
// thread. Here all cores read their own rows and reduce them at once.
namespace TiffRows {
// The first picture reduced to `size` (at most two thirds of it; every pixel
// is the mean of the area it covers), as 16-bit RGB with its colour
// profile, not yet turned upright. Empty when the file is not of the plain kind
// (compressed, tiled, CMYK, with transparency, planes apart), damaged, small,
// or when cancelled: libvips reads it then.
vips::VImage reduced(const QString &path, const vips::VImage &header,
                     QSize size,
                     const std::shared_ptr<std::atomic_bool> &token);
quint64 photos();
// Smaller ones are ready in a blink anyway.
constexpr quint64 leastPhoto = 8000000;
} // namespace TiffRows

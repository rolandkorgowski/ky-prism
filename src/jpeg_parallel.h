#pragma once
#include <QString>
#include <atomic>
#include <memory>
#include <vips/vips8>
// Large JPEG photographs decoded by all processor cores at once: on computers
// without an NVIDIA card, and whenever the card cannot take a photo. Only for
// files with restart markers (see jpeg_pieces.h); the pixels are exactly those
// that libvips gives with one core.
namespace JpegParallel {
struct Photo {
  vips::VImage full;    // empty: the ordinary way decodes this one
  vips::VImage reduced; // `shrink` times smaller, when that is more than 1
};
// The whole photograph in memory: 8-bit RGB with its colour profile, not yet
// turned upright. shrink: 1, 2, 4 or 8. Never throws; a cancelled one comes
// back empty.
Photo photo(const QString &path, const vips::VImage &header, int shrink,
            const std::shared_ptr<std::atomic_bool> &token);
quint64 photos();
// Smaller photographs are ready in a blink with one core as well.
constexpr quint64 leastPhoto = 8000000;
} // namespace JpegParallel

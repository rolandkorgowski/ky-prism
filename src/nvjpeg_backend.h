#pragma once
#include <QImage>
#include <QSize>
#include <QString>
#include <atomic>
#include <memory>
#include <vips/vips8>
namespace NvjpegBackend {
vips::VImage thumbnail(const QString &, const vips::VImage &, int,
                       const std::shared_ptr<std::atomic_bool> &);
struct Photo {
  vips::VImage full;    // empty: the processor decodes this one
  vips::VImage reduced; // only when asked for
  bool starting = false; // CUDA is starting in the background: ask later
};
// The whole photograph in memory, for the photo on screen: 8-bit RGB with its
// colour profile, not yet turned upright, and also reduced to `reduced` when
// that is not empty. Never throws; a cancelled one comes back empty.
Photo photo(const QString &path, const vips::VImage &header, QSize reduced,
            const std::shared_ptr<std::atomic_bool> &token);
QString diagnostic();
bool available();
// Gives the graphics memory of idle decoders back to the card; returns the
// bytes still in use. Takes a few ms.
quint64 trim();
// Terminal cleanup only: every decoder/thumbnail worker must be joined first.
void shutdown();
quint64 decoded();
quint64 fallbacks();
quint64 photos();
// Photos with fewer pixels than this are left to the processor.
constexpr quint64 leastPhoto = 20000000;
} // namespace NvjpegBackend

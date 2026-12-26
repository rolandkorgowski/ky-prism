#pragma once
// Saving a photo that is shown turned, as a new file. No picture is ever
// compressed again with loss: a JPEG or TIFF keeps its bytes and gets another
// orientation, everything else is written as PNG or TIFF.
#include "file_ops_core.h"
#include <QByteArray>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>

namespace TurnedCopy {
enum class Kind {
  Orientation, // the file's own bytes, the turn stored in its orientation
  Pixels,      // the picture itself turned, without loss
  Developed    // a RAW photo as it is shown, 16 bit
};
// The name suffix a turned copy of this photo gets unless another is chosen.
QString suffix(const QString &source);
// Why this name cannot be used, or nothing when it can.
QString refusal(const QString &source, const QString &target);
// Writes `target` (which must not exist yet) from `source`, turned by quarter
// turns clockwise in addition to its own orientation. Throws, and leaves
// nothing behind, when that fails or is cancelled.
Kind write(const QString &source, const QString &target, int quarters,
           const std::shared_ptr<std::atomic_bool> &token,
           const Progress &progress = {});

// ----- the parts, for the tests -----
// The changes that give a TIFF structure (a TIFF file, or the EXIF block
// behind "Exif\0\0") this orientation. `read(at, count)` gives its bytes or
// throws. An existing entry is replaced; a missing one is added in a new
// directory at the end, so nothing that is already there moves. Throws when
// the structure makes no sense or would grow beyond its limits.
using Reader = std::function<QByteArray(qint64, qint64)>;
QList<FileSplice> tiffOrientation(const Reader &read, qint64 size,
                                  int orientation);
// The same for a whole JPEG, from its beginning up to the pixels.
QList<FileSplice> jpegOrientation(const QByteArray &beginning, int orientation);
} // namespace TurnedCopy

#pragma once
// Turning a shown photograph by quarter turns, clockwise. The decoder, the
// tiles and their caches keep the photo as it was read; only what is drawn,
// copied, printed or exported is turned.
#include <QPointF>
#include <QRectF>
#include <QSize>

namespace PhotoTurn {
// Any number of quarter turns as 0–3 clockwise ones (−1 is 3).
inline int normal(int quarters) { return (quarters % 4 + 4) % 4; }
inline QSize size(QSize photo, int quarters) {
  return normal(quarters) & 1 ? photo.transposed() : photo;
}
// Where a point of a photo of this size lands after the turn.
inline QPointF point(QPointF p, QSizeF photo, int quarters) {
  switch (normal(quarters)) {
  case 1:
    return {photo.height() - p.y(), p.x()};
  case 2:
    return {photo.width() - p.x(), photo.height() - p.y()};
  case 3:
    return {p.y(), photo.width() - p.x()};
  }
  return p;
}
inline QRectF rect(const QRectF &r, QSizeF photo, int quarters) {
  return QRectF(point(r.topLeft(), photo, quarters),
                point(r.bottomRight(), photo, quarters))
      .normalized();
}
// The corner of the photo as read (0 top left, then clockwise) shown at
// `corner` of the turned one.
inline int sourceCorner(int corner, int quarters) {
  return (corner - normal(quarters) + 4) % 4;
}
// The EXIF orientation (1–8) of a file whose pixels stay as they are while
// the photo is turned further. An orientation out of range counts as upright.
inline int orientation(int exif, int quarters) {
  static constexpr int next[] = {6, 7, 8, 5, 2, 3, 4, 1}; // one turn after 1–8
  if (exif < 1 || exif > 8)
    exif = 1;
  for (int i = normal(quarters); i > 0; --i)
    exif = next[exif - 1];
  return exif;
}
} // namespace PhotoTurn

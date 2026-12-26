#pragma once
#include "gtkbase.h"
#include <QImage>
#include <QPointF>
#include <QRectF>
#include <QSize>
#include <functional>
#include <memory>

// Tiled 16-bit OpenGL photo canvas. The renderer, shader, tile pyramid and
// cache policy are the ones validated in the Qt front end; only the windowing
// glue (GtkGLArea, gestures, frame clock) is GTK. The canvas is always opaque:
// interface translucency never reaches a photograph's pixels.
class PhotoView {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  explicit PhotoView(const QString &accessibleName);
  ~PhotoView();
  PhotoView(const PhotoView &) = delete;
  GtkWidget *widget() const;      // place this in the layout
  GtkWidget *focusWidget() const; // keyboard focus / shortcuts target

  std::function<void(bool)> loadingChanged;
  std::function<void(const QString &)> status, metadata, gpuReady;
  std::function<void(double)> zoomChanged;
  std::function<void()> focused;

  // `quarters`: turns clockwise the photo is shown with from the start.
  void open(const QString &path, const QString &displayProfile = {},
            int quarters = 0);
  void fit();
  // Interpolated magnification (off: sharp pixels from 1:1 upwards).
  void setSmoothZoom(bool enabled);
  bool smoothZoom() const;
  void actual();
  void scale(double factor, QPointF anchor);
  void scaleCentered(double factor);
  void pan(QPointF delta);
  // Turns the shown photo by quarter turns clockwise (negative: the other
  // way), at once and without decoding it again. The file is not touched; the
  // next photo starts upright.
  void turn(int quarters);
  int turns() const; // 0–3
  // Horizontal wheel (e.g. a thumb wheel) or a sideways touchpad swipe:
  // moves a photo wider than the view by `pixels` (positive: towards its
  // right edge) and stops at its edges. A photo that fits the width stays
  // put. Returns whether the photo moved.
  bool scrollSideways(double pixels);
  void release();
  // Lets go of tiles that are not on screen (memory runs short).
  void releaseMemory();
  void stop();
  bool busy() const;
  bool hardwareReady() const;
  bool loading() const;
  bool loadingAnimating() const;
  QSize imageSize() const; // as shown: turned
  QRectF displayedImageRect() const;
  QSize logicalSize() const;
  double devicePixelRatio() const;
  double zoomFactor() const; // image pixels → physical pixels
  int previewEdge() const;
  QSize previewViewport() const;
  QString gpu() const;
  // Read back the rendered canvas (tests); null without a GL context.
  QImage framebuffer();
  quint64 textureBytes() const;
  // The next `count` uploads find the card out of memory (tests).
  void failUploads(int count);
  // Another texture limit until the next photo (tests).
  void limitTextures(quint64 bytes);
};

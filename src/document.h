#pragma once
#include <QCache>
#include <QImage>
#include <QSize>
#include <QString>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vips/vips8>
struct Info {
  QSize size;
  QString text;
  QImage preview;
};
struct PreviewCache {
  QImage display, levelImage;
  int level = -1;
  Info info;
};
struct Tile {
  int level = 0, x = 0, y = 0;
  QImage image;
  QString key() const { return QString("%1/%2/%3").arg(level).arg(x).arg(y); }
};
class Document {
  vips::VImage original;
  QString identity;
  bool jpeg = false, alpha = false;
  double dpi = 0; // resolution stored in the file (0: none)
  quint64 materializedBytes = 0;
  std::shared_ptr<std::atomic_bool> cancellation;
  std::map<int, vips::VImage> levels;
  // A large JPEG shown from a ready preview, for the NVIDIA card or all cores
  // to decode when a finer part of it is needed. Paging stays instant.
  struct Unread {
    QString path, profile;
    vips::VImage header;
    int orientation = 1;
  };
  std::optional<Unread> unread;
  void replaceOriginal(vips::VImage pixels, int orientation,
                       const QString &profile);

  QCache<QString, QImage> cache{256 * 1024}; // KiB, worker-owned only
public:
  Info open(const QString &path, const QString &profile,
            const std::shared_ptr<std::atomic_bool> &cancel,
            const std::function<void(const Info &)> &earlyPreview = {},
            int previewEdge = 2048, QSize viewportPixels = {});
  Tile tile(int level, int x, int y);
  // Turns the opened photograph by quarter turns clockwise: size, encodePng
  // and renderForPrint then give the turned one.
  void turn(int quarters);
  // The opened photograph (orientation applied, in the profile given to
  // open) as an 8-bit PNG, downscaled to at most `maxPixels` when larger.
  QByteArray encodePng(qint64 maxPixels, QSize *encoded = nullptr);
  // Printing: the opened photograph as 8-bit RGB (or grey) on white, scaled
  // down to `pixels` when smaller than the original (never up).
  QImage renderForPrint(QSize pixels, bool grayscale);
  // Its pixels in 16 bit, without the opacity added for the canvas.
  vips::VImage photograph() const;
  double fileDpi() const { return dpi; }
  QSize size() const;
  void clear();
  static int previewBucket(int edge);
  static int sharedPreviewKiB();
  static void clearSharedPreviews();
};

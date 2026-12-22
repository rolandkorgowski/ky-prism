#include "jpeg_pieces.h"
#include <algorithm>
#include <numeric>
namespace {
struct Header {
  int width = 0, height = 0, interval = 0;
  int across = 1, down = 1; // blocks in a unit (MCU)
  bool usable = false, sawFrame = false, smoothed = false, scans = false;
  void see(int marker, const unsigned char *b, size_t n) {
    if (marker == 0xdd && n >= 2)
      interval = b[0] << 8 | b[1];
    else if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 &&
             marker != 0xc8 && marker != 0xcc) {
      // Baseline or extended Huffman, 8 bits, three components, once.
      usable = !sawFrame && marker <= 0xc1 && n == 15 && b[0] == 8 && b[5] == 3;
      sawFrame = true;
      if (!usable)
        return;
      height = b[1] << 8 | b[2];
      width = b[3] << 8 | b[4];
      int least = 4;
      for (int c = 0; c < 3; ++c) {
        const int h = b[7 + 3 * c] >> 4, v = b[7 + 3 * c] & 15;
        usable = usable && h >= 1 && h <= 4 && v >= 1 && v <= 4;
        across = std::max(across, h);
        down = std::max(down, v);
        least = std::min(least, v);
      }
      smoothed = least < down;
    } else if (marker == 0xda) // all three components in one go
      scans = n == 10 && b[0] == 3 && b[7] == 0 && b[8] == 63 && b[9] == 0;
  }
  bool good() const {
    return usable && scans && interval > 0 && width > 0 && height > 0;
  }
};
} // namespace
bool JpegPieces::promising(const unsigned char *jpeg, size_t length) {
  if (length < 4 || jpeg[0] != 0xff || jpeg[1] != 0xd8)
    return false;
  Header header;
  return jpegSegments(jpeg, length,
                      [&](int marker, const unsigned char *body, size_t n) {
                        header.see(marker, body, n);
                      }) &&
         header.good();
}
JpegPieces::JpegPieces(const unsigned char *jpeg, size_t length, int width,
                       int height, int wanted)
    : data(jpeg) {
  if (length < 4 || jpeg[0] != 0xff || jpeg[1] != 0xd8)
    return;
  Header header;
  head = {0xff, 0xd8};
  scan = jpegSegments(jpeg, length, [&](int marker, const unsigned char *body,
                                        size_t n) {
    header.see(marker, body, n);
    // Of the notes in the file only those that say how colours are stored.
    if (marker == 0xfe || (marker >= 0xe0 && marker <= 0xef &&
                           !(marker == 0xe0 && jpegJfif(body, n)) &&
                           !(marker == 0xee && jpegAdobe(body, n))))
      return;
    if (marker >= 0xc0 && marker <= 0xc1)
      heightAt = head.size() + 5;
    head.insert(head.end(), body - 4, body + n);
  });
  if (!scan || !header.good() || header.width != width ||
      header.height != height)
    return;
  // Where the markers are. In the pixels every byte ff is followed by 00.
  const unsigned char *p = jpeg + scan, *const last = jpeg + length;
  while (!end) {
    p = static_cast<const unsigned char *>(
        std::memchr(p, 0xff, size_t(last - p)));
    if (!p || p + 1 >= last)
      return; // cut short
    const int marker = p[1];
    if (marker == 0xff) {
      ++p;
      continue;
    }
    if (marker >= 0xd0 && marker <= 0xd7) {
      if (size_t(marker - 0xd0) != markers.size() % 8)
        return;
      markers.push_back(size_t(p - jpeg));
    } else if (marker == 0xd9)
      end = size_t(p - jpeg);
    else if (marker)
      return; // another scan, or a height that comes afterwards
    p += 2;
  }
  // Pieces can begin where a marker and a row of units fall together: every
  // `stepIntervals` markers, which is every `stepRows` rows of units.
  const int unit = 8 * header.down;
  const size_t perRow = size_t(width + 8 * header.across - 1) /
                        size_t(8 * header.across),
               rows = size_t(height + unit - 1) / size_t(unit),
               interval = size_t(header.interval),
               intervals = (perRow * rows + interval - 1) / interval;
  if (markers.size() + 1 != intervals)
    return;
  const size_t common = std::gcd(interval, perRow),
               stepIntervals = perRow / common, stepRows = interval / common,
               steps = (rows + stepRows - 1) / stepRows,
               each = std::max(steps / size_t(std::max(1, wanted)),
                               size_t(header.smoothed ? 4 : 1));
  if (steps < 2 * each)
    return;
  auto rowOf = [&](size_t step) {
    return int(std::min(size_t(height), step * stepRows * size_t(unit)));
  };
  for (size_t step = 0; step < steps; step += each) {
    const size_t next = std::min(steps, step + each);
    const size_t first = header.smoothed && step ? step - 1 : step,
                 past = header.smoothed ? std::min(steps, next + 1) : next;
    Piece piece;
    piece.top = rowOf(step);
    piece.rows = rowOf(next) - piece.top;
    piece.above = piece.top - rowOf(first);
    piece.below = rowOf(past) - rowOf(next);
    piece.from = first * stepIntervals;
    piece.to = std::min(intervals, past * stepIntervals);
    pieces.push_back(piece);
  }
}
int JpegPieces::tallest() const {
  int most = 0;
  for (const auto &piece : pieces)
    most = std::max(most, piece.above + piece.rows + piece.below);
  return most;
}
void JpegPieces::write(size_t i, std::vector<unsigned char> &out) const {
  const Piece &piece = pieces.at(i);
  const size_t from = piece.from ? markers[piece.from - 1] + 2 : scan,
               to = piece.to > markers.size() ? end : markers[piece.to - 1];
  const int height = piece.above + piece.rows + piece.below;
  out.clear();
  out.reserve(head.size() + (to - from) + 2);
  out = head;
  out[heightAt] = static_cast<unsigned char>(height >> 8);
  out[heightAt + 1] = static_cast<unsigned char>(height & 255);
  out.insert(out.end(), data + from, data + to);
  // Markers count from 0 to 7 in turn, in this small file as well.
  for (size_t m = piece.from + 1; m < piece.to; ++m)
    out[head.size() + (markers[m - 1] - from) + 1] =
        static_cast<unsigned char>(0xd0 + (m - 1 - piece.from) % 8);
  out.push_back(0xff);
  out.push_back(0xd9);
}

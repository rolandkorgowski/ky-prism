#pragma once
// Cutting a JPEG into pieces that are decoded at the same time. The pixels of
// a JPEG are one long chain of bits, but many cameras and programs put restart
// markers into it, usually one after every row of blocks, and from each of them
// decoding can start anew. A run of rows between two markers, with the tables
// of the file in front, is a small JPEG of its own.
// Plain C++ without Qt: the NVIDIA module uses it as well.
#include <cstddef>
#include <cstring>
#include <vector>

// Calls visit(marker, body, length) for every segment in front of the pixels,
// the scan header (0xda) included. Returns where the pixels begin, or 0 when
// the file ends or makes no sense before that.
template <typename Visit>
size_t jpegSegments(const unsigned char *d, size_t n, Visit visit) {
  for (size_t at = 2; at + 4 <= n;) {
    if (d[at] != 0xff) {
      ++at; // libjpeg skips garbage between segments too
      continue;
    }
    const int marker = d[at + 1];
    if (marker == 0xff) { // padding
      ++at;
      continue;
    }
    if (marker == 0 || marker == 1 || (marker >= 0xd0 && marker <= 0xd8)) {
      at += 2; // no length follows
      continue;
    }
    const size_t length = size_t(d[at + 2]) << 8 | d[at + 3];
    if (length < 2 || at + 2 + length > n || marker == 0xd9)
      return 0;
    visit(marker, d + at + 4, length - 2);
    at += 2 + length;
    if (marker == 0xda)
      return at;
  }
  return 0;
}
inline bool jpegJfif(const unsigned char *body, size_t length) {
  return length >= 14 && !std::memcmp(body, "JFIF", 5);
}
inline bool jpegAdobe(const unsigned char *body, size_t length) {
  return length >= 12 && !std::memcmp(body, "Adobe", 5);
}

class JpegPieces {
public:
  struct Piece {
    int top = 0, rows = 0; // the rows of the photo it gives
    // Rows decoded around them only because colours of a lower resolution are
    // smoothed with their neighbours; to be thrown away.
    int above = 0, below = 0;
    size_t from = 0, to = 0; // restart intervals [from, to)
  };
  // Only the beginning of the file (up to the pixels) is looked at: whether
  // the rest is worth reading for this purpose.
  static bool promising(const unsigned char *jpeg, size_t length);
  // Cuts the file into about `wanted` pieces. empty() when it cannot be cut:
  // no markers, progressive, not three components of 8 bits, another size than
  // expected, or anything about the markers that is not exactly as it should
  // be (a damaged file is for the ordinary decoder). `jpeg` must outlive this.
  JpegPieces(const unsigned char *jpeg, size_t length, int width, int height,
             int wanted);
  bool empty() const { return pieces.empty(); }
  size_t size() const { return pieces.size(); }
  const Piece &operator[](size_t i) const { return pieces[i]; }
  // The most rows a piece has, with those to be thrown away.
  int tallest() const;
  // Piece `i` as a JPEG file of above + rows + below rows.
  void write(size_t i, std::vector<unsigned char> &out) const;

private:
  const unsigned char *data;
  size_t scan = 0, end = 0, heightAt = 0; // heightAt: in `head`
  std::vector<unsigned char> head;
  std::vector<size_t> markers; // where they are; one fewer than intervals
  std::vector<Piece> pieces;
};

#include "jpeg_parallel.h"
#include "jpeg_file.h"
#include "jpeg_pieces.h"
#include "together.h"
#include <algorithm>
#include <csetjmp>
#include <cstdio> // jpeglib.h needs it
#include <jpeglib.h>
#include <optional>
#include <stdexcept>
#include <vector>
namespace {
std::atomic<quint64> whole{0};
// libjpeg ends the program when a file is damaged, unless its error handler
// jumps out. That skips destructors, so nothing between the jump and its
// target may own anything: see decode().
struct Decoder {
  jpeg_decompress_struct info{};
  jpeg_error_mgr errors{};
  std::jmp_buf out;
};
// What one thread keeps from piece to piece.
struct Workspace {
  std::vector<unsigned char> jpeg, unwanted;
  std::vector<unsigned short> sums;
  Decoder decoder;
};
// Decodes one piece into the picture, `row` bytes a row. False when anything
// about it is not in order, or when cancelled.
bool decode(Decoder &d, const std::vector<unsigned char> &jpeg,
            const JpegPieces::Piece &piece, int width, unsigned char *picture,
            size_t row, unsigned char *unwanted, const std::atomic_bool &stop) {
  d.info.err = jpeg_std_error(&d.errors);
  d.info.client_data = &d;
  d.errors.error_exit = [](j_common_ptr info) {
    std::longjmp(static_cast<Decoder *>(info->client_data)->out, 1);
  };
  d.errors.output_message = [](j_common_ptr) {};
  if (setjmp(d.out)) {
    jpeg_destroy_decompress(&d.info);
    return false;
  }
  jpeg_create_decompress(&d.info);
  jpeg_mem_src(&d.info, jpeg.data(), static_cast<unsigned long>(jpeg.size()));
  jpeg_read_header(&d.info, TRUE);
  d.info.out_color_space = JCS_RGB;
  jpeg_start_decompress(&d.info);
  const int rows = piece.above + piece.rows + piece.below;
  bool good = int(d.info.output_width) == width &&
              int(d.info.output_height) == rows &&
              d.info.output_components == 3;
  while (good && int(d.info.output_scanline) < rows) {
    JSAMPROW lines[8];
    const int at = int(d.info.output_scanline), count = std::min(8, rows - at);
    for (int i = 0; i < count; ++i) {
      const int y = at + i - piece.above;
      lines[i] = y >= 0 && y < piece.rows
                     ? picture + size_t(piece.top + y) * row
                     : unwanted;
    }
    jpeg_read_scanlines(&d.info, lines, JDIMENSION(count));
    good = !stop.load(std::memory_order_relaxed) && !d.errors.num_warnings;
  }
  if (good) {
    jpeg_finish_decompress(&d.info);
    good = !d.errors.num_warnings;
  }
  jpeg_destroy_decompress(&d.info);
  return good;
}
// The mean of every `shrink` x `shrink` pixels, as libjpeg reduces while it
// decodes. Rows [top, top + rows) of the picture; `top` divides by 8, and
// columns and rows left over at the far edges are dropped, as libvips does.
void reduce(const JpegFile::Pixels &from, JpegFile::Pixels &to, int shrink,
            int top, int rows, std::vector<unsigned short> &sums) {
  const size_t row = size_t(from.width) * 3, out = size_t(to.width) * 3;
  const size_t used = out * size_t(shrink);
  const unsigned area = unsigned(shrink * shrink);
  const int last = std::min(to.height, (top + rows) / shrink);
  sums.resize(used);
  for (int y = top / shrink; y < last; ++y) {
    std::fill(sums.begin(), sums.end(), 0);
    for (int i = 0; i < shrink; ++i) {
      const unsigned char *in = from.data + size_t(y * shrink + i) * row;
      for (size_t x = 0; x < used; ++x)
        sums[x] = static_cast<unsigned short>(sums[x] + in[x]);
    }
    unsigned char *target = to.data + size_t(y) * out;
    const unsigned short *sum = sums.data();
    for (size_t x = 0; x < out; x += 3, sum += 3 * shrink)
      for (size_t c = 0; c < 3; ++c) {
        unsigned value = area / 2;
        for (int i = 0; i < shrink; ++i)
          value += sum[size_t(3 * i) + c];
        target[x + c] = static_cast<unsigned char>(value / area);
      }
  }
}
} // namespace
JpegParallel::Photo
JpegParallel::photo(const QString &path, const vips::VImage &header, int shrink,
                    const std::shared_ptr<std::atomic_bool> &token) {
  const int threads = JpegFile::threads(16);
  const auto size = quint64(header.width()) * quint64(header.height());
  if (threads < 2 || header.bands() != 3 ||
      header.format() != VIPS_FORMAT_UCHAR ||
      header.interpretation() != VIPS_INTERPRETATION_sRGB ||
      size < leastPhoto || size > JpegFile::mostPixels ||
      (shrink != 1 && shrink != 2 && shrink != 4 && shrink != 8) ||
      !JpegFile::fits(header))
    return {};
  try {
    const auto beginning = JpegFile::beginning(path);
    if (!JpegPieces::promising(
            reinterpret_cast<const unsigned char *>(beginning.constData()),
            size_t(beginning.size())))
      return {};
    const auto encoded = JpegFile::read(path, token, 4, JpegFile::longest(header));
    const JpegPieces pieces(
        reinterpret_cast<const unsigned char *>(encoded.constData()),
        size_t(encoded.size()), header.width(), header.height(),
        int(std::clamp<quint64>(size / 1500000, 4 * quint64(threads), 64)));
    if (pieces.empty())
      return {};
    JpegFile::Pixels full({header.width(), header.height()});
    std::optional<JpegFile::Pixels> less;
    if (shrink > 1)
      less.emplace(QSize(header.width() / shrink, header.height() / shrink));
    std::atomic<size_t> next{0};
    const size_t row = size_t(full.width) * 3;
    together(threads, [&](const std::atomic_bool &stop) {
      Workspace own;
      own.unwanted.resize(row);
      for (size_t i; !stop && (i = next++) < pieces.size();) {
        pieces.write(i, own.jpeg);
        if (!decode(own.decoder, own.jpeg, pieces[i], full.width, full.data, row,
                    own.unwanted.data(), *token))
          throw std::runtime_error("JPEG: not decoded");
        if (less)
          reduce(full, *less, shrink, pieces[i].top, pieces[i].rows, own.sums);
      }
    });
    Photo result{full.image(header), {}};
    if (less)
      result.reduced = less->image(header);
    ++whole;
    return result;
  } catch (const std::exception &) {
    vips_error_clear(); // the ordinary way tells what is wrong with the file
    return {};
  }
}
quint64 JpegParallel::photos() { return whole.load(); }

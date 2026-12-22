#pragma once
#include <stddef.h>
#include <stdint.h>
// Private versioned C ABI. The CPU application never links CUDA libraries.
// Status: 0 success, 1 unavailable, 2 unsupported, 3 failed, 4 cancelled,
// 5 no room on the card just now.
struct PrismNvjpegApi {
  uint32_t version;
  void *(*create)(char *, size_t);
  void (*destroy)(void *);
  int (*decode)(void *, const unsigned char *, size_t, int, int,
                unsigned char *, int, int, int (*)(void *), void *, char *,
                size_t);
  // The whole photograph as tightly packed RGB (width * height * 3 bytes), and
  // when `reducedWidth` is not 0 also reduced to that size. Goes before
  // waiting thumbnails.
  int (*photo)(void *, const unsigned char *, size_t, int, int, unsigned char *,
               unsigned char *, int reducedWidth, int reducedHeight,
               int (*)(void *), void *, char *, size_t);
  // Gives the graphics memory of idle decoders back; returns the bytes that
  // are still held. Safe while other threads decode.
  size_t (*trim)(void *);
};
constexpr uint32_t prismNvjpegAbi = 3;
using PrismNvjpegEntry = const PrismNvjpegApi *(*)();

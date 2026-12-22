#include "nvjpeg_resize.h"
#include <cuda_runtime.h>
#include <math_constants.h>
namespace {
__device__ float sinc(float x) {
  x = fabsf(x);
  return x < 1.e-6f ? 1.f : sinf(CUDART_PI_F * x) / (CUDART_PI_F * x);
}
__global__ void plan(float *weights, int *starts, int in, int out, int taps) {
  const int p = blockIdx.x * blockDim.x + threadIdx.x;
  if (p >= out)
    return;
  const float scale = fmaxf(1.f, float(in) / out);
  const float center = (p + .5f) * float(in) / out - .5f;
  const int first = int(ceilf(center - 3.f * scale));
  starts[p] = first;
  float sum = 0;
  for (int k = 0; k < taps; ++k) {
    const int at = first + k;
    const float x = (at - center) / scale;
    const float w =
        at >= 0 && at < in && fabsf(x) < 3.f ? sinc(x) * sinc(x / 3.f) : 0.f;
    weights[p * taps + k] = w;
    sum += w;
  }
  for (int k = 0; k < taps; ++k)
    weights[p * taps + k] /= sum;
}
// Input rows [from, to) reduced to `ow` columns.
__global__ void horizontal(PrismResize r, int from, int to) {
  const size_t p = size_t(blockIdx.x) * blockDim.x + threadIdx.x;
  if (p >= size_t(r.ow) * (to - from))
    return;
  const int x = p % r.ow, y = from + int(p / r.ow), first = r.xs[x];
  float red = 0, green = 0, blue = 0;
  for (int k = 0; k < r.xt; ++k) {
    const int sx = first + k;
    if (sx < 0 || sx >= r.iw)
      continue;
    const float w = r.xw[x * r.xt + k];
    const auto sample = r.src + size_t(y) * r.pitch + sx * 3;
    red = fmaf(w, float(sample[0]), red);
    green = fmaf(w, float(sample[1]), green);
    blue = fmaf(w, float(sample[2]), blue);
  }
  r.temp[p] = make_float4(red, green, blue, 0);
}
__device__ unsigned char quantize(float f) {
  return static_cast<unsigned char>(fminf(255.f, fmaxf(0.f, roundf(f))));
}
__global__ void vertical(PrismResize r, int from, int to, int outFrom,
                         int outTo) {
  const size_t p = size_t(blockIdx.x) * blockDim.x + threadIdx.x;
  if (p >= size_t(r.ow) * (outTo - outFrom))
    return;
  const int x = p % r.ow, y = outFrom + int(p / r.ow), first = r.ys[y];
  float red = 0, green = 0, blue = 0;
  for (int k = 0; k < r.yt; ++k) {
    const int sy = first + k;
    if (sy < from || sy >= to)
      continue;
    const float w = r.yw[y * r.yt + k];
    const auto sample = r.temp[size_t(sy - from) * r.ow + x];
    red = fmaf(w, sample.x, red);
    green = fmaf(w, sample.y, green);
    blue = fmaf(w, sample.z, blue);
  }
  const auto pixel = r.out + (size_t(y) * r.ow + x) * 3;
  pixel[0] = quantize(red);
  pixel[1] = quantize(green);
  pixel[2] = quantize(blue);
}
} // namespace
cudaError_t prismResizePlan(const PrismResize &r, cudaStream_t stream) {
  plan<<<(r.ow + 127) / 128, 128, 0, stream>>>(r.xw, r.xs, r.iw, r.ow, r.xt);
  plan<<<(r.oh + 127) / 128, 128, 0, stream>>>(r.yw, r.ys, r.ih, r.oh, r.yt);
  return cudaGetLastError();
}
cudaError_t prismResizeRows(const PrismResize &r, int from, int to, int outFrom,
                            int outTo, cudaStream_t stream) {
  horizontal<<<(size_t(r.ow) * (to - from) + 255) / 256, 256, 0, stream>>>(
      r, from, to);
  vertical<<<(size_t(r.ow) * (outTo - outFrom) + 255) / 256, 256, 0, stream>>>(
      r, from, to, outFrom, outTo);
  return cudaGetLastError();
}

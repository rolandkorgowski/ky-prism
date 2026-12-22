#pragma once
#include <cuda_runtime_api.h>
// Own CUDA kernels; no NVIDIA sample/source code is copied here.
// A Lanczos3 reduction of RGB rows `pitch` apart to tightly packed RGB.
struct PrismResize {
  const unsigned char *src;
  size_t pitch;
  int iw, ih;
  unsigned char *out;
  int ow, oh;
  float *xw, *yw; // weights and first samples of every column and row
  int *xs, *ys;
  int xt, yt;   // samples per column and row
  float4 *temp; // `ow` wide, one row for every input row of a band
};
cudaError_t prismResizePlan(const PrismResize &, cudaStream_t);
// Output rows [outFrom, outTo), made of the input rows [from, to).
cudaError_t prismResizeRows(const PrismResize &, int from, int to, int outFrom,
                            int outTo, cudaStream_t);

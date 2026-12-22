// NVIDIA nvJPEG is linked dynamically, never redistributed in our bundles.
// Its vendor notices are preserved in NVIDIA-NVJPEG-NOTICE.txt.
#include "jpeg_pieces.h"
#include "nvjpeg_abi.h"
#include "nvjpeg_resize.h"
#include "together.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cuda_runtime.h>
#include <memory>
#include <mutex>
#include <nvjpeg.h>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
namespace {
constexpr size_t MiB = 1024 * 1024;
struct Failure : std::runtime_error {
  int code;
  Failure(int c, const std::string &s) : runtime_error(s), code(c) {}
};
void cu(cudaError_t result, const char *where) {
  if (result != cudaSuccess)
    throw Failure(3, std::string(where) + ": " + cudaGetErrorString(result));
}
void nv(nvjpegStatus_t result, const char *where) {
  if (result != NVJPEG_STATUS_SUCCESS)
    throw Failure(result == NVJPEG_STATUS_JPEG_NOT_SUPPORTED ? 2 : 3,
                  std::string(where) + ": nvJPEG status " +
                      std::to_string(result));
}
void text(char *dest, size_t cap, const char *s) {
  if (dest && cap)
    std::snprintf(dest, cap, "%s", s);
}
struct Budget {
  std::mutex mutex;
  int deviceIndex = 0;
  size_t limit = 0, used = 0, pinned = 0;
  std::unordered_map<void *, size_t> device, host;
  int alloc(void **p, size_t n, bool pin) noexcept {
    try {
      std::lock_guard lock(mutex);
      *p = nullptr;
      if (cudaSetDevice(deviceIndex) != cudaSuccess)
        return 1;
      auto &amount = pin ? pinned : used;
      const auto ceiling = pin ? 512 * MiB : limit;
      if (!n || n > ceiling || amount > ceiling - n)
        return 1;
      auto result =
          pin ? cudaHostAlloc(p, n, cudaHostAllocDefault) : cudaMalloc(p, n);
      if (result != cudaSuccess) {
        *p = nullptr;
        return 1;
      }
      try {
        (pin ? host : device).emplace(*p, n);
      } catch (...) {
        if (pin)
          cudaFreeHost(*p);
        else
          cudaFree(*p);
        *p = nullptr;
        return 1;
      }
      amount += n;
      return 0;
    } catch (...) {
      return 1;
    }
  }
  int free(void *p, bool pin) noexcept {
    try {
      if (!p)
        return 0;
      std::lock_guard lock(mutex);
      if (cudaSetDevice(deviceIndex) != cudaSuccess)
        return 1;
      auto &map = pin ? host : device;
      auto it = map.find(p);
      if (it == map.end())
        return 1;
      auto result = pin ? cudaFreeHost(p) : cudaFree(p);
      if (result != cudaSuccess)
        return 1;
      (pin ? pinned : used) -= it->second;
      map.erase(it);
      return 0;
    } catch (...) {
      return 1;
    }
  }
};
struct Buffer {
  Budget *budget = nullptr;
  void *data = nullptr;
  size_t capacity = 0;
  bool pinned = false;
  Buffer(Budget &b, bool pin = false) : budget(&b), pinned(pin) {}
  ~Buffer() { budget->free(data, pinned); }
  void reserve(size_t n) {
    if (n <= capacity)
      return;
    // Reuse buffers; round up modestly without doubling hundreds of MB.
    n = (n + MiB - 1) / MiB * MiB;
    budget->free(data, pinned);
    data = nullptr;
    capacity = 0;
    if (budget->alloc(&data, n, pinned))
      throw Failure(3, "nvJPEG: memory budget/allocation failed");
    capacity = n;
  }
};
// nvJPEG itself with our memory budget. May be used by several decoders at once.
struct Library {
  nvjpegHandle_t handle = nullptr;
  nvjpegDevAllocatorV2_t da{};
  nvjpegPinnedAllocatorV2_t pa{};
  void start(Budget &budget) {
    da = {+[](void *p, void **d, size_t n, cudaStream_t) {
            return static_cast<Budget *>(p)->alloc(d, n, false);
          },
          +[](void *p, void *d, size_t, cudaStream_t) {
            return static_cast<Budget *>(p)->free(d, false);
          },
          &budget};
    pa = {+[](void *p, void **d, size_t n, cudaStream_t) {
            return static_cast<Budget *>(p)->alloc(d, n, true);
          },
          +[](void *p, void *d, size_t, cudaStream_t) {
            return static_cast<Budget *>(p)->free(d, true);
          },
          &budget};
    unsigned flags = NVJPEG_FLAGS_BITSTREAM_STRICT;
#ifdef NVJPEG_FLAGS_REDUCED_MEMORY_DECODE
    flags |= NVJPEG_FLAGS_REDUCED_MEMORY_DECODE;
#endif
#ifdef NVJPEG_FLAGS_UPSAMPLING_WITH_INTERPOLATION
    flags |= NVJPEG_FLAGS_UPSAMPLING_WITH_INTERPOLATION;
#endif
    nv(nvjpegCreateExV2(NVJPEG_BACKEND_GPU_HYBRID, &da, &pa, flags, &handle),
       "nvjpegCreateExV2");
  }
  ~Library() {
    if (handle)
      nvjpegDestroy(handle);
  }
};
// What decodes one JPEG at a time.
struct Decoder {
  cudaStream_t stream = nullptr;
  cudaEvent_t done = nullptr;
  nvjpegHandle_t library = nullptr; // not ours
  nvjpegJpegDecoder_t decoder = nullptr;
  nvjpegJpegState_t state = nullptr;
  nvjpegJpegStream_t jpeg = nullptr;
  nvjpegDecodeParams_t params = nullptr;
  nvjpegBufferPinned_t pinned = nullptr;
  nvjpegBufferDevice_t device = nullptr;
  void start(Library &with) {
    library = with.handle;
    int least = 0, greatest = 0;
    cu(cudaDeviceGetStreamPriorityRange(&least, &greatest),
       "cudaDeviceGetStreamPriorityRange");
    cu(cudaStreamCreateWithPriority(&stream, cudaStreamNonBlocking, least),
       "cudaStreamCreate");
    cu(cudaEventCreateWithFlags(&done,
                                cudaEventDisableTiming | cudaEventBlockingSync),
       "cudaEventCreate");
    nv(nvjpegDecoderCreate(library, NVJPEG_BACKEND_GPU_HYBRID, &decoder),
       "nvjpegDecoderCreate");
    nv(nvjpegDecoderStateCreate(library, decoder, &state),
       "nvjpegDecoderStateCreate");
    nv(nvjpegJpegStreamCreate(library, &jpeg), "nvjpegJpegStreamCreate");
    nv(nvjpegDecodeParamsCreate(library, &params), "nvjpegDecodeParamsCreate");
    nv(nvjpegDecodeParamsSetOutputFormat(params, NVJPEG_OUTPUT_RGBI),
       "nvjpegDecodeParamsSetOutputFormat");
    nv(nvjpegBufferPinnedCreateV2(library, &with.pa, &pinned),
       "nvjpegBufferPinnedCreateV2");
    nv(nvjpegBufferDeviceCreateV2(library, &with.da, &device),
       "nvjpegBufferDeviceCreateV2");
    nv(nvjpegStateAttachPinnedBuffer(state, pinned),
       "nvjpegStateAttachPinnedBuffer");
    nv(nvjpegStateAttachDeviceBuffer(state, device),
       "nvjpegStateAttachDeviceBuffer");
  }
  // Nothing may be freed while the card still works with it.
  void drain() {
    if (stream)
      cudaStreamSynchronize(stream);
  }
  ~Decoder() {
    drain();
    if (state)
      nvjpegJpegStateDestroy(state);
    if (pinned)
      nvjpegBufferPinnedDestroy(pinned);
    if (device)
      nvjpegBufferDeviceDestroy(device);
    if (params)
      nvjpegDecodeParamsDestroy(params);
    if (jpeg)
      nvjpegJpegStreamDestroy(jpeg);
    if (decoder)
      nvjpegDecoderDestroy(decoder);
    if (done)
      cudaEventDestroy(done);
    if (stream)
      cudaStreamDestroy(stream);
  }
};
struct Session : Library, Decoder {
  cudaEvent_t copied = nullptr;
  Buffer rgb, temp, xw, yw, xs, ys, result, hostResult;
  explicit Session(Budget &b)
      : rgb(b), temp(b), xw(b), yw(b), xs(b), ys(b), result(b),
        hostResult(b, true) {}
  void init(Budget &budget) {
    Library::start(budget);
    Decoder::start(*this);
    cu(cudaEventCreateWithFlags(&copied,
                                cudaEventDisableTiming | cudaEventBlockingSync),
       "cudaEventCreate");
  }
  ~Session() {
    drain();
    if (copied)
      cudaEventDestroy(copied);
  }
};
struct Context {
  int device = 0;
  Budget budget;
  std::mutex mutex;
  std::condition_variable changed;
  static constexpr size_t most = 4;
  std::array<bool, most> used{};
  // Graphics memory each session may hold by now, idle or not.
  std::array<size_t, most> held{};
  // Whole photographs waiting for a session; thumbnails let them go first.
  int photosWaiting = 0;
  // Budget outlives the sessions and all allocator callbacks.
  std::array<std::unique_ptr<Session>, most> sessions;
  ~Context() {
    cudaSetDevice(device);
    sessions = {};
  }
  // With `mutex` held: a free session for a photo that needs `need` bytes, or
  // -1 to wait. Small photos run four at a time; a 100 Mpx one takes 1.4 GiB,
  // so of those only as many as the budget holds. Idle sessions make room
  // first. A photo larger than the whole budget is tried when it is alone.
  int take(size_t need) {
    size_t total = 0, idle = 0;
    int best = -1;
    bool busy = false;
    for (size_t i = 0; i < most; ++i) {
      total += held[i];
      idle += used[i] ? 0 : held[i];
      busy |= used[i];
      if (!used[i] && (best < 0 || held[i] > held[size_t(best)]))
        best = int(i);
    }
    if (best < 0)
      return -1;
    const auto index = size_t(best);
    const size_t after = std::max(held[index], need);
    // Wait without taking anything down when even all idle ones are too few.
    if (busy && total - idle + after > budget.limit)
      return -1;
    for (size_t i = 0;
         i < most && total - held[index] + after > budget.limit; ++i)
      if (!used[i] && i != index && held[i]) {
        total -= held[i];
        drop(i);
      }
    used[index] = true;
    held[index] = std::max(held[index], need);
    return best;
  }
  void drop(size_t index) {
    cudaSetDevice(device);
    sessions[index].reset();
    held[index] = 0;
  }
};
// The middle step of a reduction is done in bands of at most this much.
constexpr size_t bandBytes = 128 * MiB;
// What a photo takes: our RGB copy, the reduced picture and its band, and up to
// 11.8 bytes a pixel in nvJPEG (measured with 12 to 102 Mpx, 4:4:4, baseline
// and progressive; 4:2:0 takes half).
size_t memoryFor(int iw, int ih, int ow, int oh) {
  return (size_t(iw) + 43) * 3 * size_t(ih) +
         std::min(bandBytes, size_t(ow) * size_t(ih) * 16) +
         size_t(ow) * size_t(oh) * 3 + size_t(iw) * size_t(ih) * 12 + 8 * MiB;
}
// One JPEG to decode, and who asks.
struct Job {
  const unsigned char *bytes;
  size_t length;
  int iw, ih;
  int (*cancel)(void *);
  void *arg;
  bool sensible() const {
    return bytes && length >= 2 && length <= 512 * MiB && iw > 0 && ih > 0 &&
           iw <= 65535 && ih <= 65535 && uint64_t(iw) * ih <= 250000000;
  }
  void check() const {
    if (cancel && cancel(arg))
      throw Failure(4, "nvJPEG: cancelled");
  }
};
struct Lease {
  Context &context;
  size_t index = 0;
  Lease(Context &c, size_t need, const Job &job, bool photo) : context(c) {
    // Then the processor takes this one. Thumbnails: with a small card or 100
    // Mpx photos both together are faster than either alone (measured with 0,
    // 60, 200 and 3000 ms). The photo on screen waits for a thumbnail or two.
    const auto patience = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(photo ? 300 : 60);
    std::unique_lock lock(c.mutex);
    if (photo && need > c.budget.limit)
      throw Failure(2, "nvJPEG: the card is too small for this photo");
    struct Turn {
      int &waiting;
      int one;
      ~Turn() { waiting -= one; }
    } turn{c.photosWaiting, photo ? 1 : 0};
    c.photosWaiting += turn.one;
    for (;;) {
      job.check();
      if (photo || !c.photosWaiting)
        if (const int found = c.take(need); found >= 0) {
          index = size_t(found);
          return;
        }
      if (std::chrono::steady_clock::now() > patience)
        throw Failure(5, "nvJPEG: graphics memory busy");
      c.changed.wait_for(lock, std::chrono::milliseconds(10));
    }
  }
  ~Lease() {
    std::lock_guard lock(context.mutex);
    context.used[index] = false;
    if (!context.sessions[index]) // a failed decode took it down
      context.held[index] = 0;
    context.changed.notify_all();
  }
};
void *create(char *message, size_t cap) {
  try {
    int count = 0;
    cu(cudaGetDeviceCount(&count), "cudaGetDeviceCount");
    if (!count)
      throw Failure(1, "nvJPEG: no CUDA device");
    int choice = 0;
    if (const char *value = std::getenv("PRISM_CUDA_DEVICE")) {
      char *end = nullptr;
      long parsed = std::strtol(value, &end, 10);
      if (!*value || !end || *end || parsed < 0 || parsed >= count)
        throw Failure(1, "PRISM_CUDA_DEVICE: invalid index");
      choice = int(parsed);
    }
    cudaDeviceProp props{};
    cu(cudaGetDeviceProperties(&props, choice), "cudaGetDeviceProperties");
    // What this module was compiled for, see CMakeLists.txt.
    if (props.major * 10 + props.minor < PRISM_CUDA_LEAST)
      throw Failure(1, "nvJPEG: this card is too old for the module");
    cu(cudaSetDevice(choice), "cudaSetDevice");
    size_t free = 0, total = 0;
    cu(cudaMemGetInfo(&free, &total), "cudaMemGetInfo");
    if (free < 512 * MiB)
      throw Failure(1, "nvJPEG: insufficient free VRAM");
    auto context = std::make_unique<Context>();
    context->device = choice;
    context->budget.deviceIndex = choice;
    // Half of a large free card (4 photos of 48 Mpx take 2.7 GiB), two thirds
    // of a small one. Idle sessions give theirs back: see trim().
    context->budget.limit =
        std::max(std::min<size_t>(3072 * MiB, free / 3 * 2),
                 std::min<size_t>(6144 * MiB, free / 2));
    if (const char *value = std::getenv("PRISM_CUDA_MEMORY_MIB"))
      if (const long mib = std::strtol(value, nullptr, 10); mib >= 128)
        context->budget.limit =
            std::min(context->budget.limit, size_t(mib) * MiB);
    std::string description = "nvJPEG GPU_HYBRID + CUDA Lanczos3: ";
    description += props.name;
    text(message, cap, description.c_str());
    return context.release();
  } catch (const std::exception &e) {
    text(message, cap, e.what());
    return nullptr;
  } catch (...) {
    text(message, cap, "nvJPEG: initialization failed");
    return nullptr;
  }
}
void destroy(void *p) { delete static_cast<Context *>(p); }
size_t trim(void *p) {
  auto &context = *static_cast<Context *>(p);
  {
    std::lock_guard lock(context.mutex);
    for (size_t i = 0; i < Context::most; ++i)
      if (!context.used[i] && context.sessions[i])
        context.drop(i);
  }
  std::lock_guard lock(context.budget.mutex);
  return context.budget.used;
}
// Reads the header; refuses what the processor decodes better.
void parse(Decoder &s, const Job &job) {
  nv(nvjpegJpegStreamParse(s.library, job.bytes, job.length, 0, 0, s.jpeg),
     "nvjpegJpegStreamParse");
  unsigned w = 0, h = 0;
  nv(nvjpegJpegStreamGetFrameDimensions(s.jpeg, &w, &h),
     "nvjpegJpegStreamGetFrameDimensions");
  if (w != unsigned(job.iw) || h != unsigned(job.ih))
    throw Failure(2, "nvJPEG: metadata dimension mismatch");
  unsigned components = 0;
  nv(nvjpegJpegStreamGetComponentsNum(s.jpeg, &components),
     "nvjpegJpegStreamGetComponentsNum");
  if (components != 1 && components != 3)
    throw Failure(2,
                  "nvJPEG: CMYK/extra channels use color-managed CPU fallback");
  int supported = -1;
  nv(nvjpegDecoderJpegSupported(s.decoder, s.jpeg, s.params, &supported),
     "nvjpegDecoderJpegSupported");
  if (supported)
    throw Failure(2, "nvJPEG GPU_HYBRID: JPEG encoding not supported");
}
size_t pitchFor(int width) { return (size_t(width) * 3 + 127) / 128 * 128; }
// The parsed JPEG to `out`, on the card.
void render(Decoder &s, const Job &job, unsigned char *out, size_t pitch) {
  job.check();
  nv(nvjpegDecodeJpegHost(s.library, s.decoder, s.state, s.params, s.jpeg),
     "nvjpegDecodeJpegHost");
  job.check();
  nv(nvjpegDecodeJpegTransferToDevice(s.library, s.decoder, s.state, s.jpeg,
                                      s.stream),
     "nvjpegDecodeJpegTransferToDevice");
  nvjpegImage_t destination{};
  destination.channel[0] = out;
  destination.pitch[0] = pitch;
  nv(nvjpegDecodeJpegDevice(s.library, s.decoder, s.state, &destination,
                            s.stream),
     "nvjpegDecodeJpegDevice");
}
void render(Session &s, const Job &job) {
  render(s, job, static_cast<unsigned char *>(s.rgb.data), pitchFor(job.iw));
}
// Lanczos3 from s.rgb to `ow` × `oh` in s.result.
struct Reduction {
  int ow, oh, rows, support;
  double scale;
  PrismResize r{};
  // Reserves the memory, before the expensive part of the decoding.
  Reduction(Session &s, const Job &job, int width, int height)
      : ow(width), oh(height), scale(double(job.ih) / height) {
    const int xt = int(std::ceil(6. * double(job.iw) / ow)) + 3,
              yt = int(std::ceil(6. * scale)) + 3;
    // How far around its middle an output row looks, with one row to spare.
    support = int(std::ceil(3. * scale)) + 2;
    const size_t line = size_t(ow) * sizeof(float4);
    const double fitting = double(bandBytes / line) - 2. * support - 1;
    rows = int(std::clamp(fitting / scale, 1., double(oh)));
    s.temp.reserve(line * size_t(std::min<double>(
                              job.ih, std::ceil(rows * scale) + 2. * support + 1)));
    s.xw.reserve(size_t(ow) * xt * sizeof(float));
    s.yw.reserve(size_t(oh) * yt * sizeof(float));
    s.xs.reserve(size_t(ow) * sizeof(int));
    s.ys.reserve(size_t(oh) * sizeof(int));
    s.result.reserve(size_t(ow) * oh * 3);
    r = {static_cast<unsigned char *>(s.rgb.data),
         pitchFor(job.iw),
         job.iw,
         job.ih,
         static_cast<unsigned char *>(s.result.data),
         ow,
         oh,
         static_cast<float *>(s.xw.data),
         static_cast<float *>(s.yw.data),
         static_cast<int *>(s.xs.data),
         static_cast<int *>(s.ys.data),
         xt,
         yt,
         static_cast<float4 *>(s.temp.data)};
  }
  void run(Session &s) const {
    cu(prismResizePlan(r, s.stream), "CUDA Lanczos3");
    for (int from = 0; from < oh; from += rows) {
      const int to = std::min(oh, from + rows);
      const int first = int(std::floor((from + .5) * scale - .5)) - support,
                last = int(std::ceil((to - .5) * scale - .5)) + support;
      cu(prismResizeRows(r, std::max(0, first), std::min(r.ih, last), from, to,
                         s.stream),
         "CUDA Lanczos3");
    }
  }
};
// Rows from the card to the program's memory through two halves of a pinned
// buffer: one is emptied while the card fills the other.
void download(Session &s, const Job &job, const Buffer &source, size_t pitch,
              size_t row, int rows, unsigned char *out) {
  constexpr size_t half = 16 * MiB;
  s.hostResult.reserve(2 * half);
  const int most = int(half / row), chunks = (rows + most - 1) / most;
  const cudaEvent_t filled[2] = {s.done, s.copied};
  auto pinned = [&](int i) {
    return static_cast<unsigned char *>(s.hostResult.data) + size_t(i & 1) * half;
  };
  auto count = [&](int i) { return size_t(std::min(most, rows - i * most)); };
  auto empty = [&](int i) {
    cu(cudaEventSynchronize(filled[i & 1]), "cudaEventSynchronize");
    std::memcpy(out + size_t(i) * size_t(most) * row, pinned(i), count(i) * row);
  };
  for (int i = 0; i < chunks; ++i) {
    job.check();
    if (i >= 2)
      empty(i - 2);
    cu(cudaMemcpy2DAsync(pinned(i), row,
                         static_cast<const unsigned char *>(source.data) +
                             size_t(i) * size_t(most) * pitch,
                         pitch, row, count(i), cudaMemcpyDeviceToHost, s.stream),
       "cudaMemcpy2DAsync");
    cu(cudaEventRecord(filled[i & 1], s.stream), "cudaEventRecord");
  }
  for (int i = std::max(0, chunks - 2); i < chunks; ++i)
    empty(i);
}
// A photo cut into pieces. Finding the bits of a pixel is work for the
// processor, one thread per picture in nvJPEG: 180 of the 230 ms of a 100 Mpx
// photo. So several threads hand their pieces to the card and fetch the pixels.
struct Hand : Decoder {
  Buffer rgb, host;
  std::vector<unsigned char> jpeg;
  explicit Hand(Budget &b) : rgb(b), host(b, true) {}
  ~Hand() { drain(); }
};
// Processor cores this program may use, at most 8.
int cores() {
  cpu_set_t allowed;
  if (!sched_getaffinity(0, sizeof(allowed), &allowed))
    return std::clamp(CPU_COUNT(&allowed), 1, 8);
  return int(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
}
int handsFor(const JpegPieces &pieces) {
  return int(std::min(size_t(cores()), pieces.size()));
}
int piecesFor(int iw, int ih) {
  return int(std::max<int64_t>(16, int64_t(iw) * ih / 800000));
}
size_t memoryFor(const JpegPieces &pieces, int iw, int ih, int ow, int oh) {
  const auto piece = size_t(iw) * size_t(pieces.tallest());
  return (size_t(iw) + 43) * 3 * size_t(ih) +
         std::min(bandBytes, size_t(ow) * size_t(ih) * 16) +
         size_t(ow) * size_t(oh) * 3 +
         size_t(handsFor(pieces)) * (piece * 15 + 4 * MiB) + 8 * MiB;
}
// All of it into s.rgb on the card and into `out`.
void renderPieces(Session &s, Budget &budget, const Job &job,
                  const JpegPieces &pieces, unsigned char *out) {
  std::atomic<size_t> next{0};
  const size_t row = size_t(job.iw) * 3, pitch = pitchFor(job.iw);
  auto *const picture = static_cast<unsigned char *>(s.rgb.data);
  together(handsFor(pieces), [&](const std::atomic_bool &stop) {
    cu(cudaSetDevice(budget.deviceIndex), "cudaSetDevice");
    Hand hand(budget);
    hand.start(s);
    for (size_t i; !stop && (i = next++) < pieces.size();) {
      const auto &piece = pieces[i];
      const size_t rows = size_t(piece.rows);
      pieces.write(i, hand.jpeg);
      const Job part{hand.jpeg.data(), hand.jpeg.size(), job.iw,
                     piece.above + piece.rows + piece.below, job.cancel, job.arg};
      parse(hand, part);
      hand.host.reserve(rows * row);
      auto *const place = picture + size_t(piece.top) * pitch;
      if (piece.above || piece.below) {
        // Decoded aside, so that a neighbour's rows are not written twice.
        hand.rgb.reserve(pitch * size_t(part.ih));
        auto *const aside = static_cast<unsigned char *>(hand.rgb.data);
        render(hand, part, aside, pitch);
        cu(cudaMemcpy2DAsync(place, pitch, aside + size_t(piece.above) * pitch,
                             pitch, row, rows, cudaMemcpyDeviceToDevice,
                             hand.stream),
           "cudaMemcpy2DAsync");
      } else
        render(hand, part, place, pitch);
      cu(cudaMemcpy2DAsync(hand.host.data, row, place, pitch, row, rows,
                           cudaMemcpyDeviceToHost, hand.stream),
         "cudaMemcpy2DAsync");
      cu(cudaEventRecord(hand.done, hand.stream), "cudaEventRecord");
      cu(cudaEventSynchronize(hand.done), "cudaEventSynchronize");
      std::memcpy(out + size_t(piece.top) * row, hand.host.data, rows * row);
    }
  });
}
// Runs `work` with a session of its own; returns the status.
template <typename Work>
int withSession(void *value, const Job &job, size_t need, bool photo,
                char *error, size_t cap, Work work) {
  auto &context = *static_cast<Context *>(value);
  try {
    Lease lease(context, need, job, photo);
    cu(cudaSetDevice(context.device), "cudaSetDevice");
    auto &slot = context.sessions[lease.index];
    try {
      if (!slot) {
        slot = std::make_unique<Session>(context.budget);
        slot->init(context.budget);
      }
      job.check();
      work(*slot);
      // A 100 Mpx photo took 1.4 GiB, and the next one may come in a minute.
      // Starting anew costs it 18 ms of about 300.
      if (photo)
        slot.reset();
      return 0;
    } catch (...) {
      slot.reset();
      throw;
    } // reset failed decoder only after draining its stream
  } catch (const Failure &e) {
    text(error, cap, e.what());
    return e.code;
  } catch (const std::exception &e) {
    text(error, cap, e.what());
    return 3;
  } catch (...) {
    text(error, cap, "nvJPEG: unexpected decode failure");
    return 3;
  }
}
int decode(void *value, const unsigned char *bytes, size_t length, int iw,
           int ih, unsigned char *out, int ow, int oh, int (*cancel)(void *),
           void *arg, char *error, size_t cap) {
  const Job job{bytes, length, iw, ih, cancel, arg};
  if (!value || !out || !job.sensible() || ow < 1 || oh < 1 || ow > 512 ||
      oh > 512 || ow > iw || oh > ih) {
    text(error, cap, "nvJPEG: invalid input bounds");
    return 2;
  }
  return withSession(
      value, job, memoryFor(iw, ih, ow, oh), false, error, cap,
      [&](Session &s) {
        parse(s, job);
        s.rgb.reserve(pitchFor(iw) * size_t(ih));
        const Reduction reduction(s, job, ow, oh);
        const size_t size = size_t(ow) * size_t(oh) * 3;
        s.hostResult.reserve(size);
        render(s, job);
        reduction.run(s);
        cu(cudaMemcpyAsync(s.hostResult.data, s.result.data, size,
                           cudaMemcpyDeviceToHost, s.stream),
           "cudaMemcpyAsync thumbnail");
        cu(cudaEventRecord(s.done, s.stream), "cudaEventRecord");
        cu(cudaEventSynchronize(s.done), "cudaEventSynchronize");
        job.check();
        std::memcpy(out, s.hostResult.data, size);
      });
}
int photo(void *value, const unsigned char *bytes, size_t length, int iw, int ih,
          unsigned char *out, unsigned char *reduced, int ow, int oh,
          int (*cancel)(void *), void *arg, char *error, size_t cap) {
  const Job job{bytes, length, iw, ih, cancel, arg};
  const bool both = ow != 0;
  if (!value || !out || !job.sensible() ||
      (both && (!reduced || ow < 1 || oh < 1 || ow > iw || oh > ih))) {
    text(error, cap, "nvJPEG: invalid input bounds");
    return 2;
  }
  const int rw = both ? ow : 0, rh = both ? oh : 0;
  std::unique_ptr<const JpegPieces> pieces;
  try {
    pieces =
        std::make_unique<JpegPieces>(bytes, length, iw, ih, piecesFor(iw, ih));
    // Few and large pieces take more memory than the photo in one go; what is
    // pinned for all hands together must stay small, too.
    if (handsFor(*pieces) < 2 ||
        size_t(iw) * size_t(pieces->tallest()) * 3 > 32 * MiB ||
        memoryFor(*pieces, iw, ih, rw, rh) >
            std::max(memoryFor(iw, ih, rw, rh), 128 * MiB))
      pieces.reset();
  } catch (const std::exception &e) {
    text(error, cap, e.what());
    return 3;
  }
  return withSession(
      value, job,
      pieces ? memoryFor(*pieces, iw, ih, rw, rh) : memoryFor(iw, ih, rw, rh),
      true, error, cap, [&](Session &s) {
        if (!pieces)
          parse(s, job);
        s.rgb.reserve(pitchFor(iw) * size_t(ih));
        std::unique_ptr<Reduction> reduction;
        if (both)
          reduction = std::make_unique<Reduction>(s, job, ow, oh);
        if (pieces)
          renderPieces(s, static_cast<Context *>(value)->budget, job, *pieces,
                       out);
        else
          render(s, job);
        if (reduction) {
          const size_t row = size_t(ow) * 3;
          reduction->run(s);
          download(s, job, s.result, row, row, oh, reduced);
        }
        if (!pieces)
          download(s, job, s.rgb, pitchFor(iw), size_t(iw) * 3, ih, out);
      });
}
const PrismNvjpegApi api{prismNvjpegAbi, &create, &destroy,
                         &decode,        &photo,  &trim};
} // namespace
extern "C" __attribute__((visibility("default"))) const PrismNvjpegApi *
prism_nvjpeg_api() {
  return &api;
}

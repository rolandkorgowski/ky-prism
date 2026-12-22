#pragma once
#include "gtkbase.h"
#include <QByteArray>
#include <QString>
#include <functional>
#include <memory>

// Plays one video file with GStreamer (playbin) and hands each decoded frame
// to the main thread as a GdkTexture. It uses neither GTK's media module nor
// GStreamer's OpenGL elements: on GTK 4.22 + GStreamer 1.28 that path left an
// OpenGL context thread behind for every file and crashed in GstPlay's thread
// while closing. Here the decoder (NVIDIA's NVDEC first, see applyDecoderRanks)
// keeps its frames on the GPU, where CUDA turns them into 8-bit NV12 and
// rotates them (phone videos) and scales them down to the picture's size on
// screen before one copy to system memory; without CUDA GStreamer's
// videoconvert, videoflip and videoscale do that on the processor. On GTK 4.20
// and newer GTK converts NV12 to RGB on the GPU while drawing.
//
// Threads: GStreamer's streaming threads only copy a frame into a small shared
// slot. Everything else, including every callback below, runs on the main
// thread. close() never waits: a closed pipeline is stopped and freed on one
// background thread, so a stuck decoder or audio device cannot freeze the
// window.
class VideoPlayer {
public:
  struct Options {
    bool rgb = false;         // BGRx frames even where GTK takes NV12 (tests)
    bool silentAudio = false; // no audio output at all (tests)
    // The file has fields (VideoSource::Info::interlaced). On the CUDA path
    // NVDEC then hands its frames over in system memory, where GStreamer's
    // deinterlacer works; it cannot read GPU memory and would pass them on
    // combed. The processor path deinterlaces whatever comes.
    bool interlaced = false;
  };
  VideoPlayer();
  ~VideoPlayer();
  VideoPlayer(const VideoPlayer &) = delete;
  VideoPlayer &operator=(const VideoPlayer &) = delete;

  // Built with GStreamer, gst_init worked and the needed elements exist. The
  // first call may take seconds (GStreamer scans its plug-ins after an
  // update): make it off the main thread. Thread-safe.
  static bool available();
  // Why available() is false, for the interface (Polish source text).
  static QString unavailableReason();
  // NVIDIA decoders before the software ones for every codec they cover, via
  // GST_PLUGIN_FEATURE_RANK; the user's own ranks stay last and win.
  // PRISM_VIDEO_GPU=0 leaves GStreamer's defaults. Call before available().
  static void applyDecoderRanks();
  // Waits up to `timeoutMs` until closed pipelines are stopped and freed.
  static bool drain(int timeoutMs);
  // Pipelines created and not yet freed (tests).
  static int livePipelines();
  // Closed pipelines still not stopped after 5 s (left behind; tests).
  static int stuckPipelines();
  // Seeks carried out so far. Requests that a newer one replaced do not count
  // (tests).
  static quint64 seeksDone();
  // Whether frames are converted and rotated with CUDA (NVIDIA) rather than
  // on the processor. Decided once; PRISM_VIDEO_GPU=0 turns it off.
  static bool cudaConversion();

  // Main thread. `frame` borrows the texture (ref it to keep it).
  std::function<void(GdkTexture *frame, qint64 positionUs)> frame;
  std::function<void()> prepared, ended, progress;
  std::function<void(const QString &)> failed;

  // False (and nothing opened) when available() is false or the file name
  // cannot become a URI. Playback starts paused; call play().
  bool open(const QString &path, const Options &options);
  bool open(const QString &path) { return open(path, Options()); }
  void close();
  bool isOpen() const;
  void play();
  void pause();
  bool playing() const; // play() requested and the end not reached
  bool isPrepared() const;
  bool isEnded() const;
  bool seekable() const;
  qint64 durationUs() const; // -1 while unknown
  qint64 positionUs() const; // -1 while unknown
  // exact: the frame at `us`; otherwise the nearest key frame (fast, for
  // dragging the slider).
  void seek(qint64 us, bool exact = true);
  void setMuted(bool muted);
  bool muted() const;
  // The picture's size on screen, in device pixels (0 × 0: no limit). Frames
  // are scaled down to fit it, keeping their proportions, before they leave
  // the GPU (or the conversion on the processor), so the frame copy and GTK's
  // upload handle only the pixels that are shown; never scaled up. May be
  // called often: a new size takes effect once it has held for 200 ms.
  void setViewSize(int width, int height);
  // Once prepared: the decoder and what reaches the conversion, e.g.
  // "nvh265dec → video/x-raw(memory:CUDAMemory), P010_10LE" (tests, status).
  QString pipelineInfo() const;

  struct Impl;

private:
  std::unique_ptr<Impl> d;
};

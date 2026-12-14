#pragma once
#include "gtkbase.h"
#include <QString>
#include <functional>
#include <memory>

// The video page: our own player (VideoPlayer: GStreamer decodes, frames are
// shown as textures in a GtkPicture) with a small control bar. It is created
// only when the first video is opened, so browsing photos never starts the
// media framework. A file reaches the player only after it passed the content
// check and a probe by ffprobe in a sandboxed child process; leaving the page
// closes the pipeline without waiting for it.
class VideoView {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  explicit VideoView(GtkWindow *window);
  ~VideoView();
  VideoView(const VideoView &) = delete;
  GtkWidget *widget() const;
  GtkWidget *focusWidget() const;

  // Interface text: errors and the playback state, and the rows for the
  // information panel (first row the file name).
  std::function<void(const QString &)> status, metadata;
  // The "Autoplay" box next to the volume button was ticked or cleared by
  // the user (the window saves it). It applies to the next opened video.
  std::function<void(bool)> autoplayChanged;

  void open(const QString &path);
  void stop();
  void togglePlay();
  void seekBy(double seconds);
  void toggleMute();
  // Off by default: an opened video waits on its first frame for Space or a
  // click on the picture. Setting it never calls autoplayChanged.
  void setAutoplay(bool enabled);
  bool autoplay() const;
  QString path() const;
  bool playing() const;
  bool loaded() const; // the player holds the file (after the checks)
  QString errorText() const;
};

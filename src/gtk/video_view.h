#pragma once
#include "gtkbase.h"
#include <QString>
#include <functional>
#include <memory>

// The video page: GTK's own player (GtkVideo, GStreamer underneath), created
// only when the first video is opened, so browsing photos never starts the
// media framework. A file reaches the player only after it passed the content
// check and a probe by ffprobe in a sandboxed child process; leaving the page
// tears the pipeline down.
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

  void open(const QString &path);
  void stop();
  void togglePlay();
  void seekBy(double seconds);
  void toggleMute();
  QString path() const;
  bool playing() const;
  bool loaded() const; // the player holds the file (after the checks)
  QString errorText() const;
};

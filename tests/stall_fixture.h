#pragma once
#include <condition_variable>
#include <mutex>
#include <vips/vips8>
// A disk that does not answer: while `stalls` is set, whoever reads a photo
// waits until the end of the test. Other readers go on.
struct Stall {
  std::mutex mutex;
  std::condition_variable changed;
  bool stalls = false, over = false;
  int waiting = 0;
  const guint signal = g_signal_lookup("read", VIPS_TYPE_SOURCE_CUSTOM);
  const gulong hook = g_signal_add_emission_hook(
      signal, 0,
      +[](GSignalInvocationHint *, guint, const GValue *, gpointer data) {
        auto *self = static_cast<Stall *>(data);
        std::unique_lock lock(self->mutex);
        if (self->stalls) {
          ++self->waiting;
          self->changed.wait(lock, [self] { return self->over; });
          --self->waiting;
          self->changed.notify_all();
        }
        return gboolean(TRUE);
      },
      this, nullptr);
  Stall() = default;
  Stall(const Stall &) = delete;
  ~Stall() {
    end();
    {
      std::unique_lock lock(mutex);
      changed.wait(lock, [this] { return !waiting; });
    }
    g_signal_remove_emission_hook(signal, hook);
  }
  // Returns how many wait.
  int set(bool value) {
    std::lock_guard lock(mutex);
    stalls = value;
    return waiting;
  }
  void end() {
    std::lock_guard lock(mutex);
    stalls = false;
    over = true;
    changed.notify_all();
  }
};

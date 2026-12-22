#pragma once
// Plain C++ without Qt: the NVIDIA module uses it as well.
#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>
// Runs work(stop) on `count` threads, the calling one among them, and waits
// for all of them. Fewer when the system gives no more: slower, not wrong.
// After an exception `stop` is set, and the first one is thrown again here.
template <typename Work> void together(int count, Work work) {
  std::atomic_bool stop{false};
  std::mutex mutex;
  std::exception_ptr first;
  auto guarded = [&] {
    try {
      work(static_cast<const std::atomic_bool &>(stop));
    } catch (...) {
      std::lock_guard lock(mutex);
      if (!first)
        first = std::current_exception();
      stop = true;
    }
  };
  std::vector<std::thread> helpers;
  helpers.reserve(size_t(std::max(1, count)));
  try {
    for (int i = 1; i < count; ++i)
      helpers.emplace_back(guarded);
  } catch (...) { // no thread or no memory for one; those begun are joined
  }
  guarded();
  for (auto &helper : helpers)
    helper.join();
  if (first)
    std::rethrow_exception(first);
}

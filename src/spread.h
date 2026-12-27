#pragma once
#include <QtGlobal>
#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>
// Calls `one` for 0 … count - 1, on several threads when asked to. The first
// exception ends the rest and is thrown here.
template <typename One> void spread(qsizetype count, int threads, const One &one) {
  if (threads < 2 || count < 2) {
    for (qsizetype i = 0; i < count; ++i)
      one(i);
    return;
  }
  std::atomic<qsizetype> next{0};
  std::exception_ptr problem;
  std::mutex guard;
  const auto work = [&] {
    try {
      for (qsizetype i = next++; i < count; i = next++)
        one(i);
    } catch (...) {
      const std::lock_guard lock(guard);
      if (!problem)
        problem = std::current_exception();
      next = count;
    }
  };
  std::vector<std::thread> crew;
  try {
    while (qsizetype(crew.size()) + 1 < std::min<qsizetype>(threads, count))
      crew.emplace_back(work);
  } catch (const std::system_error &) { // fewer will do
  }
  work();
  for (auto &thread : crew)
    thread.join();
  if (problem)
    std::rethrow_exception(problem);
}

#include "exit_deadline.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <system_error>
#include <thread>
bool armExitDeadline(int limitMs, int code, std::function<void()> lastly) {
  try {
    std::thread([limitMs, code, lastly = std::move(lastly)] {
      std::this_thread::sleep_for(std::chrono::milliseconds(limitMs));
      if (lastly)
        lastly();
      std::fflush(nullptr);
      std::_Exit(code);
    }).detach();
    return true;
  } catch (const std::system_error &) {
    return false;
  }
}

#pragma once
#include <functional>
// Closing the program joins its workers, and one of them may sit in a read
// that a stalled disk never finishes; nothing can interrupt it. When the
// process has not ended by itself after `limitMs`, `lastly` runs and the
// process ends with `code`. Cannot be called off: call it once the window is
// gone. Returns false when no thread could be started.
bool armExitDeadline(int limitMs, int code, std::function<void()> lastly = {});

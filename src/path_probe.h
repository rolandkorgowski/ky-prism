#pragma once
#include <QString>
#include <functional>
// Questions about a path from the interface thread. A stat() on a disk that
// stalled (a USB disk resetting, or unplugged) returns after minutes or never,
// and would freeze the window with it. The question runs on another thread
// and the caller waits a moment at most; normally the answer is there at once.
namespace PathProbe {
enum class Answer { No, Yes, Unknown }; // Unknown: the disk does not answer
Answer isFile(const QString &path, int waitMs = 150);
Answer isDir(const QString &path, int waitMs = 150);
// Something has this name: a file, a folder or a link, broken or not.
Answer isTaken(const QString &path, int waitMs = 150);
Answer ask(std::function<bool()> question, int waitMs);
} // namespace PathProbe

#include "system_memory.h"
#include <QFile>
#include <algorithm>
#include <cstdlib>
#ifdef __GLIBC__
#include <malloc.h>
#endif
namespace {
qint64 thresholdKiB(qint64 total) {
  return std::clamp<qint64>(total / 10, 512 * 1024, 2 * 1024 * 1024);
}
} // namespace
SystemMemory SystemMemory::parse(const QByteArray &meminfo) {
  SystemMemory result;
  for (const auto &line : meminfo.split('\n')) {
    const auto value = [&line](const char *name) -> qint64 {
      if (!line.startsWith(name))
        return -1;
      bool ok = false;
      const qint64 n =
          line.mid(qsizetype(qstrlen(name))).trimmed().split(' ').first().toLongLong(&ok);
      return ok ? n : -1;
    };
    if (const auto n = value("MemTotal:"); n > 0)
      result.totalKiB = n;
    else if (const auto left = value("MemAvailable:"); left >= 0)
      result.availableKiB = left;
  }
  return result;
}
SystemMemory SystemMemory::now() {
#ifdef __linux__
  QFile file(qEnvironmentVariable("PRISM_MEMINFO", "/proc/meminfo"));
  if (file.open(QIODevice::ReadOnly))
    return parse(file.readAll());
#endif
  return {};
}
bool SystemMemory::low() const {
  return totalKiB > 0 && availableKiB >= 0 &&
         availableKiB < thresholdKiB(totalKiB);
}
bool SystemMemory::recovered() const {
  return totalKiB <= 0 || availableKiB < 0 ||
         availableKiB > thresholdKiB(totalKiB) * 3 / 2;
}
qint64 SystemMemory::cacheKiB(qint64 held, qint64 usual) const {
  constexpr qint64 GiB = 1024 * 1024;
  // The kernel and an integrated GPU take their part of 16 GB first.
  if (totalKiB < 13 * GiB || availableKiB < 0)
    return usual;
  const qint64 most = std::max(usual, std::min(totalKiB / 4, 16 * GiB));
  return std::clamp(held + availableKiB - totalKiB / 5, usual, most);
}
void SystemMemory::giveBack() {
#ifdef __GLIBC__
  malloc_trim(0);
#endif
}

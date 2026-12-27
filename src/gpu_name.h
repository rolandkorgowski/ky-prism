#pragma once
#include <QString>
// Which graphics draws the photo, told from the driver's own names
// (GL_VENDOR • GL_RENDERER). Mesa, the driver of AMD and Intel, writes the
// maker into either of them, and its processor-only fallback is llvmpipe.
namespace GpuName {
enum class Kind { Nvidia, Amd, Intel, Software, Other };
inline Kind kind(const QString &gpu) {
  const auto has = [&](const char *name) {
    return gpu.contains(QLatin1String(name), Qt::CaseInsensitive);
  };
  if (has("llvmpipe") || has("softpipe") || has("swrast") || has("SwiftShader") ||
      gpu == QLatin1String("CPU"))
    return Kind::Software;
  if (has("NVIDIA"))
    return Kind::Nvidia;
  if (has("AMD") || has("Radeon") || has("ATI Tech"))
    return Kind::Amd;
  if (has("Intel"))
    return Kind::Intel;
  return Kind::Other;
}
// How many bytes of textures the photo may keep. A card of NVIDIA has memory
// of its own. Graphics in the processor (AMD, Intel) takes it from the RAM:
// at most a sixteenth of it. ramKiB: 0 when unknown.
inline quint64 textureLimit(Kind kind, qint64 ramKiB) {
  constexpr quint64 most = 768ULL * 1024 * 1024, least = 256ULL * 1024 * 1024;
  if (kind == Kind::Nvidia || ramKiB <= 0)
    return most;
  return qBound(least, quint64(ramKiB) * 1024 / 16, most);
}
} // namespace GpuName

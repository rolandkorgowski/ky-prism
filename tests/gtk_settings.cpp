// Interface-opacity preference: parsing, defaults and atomic persistence.
#include "settings.h"
#include "gpu_name.h"
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <iostream>
#include <stdexcept>
#include <utility>
static void check(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
int main() {
  try {
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary directory");
    const QString file = tmp.path() + "/nested/ky-prism/appearance.json";
    using namespace PrismSettings;
    check(storedOpacity({}, file) == -1, "missing file must not invent a value");
    check(storedOpacity("80", file) == 80, "environment override");
    check(storedOpacity("101", file) == -1 && storedOpacity("-1", file) == -1 &&
              storedOpacity("abc", file) == -1,
          "invalid environment values are ignored");
    check(defaultOpacity(false) > defaultOpacity(true),
          "without compositor blur the default must be more opaque");
    check(defaultOpacity(false) >= 90 && defaultOpacity(true) == 69,
          "defaults: readable without blur, unchanged 0.12 material with blur");
    check(minimumSliderOpacity >= 20 && minimumSliderOpacity < 60,
          "slider keeps the interface usable");
    check(saveOpacity(file, 73), "save creates the directory");
    check(storedOpacity({}, file) == 73, "saved value is read back");
    check(storedOpacity("55", file) == 55, "environment wins over the file");
    check(!saveOpacity(file, 101) && !saveOpacity(file, -5),
          "out-of-range values are rejected");
    check(storedOpacity({}, file) == 73, "rejected save left the file intact");
    // Unrelated keys written by another version survive.
    {
      QFile f(file);
      check(f.open(QIODevice::WriteOnly), "rewrite fixture");
      f.write("{\"ui_opacity_percent\":40,\"future_key\":\"kept\"}\n");
    }
    check(saveOpacity(file, 100), "save over existing file");
    {
      QFile f(file);
      check(f.open(QIODevice::ReadOnly), "read back");
      const auto root = QJsonDocument::fromJson(f.readAll()).object();
      check(root.value("ui_opacity_percent").toInt() == 100, "value updated");
      check(root.value("future_key").toString() == "kept",
            "unrelated key preserved");
      check(root.value("ui_opacity_percent").isDouble(),
            "stored as an integer number, as the installer validates");
    }
    // Smooth magnification: off unless saved; saving keeps the opacity.
    check(!storedSmoothZoom(file), "sharp pixels by default");
    check(saveSmoothZoom(file, true) && storedSmoothZoom(file), "smoothing saved");
    check(storedOpacity({}, file) == 100, "opacity kept next to smoothing");
    check(saveSmoothZoom(file, false) && !storedSmoothZoom(file), "smoothing off again");
    // Video preview: on unless saved off; the other keys stay.
    check(storedVideoPreview(file), "video preview on by default");
    check(storedVideoPreview(tmp.path() + "/missing.json"),
          "video preview on without a settings file");
    check(saveVideoPreview(file, false) && !storedVideoPreview(file),
          "video preview off saved");
    check(storedOpacity({}, file) == 100 && !storedSmoothZoom(file),
          "opacity and smoothing kept next to the video switch");
    check(saveVideoPreview(file, true) && storedVideoPreview(file),
          "video preview on again");
    // Video autoplay: off unless saved on; the other keys stay.
    check(!storedVideoAutoplay(file), "video autoplay off by default");
    check(!storedVideoAutoplay(tmp.path() + "/missing.json"),
          "video autoplay off without a settings file");
    check(saveVideoAutoplay(file, true) && storedVideoAutoplay(file),
          "video autoplay on saved");
    check(storedOpacity({}, file) == 100 && !storedSmoothZoom(file) &&
              storedVideoPreview(file),
          "the other keys kept next to autoplay");
    check(saveVideoAutoplay(file, false) && !storedVideoAutoplay(file),
          "video autoplay off again");
    // A symbolic link in place of the file is never followed.
    const QString target = tmp.path() + "/elsewhere.json", link = tmp.path() + "/link/appearance.json";
    check(QDir().mkpath(tmp.path() + "/link"), "link directory");
    {
      QFile f(target);
      check(f.open(QIODevice::WriteOnly), "link target");
      f.write("{}");
    }
    check(QFile::link(target, link), "create symlink");
    check(!saveOpacity(link, 50), "symlink is refused");
    check(!saveSmoothZoom(link, true), "symlink is refused for smoothing too");
    check(!saveVideoPreview(link, false), "symlink is refused for videos too");
    check(!saveVideoAutoplay(link, true), "symlink is refused for autoplay too");
    {
      QFile f(target);
      check(f.open(QIODevice::ReadOnly) && f.readAll() == "{}",
            "symlink target untouched");
    }
    check(alphaFor(100) == 1.0 && alphaFor(0) == 0.0 && alphaFor(50) == 0.5 &&
              alphaFor(250) == 1.0,
          "alpha mapping");
    {
      // Names as the drivers of these makers write them.
      using GpuName::Kind;
      const std::pair<const char *, Kind> names[] = {
          {"NVIDIA Corporation • NVIDIA GeForce RTX 4070/PCIe/SSE2", Kind::Nvidia},
          {"AMD • AMD Radeon RX 6600 (radeonsi, navi23, LLVM 19.1.1, DRM 3.61)", Kind::Amd},
          {"AMD • AMD Radeon Graphics (radeonsi, renoir, LLVM 19.1.1)", Kind::Amd},
          {"X.Org • AMD RAVEN (DRM 3.42.0, LLVM 12.0.0)", Kind::Amd},
          {"Intel • Mesa Intel(R) UHD Graphics 770 (ADL-S GT1)", Kind::Intel},
          {"Intel • Mesa Intel(R) Arc(tm) A770 Graphics (DG2)", Kind::Intel},
          {"Mesa • llvmpipe (LLVM 22.1.2, 256 bits)", Kind::Software},
          {"CPU", Kind::Software},
          {"Mesa • virgl (AMD Radeon Graphics)", Kind::Amd},
          {"Broadcom • V3D 7.1.7.0", Kind::Other}};
      for (const auto &[name, kind] : names)
        check(GpuName::kind(QString::fromUtf8(name)) == kind, name);
      const quint64 mib = 1024 * 1024;
      const qint64 gib = 1024 * 1024; // in KiB
      check(GpuName::textureLimit(Kind::Nvidia, 4 * gib) == 768 * mib &&
                GpuName::textureLimit(Kind::Amd, 0) == 768 * mib &&
                GpuName::textureLimit(Kind::Amd, 64 * gib) == 768 * mib &&
                GpuName::textureLimit(Kind::Intel, 8 * gib) == 512 * mib &&
                GpuName::textureLimit(Kind::Intel, 2 * gib) == 256 * mib,
            "textures in shared memory");
    }
    std::cout << "gtk settings: ok\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "gtk settings: " << e.what() << '\n';
    return 1;
  }
}

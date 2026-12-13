#pragma once
#include <QString>
#include <atomic>
#include <cstring>
#include <memory>
#include <vips/vips8>

// HEIC, HEIF and AVIF. libheif turns the pixels upright itself, so the EXIF
// orientation those files still carry must not be applied a second time.
inline bool heifLoader(const char *loader) {
  return loader && std::strstr(loader, "LoadHeif");
}
// Raster formats the viewer decodes with libvips (RAW goes through LibRaw).
// A loader not named here is refused even when libvips has it.
inline bool supportedLoader(const char *loader) {
  return loader &&
         (std::strstr(loader, "LoadJpeg") || std::strstr(loader, "LoadTiff") ||
          std::strstr(loader, "LoadPng") || std::strstr(loader, "LoadWebp") ||
          heifLoader(loader));
}
// Why a photo cannot be decoded. HEIC/AVIF and WebP are optional in libvips,
// so a file of that kind names the library when this libvips lacks it.
inline QString unsupportedFormat(const QString &suffix, const char *loader) {
  const QString ext = suffix.toLower();
  auto lacks = [loader](const char *operation) {
    return !loader && !vips_type_find("VipsOperation", operation);
  };
  if (lacks("heifload") &&
      (ext == "heic" || ext == "heif" || ext == "hif" || ext == "avif"))
    return "Biblioteka libvips w tym systemie nie obsługuje HEIC ani AVIF "
           "(brak libheif).";
  if (lacks("webpload") && ext == "webp")
    return "Biblioteka libvips w tym systemie nie obsługuje WebP (brak "
           "libwebp).";
  return "Obsługiwane: JPEG, TIFF, PNG, WebP, HEIC, AVIF i RAW z LibRaw.";
}
// libheif reads the header without a codec; a missing decoder plugin (HEVC:
// libde265, AV1: dav1d or aom) only shows when the pixels are read.
inline bool heifDecoderMissing(const char *error) {
  return error && (std::strstr(error, "No decoding plugin") ||
                   std::strstr(error, "Unsupported codec"));
}
inline QString heifDecoderMissingText() {
  return "Brak dekodera w libheif: HEIC wymaga wtyczki libde265, AVIF – dav1d "
         "lub aom (Ubuntu/Debian: pakiet libheif-plugin-libde265).";
}
// Read-only TIFF view. Ignore oversized private Photoshop editing layers while
// preserving the flattened pixels, ICC, EXIF and all original file offsets.
// This keeps libtiff's normal allocation limits enabled.
class RasterSource {
  VipsSource *value = nullptr;

public:
  bool renderedTiff = false, rgbPreview = false, skippedLayers = false;
  explicit RasterSource(const QString &path,
                        const std::shared_ptr<std::atomic_bool> &cancel = {});
  ~RasterSource();
  RasterSource(const RasterSource &) = delete;
  RasterSource &operator=(const RasterSource &) = delete;
  VipsSource *get() const { return value; }
};

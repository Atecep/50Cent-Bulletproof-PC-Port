#pragma once
// Cross-platform PNG decoding (app/splash.cpp and runtime callers).
// Linux decodes with zlib's inflate; Windows decodes through WIC.

#include <cstdint>
#include <filesystem>
#include <vector>

namespace app {

// Decodes the PNG at `path` to straight (non-premultiplied) RGBA8.
// Linux supported subset: bit depth 8, colour types 0 (greyscale), 2 (RGB),
// 3 (palette, with tRNS), 4 (greyscale+alpha) and 6 (RGBA), all five filters,
// non-interlaced only. Windows uses WIC restricted to the PNG container.
// On failure, logs a warning, clears `rgba`, zeroes `width`/`height`, and
// returns false.
bool DecodePng(const std::filesystem::path& path, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height);

#if defined(_WIN32)
// Decodes a splash image (.bmp or .png) via WIC to premultiplied BGRA8 for
// UpdateLayeredWindow. Clears `pbgra` and zeroes `width`/`height` on failure.
bool DecodeWicPbgra(const std::filesystem::path& path, std::vector<uint32_t>& pbgra, uint32_t& width, uint32_t& height);
#endif

}  // namespace app

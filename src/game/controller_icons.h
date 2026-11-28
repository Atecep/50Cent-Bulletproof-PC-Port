#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace app { struct IndexedTextureOverlay; }

namespace controller_icons {

constexpr int kWidth = 512;
constexpr int kHeight = 64;

struct Rect { int x, y, width; };

// Registered source rectangles from mapping.json. Every cell is 32 px high.
constexpr std::array<Rect, 16> kRects{{
    {160, 32, 32}, {128, 32, 32}, {160, 0, 32}, {128, 0, 32},
    {384, 32, 64}, {320, 0, 64}, {192, 0, 64}, {192, 32, 64},
    {256, 0, 64}, {256, 32, 64}, {32, 0, 32}, {32, 32, 32},
    {0, 0, 32}, {0, 32, 32}, {320, 32, 64}, {384, 0, 64},
}};

inline void Apply(uint8_t* bgra, uint32_t pitch, const uint8_t* overlay) {
    for (const auto& rect : kRects)
        for (int y = rect.y; y < rect.y + 32; ++y)
            std::memcpy(bgra + y * pitch + rect.x * 4,
                        overlay + (y * kWidth + rect.x) * 4, rect.width * 4);
}

void Load();
bool Available();
bool ShowingPlayStation();
extern const app::IndexedTextureOverlay kOverlay;

}  // namespace controller_icons

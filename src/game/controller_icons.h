#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <span>
#include <vector>

namespace app { struct IndexedTextureOverlay; struct ButtonPrompt; }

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

inline void Apply(uint8_t* bgra, uint32_t pitch, const uint8_t* overlay, int scale = 1) {
    for (const auto& rect : kRects) {
        const int x = rect.x * scale;
        for (int y = rect.y * scale; y < (rect.y + 32) * scale; ++y)
            std::memcpy(bgra + y * pitch + x * 4,
                        overlay + (y * kWidth * scale + x) * 4, rect.width * scale * 4);
    }
}

void Load();
void InitKeyboardAtlas(void* window);
bool ShowingKeyboard();
bool ShowingCustomOverlay();
bool QueueKeyboardIcon(std::string_view binding, float x, float y, float width, float height);
std::vector<app::ButtonPrompt> TakeKeyboardIcons();
void DrawKeyboardIcons(std::span<const app::ButtonPrompt> prompts);
bool Available();
bool ShowingPlayStation();
extern const app::IndexedTextureOverlay kOverlay;

}  // namespace controller_icons

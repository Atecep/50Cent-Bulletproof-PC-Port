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

// Only the fingerprinted buttons_Xbox overlay reaches this shader. Use
// the projected atlas footprint, since HUD matrices may already compensate
// for widescreen and wrapped glyphs use a different transform altogether.
inline constexpr char ProjectedIcon[] = R"hlsl(
{
    float2 pos = tc0.xy * texsize[0].xy;
    float2 u = ddx(pos) / ext.x, v = ddy(pos);
    float2 rate = float2(abs(u.x), abs(v.y));
    bool aligned = abs(u.y) + abs(v.x) < 0.001 && min(rate.x, rate.y) > 0;
    if (aligned && pos.x >= 0 && pos.x < 448 && pos.y >= 0 && pos.y < 64 &&
        (pos.x < 64 || pos.x >= 128)) {
        // Preserve the cell's aspect, including 64x32 cells with a
        // centered keyboard tile. Shrink within its original allocation.
        float2 size = float2(pos.x >= 192 ? 64 : 32, 32);
        float2 center = (floor(pos / size) + 0.5) * size;
        float2 offset = (pos - center) * (max(rate.x,rate.y) / rate);
        if (pos.x < 64) {
            // The first two columns are L/R and U/D respectively.
            // A reversed axis changes direction. Sample the dedicated
            // upright counterpart instead of inverting the replacement.
            bool reverse = pos.x < 32 ? u.x < 0 : v.y < 0;
            if (reverse) center.y = 64 - center.y;
            offset *= sign(float2(u.x, v.y));
        }
        // Keep bilinear taps inside the original cell at 4x resolution.
        float2 limit = size * 0.5 - 0.125;
        float2 uv = (center + clamp(offset, -limit, limit)) / texsize[0].xy;
        t0 = all(abs(offset) < size * 0.5) ? tex0.SampleLevel(smp0, uv, 0) : float4(0,0,0,0);
    }
}
)hlsl";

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

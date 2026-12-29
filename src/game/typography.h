#pragma once

// Contour reconstruction adapted from the sibling PC ports (MIT, see LICENSE).
// Copyright (c) 2026 Crimson-Sea-PC-Port contributors
// Copyright (c) 2026 Headhunter-Redemption-PC-Port contributors

#include <cstdint>
#include <cstring>

namespace typography {

// The texture manager (001145D0) binds the XTF's embedded texture at +48.
// Push-buffer copies change the texture handle. Identify the backing XTF
// on every bind so eviction or address reuse cannot turn a sprite into text.
inline constexpr uint32_t IndexOffset = 0x480;
inline bool FontAtlas(const uint8_t* xtf, uint32_t width, uint32_t height) {
    if (std::memcmp(xtf, "XTF_0000", 8)) return false;
    const auto word = [xtf](unsigned offset) {
        uint32_t value;
        std::memcpy(&value, xtf + offset, sizeof(value));
        return value;
    };
    if (word(0x40) != IndexOffset || word(0x44) != 0x80 || word(0x30) != (width | (height << 16)))
        return false;
    const auto* name = xtf + 8;
    if (width == 256 && height == 128)
        return !std::memcmp(name, "menu_small", sizeof("menu_small")) ||
               !std::memcmp(name, "subwayfont", sizeof("subwayfont")) ||
               !std::memcmp(name, "hudfont", sizeof("hudfont"));
    return width == 128 && height == 256 && !std::memcmp(name, "pressStart", sizeof("pressStart"));
}

// As in Crimson Sea and Headhunter, reconstruct the half-coverage contour
// from Catmull-Rom samples. Bulletproof's masks have white RGB, including
// transparent pixels. Only alpha needs reconstruction, even for shadows.
inline constexpr char Coverage[] = R"hlsl(
{
    float2 pos = tc0.xy * texsize[0].xy - 0.5;
    float2 du = ddx(pos), dv = ddy(pos);
    float footprint = max(length(du), length(dv));
    if (footprint < 1.0) {
        float2 f = frac(pos), g = 1 - f;
        float2 a = -0.5 * f * g * g, b = -0.5 * g * f * f;
        float2 da = g * (1.5 * f - 0.5), db = f * (1.5 * f - 1);
        float4 wx = float4(a.x, g.x-2*a.x+b.x, f.x-2*b.x+a.x, b.x);
        float4 wy = float4(a.y, g.y-2*a.y+b.y, f.y-2*b.y+a.y, b.y);
        float4 dx = float4(da.x, -1-2*da.x+db.x, 1-2*db.x+da.x, db.x);
        float4 dy = float4(da.y, -1-2*da.y+db.y, 1-2*db.y+da.y, db.y);
        int2 start = int2(floor(pos)) - 1;
        float low = 1, high = 0, field = 0;
        float2 slope = 0;
        [unroll] for (int j = 0; j < 4; ++j) {
            [unroll] for (int k = 0; k < 4; ++k) {
                int2 p = clamp(start + int2(k,j), int2(0,0), int2(texsize[0].xy)-1);
                float ink = tex0.Load(int3(p,0)).a;
                field += ink * wx[k] * wy[j];
                slope += ink * float2(dx[k]*wy[j], wx[k]*dy[j]);
                if (k >= 1 && k <= 2 && j >= 1 && j <= 2) {
                    low = min(low, ink);
                    high = max(high, ink);
                }
            }
        }
        float alpha = clamp(field, low, high);
        float widthPx = length(float2(dot(slope,du), dot(slope,dv)));
        float edge = saturate(0.5 + (alpha-0.5) / max(widthPx, 0.0001));
        float strength = 0.88 * smoothstep(0.22,0.64,length(slope));
        float zoom = 1 - smoothstep(0.35,1.0,footprint);
        t0.a = lerp(t0.a, lerp(alpha, clamp(edge,low,high), strength), zoom);
    }
}
)hlsl";

} // namespace typography

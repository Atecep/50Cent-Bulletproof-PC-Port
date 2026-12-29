#pragma once
// Derived from XboxXBERecomp (MIT, Copyright (c) 2026 TGP482), commits 012e8a5 / 9fe39bb.
// Machado 2009 simulation at full severity + Fidaner daltonize shift.
#include <algorithm>
#include <cstdint>

namespace gpu {

inline constexpr float kColourBlindSimulate[3][9] = {
    {0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f},
    {0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f},
    {1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f, 0.004733f, 0.691367f, 0.303900f},
};
inline constexpr float kColourBlindShift[3][9] = {
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {1, 0, 0.7f, 0, 1, 0.7f, 0, 0, 0},
};

// Mode: 0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia.
// Computes identity + shift * (identity - simulate); returns false when mode == 0.
inline bool ColourBlindMatrix(uint32_t mode, float m[9]) {
    mode = std::min(mode, 3u);
    if (!mode) return false;
    const float* sim = kColourBlindSimulate[mode - 1];
    const float* shift = kColourBlindShift[mode - 1];
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float lost = 0;
            for (int k = 0; k < 3; k++) lost += shift[r * 3 + k] * (float(k == c) - sim[k * 3 + c]);
            m[r * 3 + c] = float(r == c) + lost;
        }
    }
    return true;
}

// Packs a 3x3 row-major matrix as three float4 rows (w = 1) for constant buffers.
inline void PackColourRows(const float m[9], float rows[12]) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) rows[r * 4 + c] = m[r * 3 + c];
        rows[r * 4 + 3] = 1.0f;
    }
}

}  // namespace gpu

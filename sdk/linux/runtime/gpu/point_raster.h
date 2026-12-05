#pragma once

#include "gpu/state.h"
#include <bit>
#include <cmath>

namespace gpu {

enum class PointShader { None, Plain, Sprite };

// Raw register writes need a presence bit because zero is a valid value.
inline constexpr uint32_t kPointRegisterWritten = 0x80000000;

struct PointRasterState {
    float size;
    bool shaderOutput;
    bool sprite;
    bool supported;
};

inline PointRasterState PointRaster(const State& state, bool programmable) {
    const auto raw = [&](uint32_t method) { return state.simple[method >> 2]; };
    const auto flag = [&](uint32_t method, uint32_t rs) {
        const uint32_t v = raw(method);
        return v & kPointRegisterWritten ? (v & 1) != 0 : state.rs[rs] == 1;
    };
    const uint32_t size = raw(kMPointSize);
    PointRasterState point{
        size & kPointRegisterWritten ? float(size & 0x1FF) / 8 : std::bit_cast<float>(state.rs[kRsPointSize]),
        false, flag(kMPointSprite, kRsPointSpriteEnable), true
    };
    if (!std::isfinite(point.size)) point.size = 1;
    if (!flag(kMPointParams, kRsPointScaleEnable)) return point;
    if (programmable) {
        point.shaderOutput = true;
    } else if ((raw(kMPointParams) & kPointRegisterWritten) &&
               raw(kMPointScaleA) == std::bit_cast<uint32_t>(1.0f) &&
               raw(kMPointScaleB) == 0 && raw(kMPointScaleC) == 0 && raw(kMPointBias) == 0) {
        const float minimum = std::bit_cast<float>(raw(kMPointMin));
        const float maximum = minimum + std::bit_cast<float>(raw(kMPointRange));
        if (std::isfinite(maximum) && minimum >= 0 && maximum >= minimum) point.size = maximum;
        else point.supported = false;
    } else {
        point.supported = false;
    }
    return point;
}

}  // namespace gpu

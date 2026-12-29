#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <utility>
#include <vector>

namespace dsound::spatial {

// CTRL3D permits Use3DVoiceData, but only XACT requests precomputed
// gains at creation. Ordinary 3D mix-ins need the listener calculation.
struct VoiceMode {
    bool is3d, has_data, use_data;

    explicit constexpr VoiceMode(uint32_t flags = 0)
        : is3d(flags & 0x10u), has_data(is3d || (flags & 0x400000u)), use_data(flags & 0x400000u) {}

    constexpr bool UsesSpatialMix() const { return is3d && !use_data; }
};

// Levels already folds speaker and crosstalk slots into the front pair.
// A software-spatialized voice must never send its dry mono signal around
// that calculation, even to an effect that can return to the speakers.
constexpr bool SendRawBin(uint32_t bin, bool spatialized, bool surround) {
    return !spatialized && bin >= (surround ? 2u : 10u);
}

// The mixer and HLE share the device lock. An immediate write also replaces
// that field in a pending snapshot without publishing other deferred fields.
template<class State>
struct Settings {
    State current{};
    std::optional<State> pending;

    template<class Edit>
    uint32_t Update(uint32_t apply, Edit edit) {
        if (apply > 1) return 0x80070057u;
        if (apply == 1 && !pending) pending = current;
        if (!apply) edit(current);
        if (pending) edit(*pending);
        return 0;
    }

    void Commit() {
        if (pending) {
            current = std::move(*pending);
            pending.reset();
        }
    }
};

struct Vec {
    float x = 0, y = 0, z = 0;
    Vec operator-(Vec b) const { return {x - b.x, y - b.y, z - b.z}; }
    float Dot(Vec b) const { return x * b.x + y * b.y + z * b.z; }
    float Length() const { return std::sqrt(Dot(*this)); }
};

struct Parameters {
    Vec position, velocity;
    float distance = 1, rolloff = 1, doppler = 1;
};

struct Listener : Parameters {
    Vec front{0, 0, 1}, top{0, 1, 0};
};

struct Source : Parameters {
    Vec cone{0, 0, 1};
    uint32_t inside = 360, outside = 360;
    int32_t outside_mb = 0;
    float minimum = 1, maximum = 1e9f;
    uint32_t mode = 0;
    std::vector<float> curve;
};

struct Mix {
    float left = 1, right = 1, pitch = 1;
};

inline float Attenuation(const Source& s, float distance, float rolloff) {
    if (!(distance > s.minimum) || !(s.maximum > s.minimum)) return 1;
    const float d = std::min(distance, s.maximum);
    if (s.curve.empty()) {
        if (!(rolloff > 0) || !(s.minimum > 0)) return 1;
        return s.minimum / (s.minimum + rolloff * (d - s.minimum));
    }
    // Equally spaced guest gains with an implicit unity point at minimum.
    const float index = (d - s.minimum) / (s.maximum - s.minimum) * s.curve.size();
    if (index >= s.curve.size()) return s.curve.back();
    const auto i = static_cast<size_t>(index);
    return std::lerp(i ? s.curve[i - 1] : 1.f, s.curve[i], index - i);
}

inline float ConeGain(const Source& s, Vec delta, float distance) {
    if (!s.outside_mb || s.inside >= 360) return 1;
    const float length = s.cone.Length();
    if (!(length > 0)) return 1;
    // The cone points from source to listener. Guest angles are full widths.
    const float cosine = std::clamp(-delta.Dot(s.cone) / (distance * length), -1.f, 1.f);
    const float angle = std::acos(cosine) * (360.f / std::numbers::pi_v<float>);
    if (angle <= s.inside) return 1;
    const float fraction = angle >= s.outside ? 1.f : (angle - s.inside) / (s.outside - s.inside);
    const float mb = fraction * s.outside_mb;
    return mb <= -10000 ? 0.f : std::pow(10.f, mb / 2000.f);
}

inline Mix Calculate(const Listener& l, const Source& s) {
    if (s.mode == 2) return {};
    const bool relative = s.mode == 1;
    const Vec delta = relative ? s.position : s.position - l.position;
    const float distance = delta.Length();
    if (!(distance > 0) || !std::isfinite(distance)) return {};

    const Vec u = l.top, f = l.front;
    const Vec right{u.y*f.z - u.z*f.y, u.z*f.x - u.x*f.z, u.x*f.y - u.y*f.x};
    const float length = right.Length();
    const float side = relative ? delta.x : length > 0 ? delta.Dot(right) / length : 0.f;
    const float pan = std::clamp(side / distance, -1.f, 1.f);
    const float gain = Attenuation(s, distance, l.rolloff * s.rolloff) * ConeGain(s, delta, distance);

    // Distance factors convert guest velocity to m/s. Distances and the
    // attenuation limits already share the same guest units.
    constexpr float speed = 343.f;
    const float scale = l.distance * s.distance * l.doppler * s.doppler;
    const float listener = relative ? 0.f : l.velocity.Dot(delta) / distance * scale;
    const float source = s.velocity.Dot(delta) / distance * scale;
    const float pitch = listener > -speed && source > -speed ? (speed + listener) / (speed + source) : 1.f;
    return {gain * std::min(1.f, 1.f - pan), gain * std::min(1.f, 1.f + pan), pitch};
}

}  // namespace dsound::spatial

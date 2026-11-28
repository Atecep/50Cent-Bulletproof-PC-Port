#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>

namespace controller_camera {

// The guest yaw uses a time-based fine turn and a fixed per-frame cap for
// larger movements. Keep the steady horizontal response at the PC default.
constexpr float kReferenceHz = 60.0f;
constexpr float kFineTurnLimit = 0.25f;
constexpr float kMaxRegularPitchInput = 0.999f;
constexpr float kDefaultYawCap = 0.065f;

inline float PitchInput(float stick) {
    // Stay below the guest's separate full-deflection pitch acceleration.
    return std::clamp(stick, -kMaxRegularPitchInput, kMaxRegularPitchInput);
}

inline float PitchGain(float stick) {
    const float magnitude = std::abs(stick);
    if (magnitude == 0.0f) return 1.0f;
    constexpr float radiansPerDegree = std::numbers::pi_v<float> / 180.0f;
    const float yawRate = magnitude <= kFineTurnLimit ? 30.0f * radiansPerDegree
                                                     : kDefaultYawCap * kReferenceHz;
    // Within the regular pitch branch the guest applies the stick twice.
    const float pitchInput = std::abs(PitchInput(stick));
    return (yawRate * magnitude) / (42.0f * radiansPerDegree * pitchInput * pitchInput);
}

inline float YawCapCorrection(float stick, float guestStep, float cap, float elapsed) {
    if (std::abs(stick) <= kFineTurnLimit || stick * guestStep <= 0.0f || cap <= 0.0f || elapsed <= 0.0f) {
        return 0.0f;
    }
    const float limitedStep = std::abs(stick) * cap;
    // Only correct the fixed cap. The guest's acceleration, target-dependent
    // yaw adjustments and the separately added scripted offset stay in place.
    if (std::abs(std::abs(guestStep) - limitedStep) > limitedStep * 0.001f) return 0.0f;
    return guestStep * (elapsed * kReferenceHz - 1.0f);
}

}  // namespace controller_camera

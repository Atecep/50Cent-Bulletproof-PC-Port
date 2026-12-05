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
constexpr float kFineYawRate = 30.0f * std::numbers::pi_v<float> / 180.0f;
constexpr float kFastYawRate = kDefaultYawCap * kReferenceHz;

struct RightStick {
    float x = 0, y = 0, radius = 0;
};

inline RightStick RadialRightStick(float x, float y) {
    constexpr float deadzone = 0.30f;
    const float length = std::hypot(x, y);
    if (length <= deadzone) return {};
    const float radius = (std::min(length, 1.0f) - deadzone) / (1.0f - deadzone);
    const float gain = radius / length;
    return {x * gain, y * gain, radius};
}

inline float TurnGain(float radius) {
    // Interpolate the gain by deflection, with no history or temporal filtering.
    const float t = std::clamp((radius - kFineTurnLimit) / 0.25f, 0.0f, 1.0f);
    return std::lerp(kFineYawRate, kFastYawRate, t * t * (3.f - 2.f * t));
}

inline float YawStep(float stick, float radius, float sensitivity, float elapsed) {
    return stick * TurnGain(radius) * sensitivity * elapsed;
}

inline float PitchInput(float stick) {
    // Stay below the guest's separate full-deflection pitch acceleration.
    return std::clamp(stick, -kMaxRegularPitchInput, kMaxRegularPitchInput);
}

inline float PitchGain(float stick, float radius) {
    const float magnitude = std::abs(stick);
    if (magnitude == 0.0f) return 1.0f;
    constexpr float radiansPerDegree = std::numbers::pi_v<float> / 180.0f;
    // Within the regular pitch branch the guest applies the stick twice.
    const float pitchInput = std::abs(PitchInput(stick));
    return (TurnGain(radius) * magnitude) / (42.0f * radiansPerDegree * pitchInput * pitchInput);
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

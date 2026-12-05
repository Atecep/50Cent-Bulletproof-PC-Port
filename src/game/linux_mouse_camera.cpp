#if defined(__linux__) || defined(XBE_VK_TARGET)
#include "controller_camera.h"
#include "core/desktop_input.h"
#include "core/input.h"
#include "core/log.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

X86_EXTERN_FUNC(__imp__sub_0011F1F0);
X86_EXTERN_FUNC(__imp__sub_00017890);
X86_EXTERN_FUNC(__imp__sub_00094000);
X86_EXTERN_FUNC(__imp__sub_00090DF0);

namespace {

struct CameraInputFrame;
thread_local CameraInputFrame* cameraInput = nullptr;

struct CameraInputFrame {
    CameraInputFrame* previous = cameraInput;
    const bool mouse = input::IsMouseActive();
    const uint32_t pad = kernel::R32(0x00359730);
    controller_camera::RightStick stick;
    float elapsed = 0.0f;
    float yawInput = 0.0f;
    float yawCap = 0.0f;
    float yawSensitivity = 0.0f;
    bool hasTarget = true;

    CameraInputFrame() {
        if (!mouse && pad) {
            // The guest keeps its latest XINPUT_STATE at pad + 0xE4.
            // Read the original shorts before its per-axis filter, matching
            // the guest's Y sign in the normalized axis getter.
            const float x = int16_t(kernel::R16(pad + 0xF6)) / 32767.f;
            const float y = -int16_t(kernel::R16(pad + 0xF8)) / 32767.f;
            stick = controller_camera::RadialRightStick(x, y);
        }
        cameraInput = this;
    }

    ~CameraInputFrame() { cameraInput = previous; }
};

// The native sensitivity selectors run from 0 to 10 and reset to the middle.
constexpr uint32_t kYawSensitivitySetting = 0x00323470;
constexpr uint32_t kPitchSensitivitySetting = 0x00323474;
constexpr uint32_t kDefaultSensitivityIndex = 5;
constexpr float kDefaultSensitivityScale = 0.5f;

float& GuestFloat(uint8_t* base, uint32_t address) {
    return *reinterpret_cast<float*>(base + address);
}

}  // namespace

X86_FUNC(sub_00017890) {
    const auto caller = kernel::R32(ctx.esp);
    __imp__sub_00017890(ctx, base);
    if (cameraInput && caller == 0x94047 && !cameraInput->mouse && cameraInput->pad) {
        auto& frame = *cameraInput;
        frame.elapsed = static_cast<float>(X87_ST(0));
        auto& yawSensitivity = GuestFloat(base, ctx.esp + 0x28);
        auto& pitchSensitivity = GuestFloat(base, ctx.esp + 0x24);
        if (kernel::R32(kYawSensitivitySetting) == kDefaultSensitivityIndex) {
            yawSensitivity *= kDefaultSensitivityScale;
        }
        if (kernel::R32(kPitchSensitivitySetting) == kDefaultSensitivityIndex) {
            pitchSensitivity *= kDefaultSensitivityScale;
        }
        frame.yawSensitivity = yawSensitivity;
        frame.yawCap = GuestFloat(base, ctx.esi + 0x1D8) * yawSensitivity;
        pitchSensitivity *= controller_camera::PitchGain(frame.stick.y, frame.stick.radius);
        // The guest reads this player/target pair in its native aim branch.
        const auto player = ctx.edi ? kernel::R32(ctx.edi) : 0;
        if (player) {
            const auto target = kernel::R32(player + 0x3C0C);
            frame.hasTarget = target && base[target + 0x74];
        }
    }
    static const bool trace = std::getenv("XBE_MOUSE_TRACE") != nullptr;
    // This camera call stores the x87 result in its local time multiplier.
    if (!trace || (caller != 0x94047 && caller != 0x90E06)) return;

    using Clock = std::chrono::steady_clock;
    struct Sample {
        Clock::time_point last = Clock::now();
        unsigned updates = 0;
        double sum = 0;
    };
    thread_local Sample samples[2];
    auto& [last, updates, sum] = samples[caller == 0x94047 ? 0 : 1];
    sum += X87_ST(0);
    ++updates;
    const auto now = Clock::now();
    const double elapsed = std::chrono::duration<double>(now - last).count();
    if (elapsed >= 1) {
        LOGR("mouse audit: camera=%08X updates=%u wall=%.6f guest_sum=%.6f",
             caller, updates, elapsed, sum);
        last = now;
        updates = 0;
        sum = 0;
    }
}

// Only intercept the camera's own normalized stick reads. Movement, menus
// and original controller dead zones continue through the unmodified getter.
X86_FUNC(sub_0011F1F0) {
    const auto caller = kernel::R32(ctx.esp);
    const auto axis = kernel::R32(ctx.esp + 4);
    switch (caller) {
        case 0x91121: case 0x9115A:
        case 0x94088: case 0x940C1:
            input::DesktopCamera();
            break;
        case 0x91193: case 0x911CF:
        case 0x940FA: case 0x94136:
            break;
        default:
            __imp__sub_0011F1F0(ctx, base);
            return;
    }
    if (!cameraInput || (axis != 2 && axis != 3) ||
        (!cameraInput->mouse && ctx.ecx != cameraInput->pad)) {
        __imp__sub_0011F1F0(ctx, base);
        return;
    }
    auto& frame = *cameraInput;
    float value = 0.0f;
    if (!frame.mouse) {
        value = axis == 2 ? frame.stick.x : frame.stick.y;
        if (caller == 0x94088 || caller == 0x940C1) {
            value = controller_camera::PitchInput(value);
        } else if (caller == 0x940FA || caller == 0x94136) {
            // 0x940FA returns to the guest's inverted-X branch.
            frame.yawInput = caller == 0x940FA ? -value : value;
        }
    }
    ctx.eax = axis;
    x87_push(ctx, value);
    ctx.esp += 8;
}

// Active gameplay camera routine (Mission 0)
X86_FUNC(sub_00094000) {
    CameraInputFrame frame;
    if (!frame.mouse) {
        const auto camera = ctx.ecx;
        const auto angles = kernel::R32(ctx.esp + 4);
        __imp__sub_00094000(ctx, base);
        if (camera && angles && frame.yawInput != 0.0f && !base[0x0032301C] && !base[camera + 0x220]) {
            const float step = GuestFloat(base, camera + 0x1CC);
            auto& yaw = GuestFloat(base, angles + 4);
            if (!frame.hasTarget && frame.elapsed > 0.0f && frame.yawInput * step > 0.f) {
                // Replace only the applied stick step. Keep native state,
                // the separate scripted yaw offset, and target-dependent yaw.
                yaw += controller_camera::YawStep(frame.yawInput, frame.stick.radius,
                                                  frame.yawSensitivity, frame.elapsed) - step;
            } else {
                yaw += controller_camera::YawCapCorrection(frame.yawInput, step, frame.yawCap, frame.elapsed);
            }
        }
        return;
    }

    input::DesktopCamera();
    const auto camera = ctx.ecx;
    const auto anglesPtr = kernel::R32(ctx.esp + 4);

    // Clear analog inertia so there is zero residual drift
    if (camera != 0) {
        *reinterpret_cast<float*>(base + camera + 0x1C8) = 0.0f;
        *reinterpret_cast<float*>(base + camera + 0x1CC) = 0.0f;
    }

    // Run guest camera logic (distance, obstruction, tracking) with stick reads returning 0.0f
    __imp__sub_00094000(ctx, base);

    // Clear analog inertia post-update
    if (camera != 0) {
        *reinterpret_cast<float*>(base + camera + 0x1C8) = 0.0f;
        *reinterpret_cast<float*>(base + camera + 0x1CC) = 0.0f;
    }

    if (anglesPtr != 0) {
        float dx = 0.0f, dy = 0.0f;
        if (input::ConsumeMouseDelta(dx, dy) && (dx != 0.0f || dy != 0.0f)) {
            const float sens = input::GetMouseSensitivityFactor();
            const float dYaw = dx * sens;
            const float dPitch = (input::invertMouseY ? -dy : dy) * sens;

            float& pitch = *reinterpret_cast<float*>(base + anglesPtr + 0x00);
            float& yaw   = *reinterpret_cast<float*>(base + anglesPtr + 0x04);

            pitch += dPitch;
            yaw   += dYaw;

            // Natural vertical pitch limits: -50 deg (-0.8726646f) to +60 deg (+1.0471976f)
            constexpr float kMinPitch = -0.8726646f;
            constexpr float kMaxPitch =  1.0471976f;
            pitch = std::clamp(pitch, kMinPitch, kMaxPitch);

            static const bool trace = std::getenv("XBE_MOUSE_TRACE") != nullptr;
            if (trace) {
                LOGR("mouse camera 94000: dx=%.2f dy=%.2f yaw=%.4f pitch=%.4f (dYaw=%.4f dPitch=%.4f)",
                     dx, dy, yaw, pitch, dYaw, dPitch);
            }
        }
    }
}

// Free / exploration camera routine
X86_FUNC(sub_00090DF0) {
    CameraInputFrame frame;
    if (!frame.mouse) {
        __imp__sub_00090DF0(ctx, base);
        return;
    }

    input::DesktopCamera();
    const auto camera = ctx.ecx;

    __imp__sub_00090DF0(ctx, base);

    if (camera != 0) {
        float dx = 0.0f, dy = 0.0f;
        if (input::ConsumeMouseDelta(dx, dy) && (dx != 0.0f || dy != 0.0f)) {
            const float sens = input::GetMouseSensitivityFactor();
            const float dYaw = dx * sens;
            const float dPitch = (input::invertMouseY ? -dy : dy) * sens;

            float& pitch = *reinterpret_cast<float*>(base + camera + 0x254);
            float& yaw   = *reinterpret_cast<float*>(base + camera + 0x258);

            pitch += dPitch;
            yaw   += dYaw;

            constexpr float kMinPitch = -0.8726646f;
            constexpr float kMaxPitch =  1.0471976f;
            pitch = std::clamp(pitch, kMinPitch, kMaxPitch);

            // Synchronize with global Euler angles
            *reinterpret_cast<float*>(base + 0x00322FE4) = pitch;
            *reinterpret_cast<float*>(base + 0x00322FE8) = yaw;

            static const bool trace = std::getenv("XBE_MOUSE_TRACE") != nullptr;
            if (trace) {
                LOGR("mouse camera 90DF0: dx=%.2f dy=%.2f yaw=%.4f pitch=%.4f (dYaw=%.4f dPitch=%.4f)",
                     dx, dy, yaw, pitch, dYaw, dPitch);
            }
        }
    }
}
#endif

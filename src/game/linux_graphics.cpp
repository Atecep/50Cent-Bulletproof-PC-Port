// Bindings established from Bulletproof's own XDK 5849 bodies.
#if defined(__linux__) || defined(XBE_VK_TARGET)
#include "app/app.h"
#include "linux_gameplay_prompts.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

X86_EXTERN_FUNC(__imp__sub_0001F7A0);
X86_EXTERN_FUNC(__imp__sub_0004B190);
X86_EXTERN_FUNC(__imp__sub_000350B0);
X86_EXTERN_FUNC(__imp__sub_00032D40);
X86_EXTERN_FUNC(__imp__sub_00052D80);
X86_EXTERN_FUNC(__imp__sub_00068AD0);
X86_EXTERN_FUNC(__imp__sub_0007C5B0);
X86_EXTERN_FUNC(__imp__sub_001072C0);
X86_EXTERN_FUNC(__imp__sub_001073D0);

namespace {
thread_local bool s_drawing_mission_world = false;
thread_local bool s_hud_scaling = false;
thread_local bool s_hiding_hud = false;
thread_local int s_transform_depth = 0;
thread_local uint32_t s_weapon_selector_group = 0;
thread_local uint32_t s_steal_hold_decoration = 0;
constexpr uint32_t kMissionCamera = 0x00334CF0;

// sub_00121D00 derives the left/right planes from the console TV aspect
// (+0xDC). sub_00122020 then corrects projection m00 for the actual camera
// width. Use that final coefficient so zoom and FOV are applied exactly once.
void MatchGameplaySidePlanes(uint32_t camera) {
    if (camera != kMissionCamera || app::AspectWiden() <= 1.0f) return;
    const float m00 = std::bit_cast<float>(kernel::R32(camera + 0x50));
    if (!(m00 > 0.0f) || !std::isfinite(m00)) return;

    // Camera-space clip edges are +/-m00*x - z = 0. Sphere tests require
    // unit normals. The guest already set y and the plane offset to zero.
    const float invLength = 1.0f / std::sqrt(1.0f + m00 * m00);
    const float x = m00 * invLength;
    kernel::W32(camera + 0xF0, std::bit_cast<uint32_t>(-x));
    kernel::W32(camera + 0xF8, std::bit_cast<uint32_t>(-invLength));
    kernel::W32(camera + 0x100, std::bit_cast<uint32_t>(x));
    kernel::W32(camera + 0x108, std::bit_cast<uint32_t>(-invLength));
}

void CallWithGameplayFocal(X86Context& ctx, uint8_t* base, void (*original)(X86Context&, uint8_t*)) {
    const uint32_t fovPercent = app::Get().fov_percent;
    constexpr uint32_t cameraInputLocked = 0x0032301C;
    constexpr uint32_t cinematicMode = 0x00323020;
    const uint32_t camera = ctx.ecx;
    if (fovPercent == 100 || !camera || base[cameraInputLocked] || kernel::R32(cinematicMode)) {
        original(ctx, base);
        MatchGameplaySidePlanes(camera);
        return;
    }

    constexpr uint32_t cameraFocalOffset = 0x258;
    const uint32_t originalFocalBits = kernel::R32(camera + cameraFocalOffset);
    const float scaledFocal = std::bit_cast<float>(originalFocalBits) * (100.0f / static_cast<float>(fovPercent));
    kernel::W32(camera + cameraFocalOffset, std::bit_cast<uint32_t>(scaledFocal));
    original(ctx, base);
    kernel::W32(camera + cameraFocalOffset, originalFocalBits);
    MatchGameplaySidePlanes(camera);
}

constexpr const char* kHiddenHudGroupNames[] = {
    "lifeGroup",
    "cashGroup",
    "ammoGroup",
    "pagerMasterGroup",
    "scoreGroup",
    "arcadeTimerGroup",
    "arcadeEnemiesGroup",
    "enemyHealthMasterGroup",
    "bossLifeGroup",
};

struct HudGroupCache {
    uint32_t scene = 0;
    uint32_t weapon_selector = 0;
    std::array<uint32_t, std::size(kHiddenHudGroupNames)> hidden{};
};
thread_local HudGroupCache s_hud_cache;

uint32_t FindNodeByName(X86Context& ctx, uint8_t* base, uint32_t scene, const char* name) {
    constexpr size_t kNameSize = 32;
    static const uint32_t nameAddr = mem::AllocSystem(kNameSize, 16);
    if (!nameAddr) return 0;
    std::memcpy(base + nameAddr, name, std::strlen(name) + 1);

    const auto saved = ctx;
    ctx.ecx = scene;
    const uint32_t group = kernel::CallGuest(ctx, 0x0002CF90, {nameAddr});
    ctx = saved;
    return group;
}

void RefreshHudGroupCache(X86Context& ctx, uint8_t* base, uint32_t scene) {
    if (!scene) {
        s_hud_cache = {};
        return;
    }
    if (scene == s_hud_cache.scene) return;
    s_hud_cache.scene = scene;
    s_hud_cache.weapon_selector = FindNodeByName(ctx, base, scene, "masterWeapGroup");
    for (size_t i = 0; i < std::size(kHiddenHudGroupNames); ++i) {
        s_hud_cache.hidden[i] = FindNodeByName(ctx, base, scene, kHiddenHudGroupNames[i]);
    }
}

bool IsDescendantOf(uint32_t node, uint32_t group) {
    for (int hop = 0; node && group && hop < 16; ++hop) {
        if (node == group) return true;
        node = kernel::R32(node + 0x84);
    }
    return false;
}

bool IsHiddenHudNode(uint32_t node, bool selectorOpen) {
    if (!selectorOpen && IsDescendantOf(node, s_hud_cache.weapon_selector)) return true;
    for (const uint32_t group : s_hud_cache.hidden) {
        if (IsDescendantOf(node, group)) return true;
    }
    return false;
}

float HudAnchorX(float tx) {
    // HUD scene world space spans [-0.4, +0.4] horizontally ([-0.3, +0.3] vertically).
    // Anchor left, center, and right thirds to -0.4, 0.0, and +0.4 so lateral
    // elements keep their exact 4:3 screen-edge margins in 16:9.
    if (tx < -0.1333f) return -0.4f;
    if (tx > 0.1333f) return 0.4f;
    return 0.0f;
}
}  // namespace

X86_FUNC(sub_000350B0) {
    // The mission frame's world renderer, separate from the HUD and PDA.
    const bool previous = s_drawing_mission_world;
    s_drawing_mission_world = kernel::R32(ctx.esp) == 0x00086A01;
    const auto anisotropy = d3d::ExchangeWorldAnisotropy(
        s_drawing_mission_world ? app::Get().aniso : 0);
    __imp__sub_000350B0(ctx, base);
    d3d::ExchangeWorldAnisotropy(anisotropy);
    s_drawing_mission_world = previous;
}

X86_FUNC(sub_00032D40) {
    const auto caller = kernel::R32(ctx.esp);
    __imp__sub_00032D40(ctx, base);
    // World effects have finished. The remaining passes draw overlays.
    if (s_drawing_mission_world && caller == 0x00035286) {
        const auto& settings = app::Get();
        d3d::SharpenWorld(settings.sharpening_percent, settings.smaa);
    }
}

X86_FUNC(sub_0004B190) {
    constexpr uint32_t overrideFlag = 0x0032FAD8;
    constexpr uint32_t overrideScene = 0x0032FADC;
    constexpr uint32_t hudScenePtr = 0x0032FA30;
    const bool drawingOverride = base[overrideFlag] != 0 && kernel::R32(overrideScene) != 0;
    // CinemaLayer is a separate draw pass for the real-time cinematic bars.
    if (drawingOverride && !app::Get().cinematic_black_borders) {
        ctx.esp += 4;
        return;
    }
    const bool previous = s_hud_scaling;
    const bool previousHide = s_hiding_hud;
    const uint32_t previousGroup = s_weapon_selector_group;
    const auto& settings = app::Get();
    s_hud_scaling = !drawingOverride && app::Widescreen();
    s_hiding_hud = !drawingOverride && settings.hide_hud;
    if (s_hud_scaling || s_hiding_hud) {
        RefreshHudGroupCache(ctx, base, kernel::R32(hudScenePtr));
        s_weapon_selector_group = s_hud_cache.weapon_selector;
    } else {
        s_weapon_selector_group = 0;
    }
    const auto previousStealDecoration = s_steal_hold_decoration;
    s_steal_hold_decoration = drawingOverride ? 0 : StealHoldDecoration();
    __imp__sub_0004B190(ctx, base);
    s_steal_hold_decoration = previousStealDecoration;
    s_weapon_selector_group = previousGroup;
    s_hiding_hud = previousHide;
    s_hud_scaling = previous;
}

X86_FUNC(sub_00052D80) {
    const uint32_t node = ctx.ecx;
    const uint32_t out = kernel::R32(ctx.esp + 4);
    const int depth = s_transform_depth++;
    __imp__sub_00052D80(ctx, base);
    s_transform_depth = depth;

    if (depth != 0 || !out) return;

    auto readF = [&](uint32_t offset) {
        return std::bit_cast<float>(kernel::R32(out + offset));
    };
    auto writeF = [&](uint32_t offset, float value) {
        kernel::W32(out + offset, std::bit_cast<uint32_t>(value));
    };

    constexpr uint32_t selectorMode = 0x0032FAE4;
    if ((s_steal_hold_decoration && node == s_steal_hold_decoration) ||
        (s_hiding_hud && IsHiddenHudNode(node, kernel::R32(selectorMode) != 0))) {
        writeF(0x00, 0.0f);
        writeF(0x14, 0.0f);
        writeF(0x28, 0.0f);
        writeF(0x30, -10.0f);
        writeF(0x34, -10.0f);
        return;
    }

    if (!s_hud_scaling) return;

    const float m00 = readF(0x00);
    // Preserve full-screen overlays without shrinking them.
    if (std::fabs(m00) >= 1.5f) return;

    const float kScaleX = 0.75f / app::AspectWiden();
    const float tx = readF(0x30);
    // Keep all panels of the weapon selector anchored together on the right side
    // so its leftmost slot is never split away toward the center anchor.
    const float anchorX = IsDescendantOf(node, s_weapon_selector_group) ? 0.4f : HudAnchorX(tx);
    writeF(0x00, m00 * kScaleX);
    writeF(0x10, readF(0x10) * kScaleX);
    writeF(0x20, readF(0x20) * kScaleX);
    writeF(0x30, (1.0f - kScaleX) * anchorX + kScaleX * tx);
}

X86_FUNC(sub_00068AD0) {
    constexpr uint32_t cutsceneFlag = 0x00323069;
    constexpr uint32_t stateActorPtrOffset = 0x28;
    constexpr uint32_t actorCorpseDurationOffset = 0x960;
    const uint32_t state = ctx.ecx;
    const uint32_t actorPtr = state ? kernel::R32(state + stateActorPtrOffset) : 0;
    const uint32_t actor = actorPtr ? kernel::R32(actorPtr) : 0;
    if (!app::Get().extended_corpse_duration || !actor || base[cutsceneFlag] != 0) {
        __imp__sub_00068AD0(ctx, base);
        return;
    }

    // Cap only the extension. Longer scripted RespawnTime values and
    // nonpositive thresholds must pass through without a temporary write.
    const uint32_t originalBits = kernel::R32(actor + actorCorpseDurationOffset);
    const float native = std::bit_cast<float>(originalBits);
    constexpr float maxExtendedSeconds = 30.f;
    if (!(native > 0.f && native < maxExtendedSeconds)) {
        __imp__sub_00068AD0(ctx, base);
        return;
    }
    const float scaled = std::max(native, std::min(native * 3.f, maxExtendedSeconds));
    kernel::W32(actor + actorCorpseDurationOffset, std::bit_cast<uint32_t>(scaled));
    __imp__sub_00068AD0(ctx, base);
    kernel::W32(actor + actorCorpseDurationOffset, originalBits);
}

X86_FUNC(sub_0007C5B0) {
    if (app::Get().hide_hud) {
        ctx.esp += 4;
        return;
    }
    __imp__sub_0007C5B0(ctx, base);
}

X86_FUNC(sub_001072C0) {
    // Gameplay widescreen pushes 0.45028f here (86990 -> call 1072C0 -> ret 869A1),
    // which narrows D3DXMatrixPerspectiveFovLH p00 by 8/9 in sub_00122020.
    // Extend the corrected 16:9 half-width before projection and side-plane construction.
    constexpr uint32_t gameplayWidescreenHalfWidthCaller = 0x000869A1;
    if (kernel::R32(ctx.esp) != gameplayWidescreenHalfWidthCaller) {
        __imp__sub_001072C0(ctx, base);
        return;
    }

    if (app::Widescreen()) {
        kernel::W32(ctx.esp + 4, std::bit_cast<uint32_t>(0.4f * app::AspectWiden()));
    }

    // Scale the renderer's focal/zoom factor (+0x258) inversely with fov_percent so
    // sub_00122020 scales both m00 and m11 identically, preserving Hor+, model
    // proportions, and crosshair circularity.
    CallWithGameplayFocal(ctx, base, __imp__sub_001072C0);
}

X86_FUNC(sub_001073D0) {
    const uint32_t caller = kernel::R32(ctx.esp);
    if (s_drawing_mission_world && ctx.ecx == kMissionCamera && app::Widescreen() &&
        (caller == 0x001100B1 || caller == 0x001101ED)) {
        // The world pass reapplies its viewport after setting the gameplay FOV.
        // Rebuilding the side planes must use that same focal value.
        CallWithGameplayFocal(ctx, base, __imp__sub_001073D0);
        return;
    }
    __imp__sub_001073D0(ctx, base);
}

X86_FUNC(sub_0001F7A0) {
    // 86BA5 is the mission frame's PDA pass. In widescreen the title-screen
    // PDA already occupies the central 4:3 area, but this pass fills 16:9.
    constexpr uint32_t missionPagerDrawCaller = 0x00086BA5;
    constexpr uint32_t pagerState = 0x00329A10;
    if (kernel::R32(ctx.esp) != missionPagerDrawCaller || !kernel::R32(pagerState) || !app::Widescreen()) {
        __imp__sub_0001F7A0(ctx, base);
        return;
    }

    const float previous = d3d::ExchangeDrawHorizontalScale(0.75f / app::AspectWiden());
    __imp__sub_0001F7A0(ctx, base);
    d3d::ExchangeDrawHorizontalScale(previous);
}

X86_EXTERN_FUNC(__imp__sub_0011AF60);
X86_FUNC(sub_0011AF60) {
    // The bootstrap builds the legal/loading image in a 640x480 texture, then
    // composites it via this pass. The later Legal_EN scene queues the same
    // artwork on the full guest viewport.
    constexpr uint32_t bootstrapLegalReturn = 0x00027EF1;
    constexpr uint32_t legalScene = 0x00335F10;
    constexpr uint32_t currentScreen = 0x00342B14;
    constexpr uint32_t firstQueuedScreen = 0x00349260;
    constexpr uint32_t queuedScreenCount = 0x00349488;
    // The generic_loading screen queues its own render target when entering
    // a mission.
    constexpr uint32_t loadingScene = 0x00334280;
    const uint32_t screen = kernel::R32(currentScreen);
    const bool nativeScreen = kernel::R32(ctx.esp) == bootstrapLegalReturn ||
        ((screen == legalScene || screen == loadingScene) && kernel::R32(queuedScreenCount) &&
         kernel::R32(firstQueuedScreen) == screen);
    const float aspect = app::PresentationAspect();
    // The front end queues a 16:9 composition (including its own PDA
    // margins). The mission camera and its pause overlay have their own scaling.
    constexpr uint32_t screenCompositeReturn = 0x000EFD63;
    const bool frontEnd = screen != kMissionCamera && kernel::R32(ctx.esp) == screenCompositeReturn &&
        kernel::R32(queuedScreenCount) && kernel::R32(firstQueuedScreen) == screen;
    const float content = nativeScreen ? 4.0f / 3.0f : 16.0f / 9.0f;
    if ((!nativeScreen && !frontEnd) || aspect <= content) {
        __imp__sub_0011AF60(ctx, base);
        return;
    }
    const float previous = d3d::ExchangeDrawHorizontalScale(content / aspect);
    __imp__sub_0011AF60(ctx, base);
    d3d::ExchangeDrawHorizontalScale(previous);
}

X86_EXTERN_FUNC(__imp__sub_000D3850);
X86_FUNC(sub_000D3850) {
    // The mission transition countdown draws the loading letters straight to
    // the backbuffer. No screen is queued for the compositor on these frames.
    constexpr uint32_t loadingCountdownReturn = 0x00086DB4;
    constexpr float nativeAspect = 4.0f / 3.0f;
    const float aspect = kernel::R32(ctx.esp) == loadingCountdownReturn
        ? app::PresentationAspect() : nativeAspect;
    if (aspect <= nativeAspect) {
        __imp__sub_000D3850(ctx, base);
        return;
    }
    const float previous = d3d::ExchangeDrawHorizontalScale(nativeAspect / aspect);
    __imp__sub_000D3850(ctx, base);
    d3d::ExchangeDrawHorizontalScale(previous);
}

// 250E10: stdcall(handle, UINT*), ret 8; copies object+8 (instruction
// count, populated by 2509F2..2509F6). The original reads handle+7 because
// console handles are object|1; HLE handles must be resolved by the host.
X86_FUNC(sub_00250E10) {
    (void)base;
    const uint32_t out = kernel::R32(ctx.esp + 8);
    if (out) {
        uint32_t instructions;
        if (d3d::VertexProgramSize(kernel::R32(ctx.esp + 4), instructions))
            kernel::W32(out, instructions);
    }
    // This entry is void; do not synthesize an HRESULT.
    ctx.eax = out;
    ctx.esp += 12;
}

// 24DC70: D3DDevice_SetPalette(stage, palette), stdcall ret 8.
// Updates the host stage palette so P8 texture fonts decode with their palette,
// and runs the guest function to update pushbuffer and device state.
extern "C" __attribute__((weak)) void __imp__sub_0024DC70(X86Context& __restrict ctx, uint8_t* base);

X86_FUNC(sub_0024DC70) {
    const uint32_t stage = kernel::R32(ctx.esp + 4);
    const uint32_t pal = kernel::R32(ctx.esp + 8);
    d3d::SetPalette(stage, pal);
    if (__imp__sub_0024DC70) {
        __imp__sub_0024DC70(ctx, base);
    } else {
        ctx.esp += 12;
    }
}
#endif

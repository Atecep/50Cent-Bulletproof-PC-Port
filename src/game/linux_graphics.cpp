// Bindings established from Bulletproof's own XDK 5849 bodies.
#if defined(__linux__) || defined(XBE_VK_TARGET)
#include "app/app.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

#include <bit>
#include <cmath>
#include <cstring>

X86_EXTERN_FUNC(__imp__sub_0001F7A0);
X86_EXTERN_FUNC(__imp__sub_0004B190);
X86_EXTERN_FUNC(__imp__sub_00052D80);
X86_EXTERN_FUNC(__imp__sub_001072C0);

namespace {
thread_local bool s_hud_scaling = false;
thread_local int s_transform_depth = 0;
thread_local uint32_t s_weapon_selector_group = 0;

uint32_t FindHudGroup(X86Context& ctx, uint8_t* base, uint32_t scene, const char* name) {
    if (!scene) return 0;
    static thread_local uint32_t cachedScene = 0;
    static thread_local uint32_t cachedGroup = 0;
    if (scene == cachedScene) return cachedGroup;

    constexpr size_t kNameSize = 32;
    static const uint32_t nameAddr = mem::AllocSystem(kNameSize, 16);
    if (!nameAddr) return 0;
    std::memcpy(base + nameAddr, name, std::strlen(name) + 1);

    const auto saved = ctx;
    ctx.ecx = scene;
    const uint32_t group = kernel::CallGuest(ctx, 0x0002CF90, {nameAddr});
    ctx = saved;
    cachedScene = scene;
    cachedGroup = group;
    return group;
}

bool IsDescendantOf(uint32_t node, uint32_t group) {
    for (int hop = 0; node && group && hop < 16; ++hop) {
        if (node == group) return true;
        node = kernel::R32(node + 0x84);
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

X86_FUNC(sub_0004B190) {
    constexpr uint32_t overrideFlag = 0x0032FAD8;
    constexpr uint32_t overrideScene = 0x0032FADC;
    constexpr uint32_t hudScenePtr = 0x0032FA30;
    const bool drawingOverride = base[overrideFlag] != 0 && kernel::R32(overrideScene) != 0;
    const bool previous = s_hud_scaling;
    const uint32_t previousGroup = s_weapon_selector_group;
    s_hud_scaling = !drawingOverride && app::Widescreen();
    s_weapon_selector_group = s_hud_scaling
        ? FindHudGroup(ctx, base, kernel::R32(hudScenePtr), "masterWeapGroup")
        : 0;
    __imp__sub_0004B190(ctx, base);
    s_weapon_selector_group = previousGroup;
    s_hud_scaling = previous;
}

X86_FUNC(sub_00052D80) {
    const uint32_t node = ctx.ecx;
    const uint32_t out = kernel::R32(ctx.esp + 4);
    const int depth = s_transform_depth++;
    __imp__sub_00052D80(ctx, base);
    s_transform_depth = depth;

    if (!s_hud_scaling || depth != 0 || !out) return;

    auto readF = [&](uint32_t offset) {
        return std::bit_cast<float>(kernel::R32(out + offset));
    };
    auto writeF = [&](uint32_t offset, float value) {
        kernel::W32(out + offset, std::bit_cast<uint32_t>(value));
    };

    const float m00 = readF(0x00);
    // Preserve full-screen overlays without shrinking them.
    if (std::fabs(m00) >= 1.5f) return;

    constexpr float kScaleX = 0.75f;  // 4:3 width inside 16:9 (3/4)
    const float tx = readF(0x30);
    // Keep all panels of the weapon selector anchored together on the right side
    // so its leftmost slot is never split away toward the center anchor.
    const float anchorX = IsDescendantOf(node, s_weapon_selector_group) ? 0.4f : HudAnchorX(tx);
    writeF(0x00, m00 * kScaleX);
    writeF(0x10, readF(0x10) * kScaleX);
    writeF(0x20, readF(0x20) * kScaleX);
    writeF(0x30, (1.0f - kScaleX) * anchorX + kScaleX * tx);
}

X86_FUNC(sub_001072C0) {
    // Gameplay widescreen pushes 0.45028f here (86990 -> call 1072C0 -> ret 869A1),
    // which narrows D3DXMatrixPerspectiveFovLH p00 by 8/9 in sub_00122020.
    // Force 0.4f so both 3D world/characters and the reticule keep true Hor+ 16:9.
    constexpr uint32_t gameplayWidescreenHalfWidthCaller = 0x000869A1;
    if (kernel::R32(ctx.esp) == gameplayWidescreenHalfWidthCaller && app::Widescreen()) {
        kernel::W32(ctx.esp + 4, 0x3ECCCCCDu);  // 0.4f
    }
    __imp__sub_001072C0(ctx, base);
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

    const float previous = d3d::ExchangeDrawHorizontalScale(0.75f);
    __imp__sub_0001F7A0(ctx, base);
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

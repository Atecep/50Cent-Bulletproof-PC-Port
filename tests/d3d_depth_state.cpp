// Use a private guest address space for the title render-state table.
#include "xdk/d3d8.cpp"
#include <cstdio>

namespace kernel { uint8_t* g_base; }

int main() {
    static uint8_t ram[16 * 1024 * 1024]{};
    kernel::g_base = ram;
    X86Context cpu{};
    cpu.esp = 0x800;
    for (unsigned mode : {0u, 1u, 2u}) {
        W32(cpu.esp + 4, mode);
        hle_D3DDevice_SetRenderState_ZEnable(cpu, Args{cpu});
        const auto hleMode = d3d::g_state.rs[gpu::kRsZEnable];
        if (hleMode != mode || R32(d3d::kRenderState + 4 * gpu::kRsZEnable) != mode) return 1;
        d3d::Set(d3d::g_state.rs[gpu::kRsZEnable], 99u);
        const bool control = d3d::GraphicsTestMethod(0x290, mode == 2 ? 0x10000 : 0);
        if (!d3d::GraphicsTestMethod(0x30C, mode != 0)) return 1;
        const auto raw = d3d::g_state.rs[gpu::kRsZEnable];
        std::printf("ZEnable HLE=%u NV097 control0_handled=%d depth_test=%u effective=%u\n",
                    hleMode, control, unsigned(mode != 0), raw);
        if (!control || raw != mode) return 1;
    }
    const auto raw = d3d::GraphicsTestMethod;
    auto& rs = d3d::g_state.rs;
    if (!raw(0x30C, 0) || rs[gpu::kRsZEnable] || !raw(0x30C, 1) || rs[gpu::kRsZEnable] != 2 ||
        !raw(0x290, 0) || rs[gpu::kRsZEnable] != 1) return 1;
    if (!raw(0x35C, 1) || !raw(0x30C, 0) || !raw(0x290, 0x11000) || rs[gpu::kRsZEnable] ||
        !raw(0x30C, 1) || rs[gpu::kRsZEnable] != 2 || !raw(0x35C, 0) || rs[gpu::kRsZEnable] != 2)
        return 1;
    W32(cpu.esp + 4, 1);
    hle_D3DDevice_SetRenderState_ZEnable(cpu, Args{cpu});
    if (d3d::g_state.simple[0x290 / 4] != 0x1000 || !raw(0x30C, 1) || rs[gpu::kRsZEnable] != 1)
        return 1;
    for (unsigned front : {0x900u, 0x901u}) {
        for (unsigned face : {0x404u, 0x405u, 0x408u}) {
            if (!raw(0x3A0, front) || !raw(0x39C, face) || !raw(0x308, 1)) return 1;
            const auto winding = face == 0x408 ? face : face == 0x404 ? front : front ^ 1u;
            if (rs[gpu::kRsCullMode] != winding || rs[gpu::kRsFrontFace] != front) return 1;
            if (!raw(0x308, 0) || rs[gpu::kRsCullMode]) return 1;
            if (face == 0x408) continue;
            W32(cpu.esp + 4, winding);
            hle_D3DDevice_SetRenderState_CullMode(cpu, Args{cpu});
            if (rs[gpu::kRsCullMode] != winding || d3d::g_state.simple[0x39C / 4] != face) return 1;
        }
    }
    W32(cpu.esp + 4, 1);
    hle_D3DDevice_SetRenderState_StencilEnable(cpu, Args{cpu});
    if (d3d::g_state.rs[gpu::kRsStencilEnable] != 1) return 1;
    d3d::Set(d3d::g_state.rs[gpu::kRsStencilEnable], 0u);
    return !(d3d::GraphicsTestMethod(0x32C, 1) && d3d::g_state.rs[gpu::kRsStencilEnable] == 1);
}

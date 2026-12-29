// Direct3D 8 (XDK 5849) entry points the title calls, implemented on the host renderer.
// Resource creation, locking and the XG helpers stay recompiled: they only manage memory.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#if !defined(_WIN32) || defined(XBE_VK_TARGET)
#include "app/platform.h"  // app::HostAspect (Linux Hor+ widening)
#endif
#include "core/diag.h"
#include "core/input.h"
#include "core/video_trace.h"
#include "core/vblank.h"
#include "gpu/backend.h"
#include "gpu/point_raster.h"
#include "gpu/raster_domain.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"
#include "xdk/layout.h"
#include "xdk/push_buffer.h"

using namespace kernel;

// configs written before the SDK knew the name
#ifndef SYM_D3DDevice_BeginPush
#define SYM_D3DDevice_BeginPush FFFFFE00
#define HAS_D3DDevice_BeginPush 0
#endif
#ifndef SYM_D3DDevice_EndPush
#define SYM_D3DDevice_EndPush FFFFFE01
#define HAS_D3DDevice_EndPush 0
#endif
#ifndef HAS_D3D_FvfShader
#define HAS_D3D_FvfShader 0
#endif
#ifndef SYM_D3DDevice_SetPalette
#define SYM_D3DDevice_SetPalette FFFFFE02
#define HAS_D3DDevice_SetPalette 0
#endif
#ifndef SYM_D3DDevice_GetVertexShaderFunction
#define SYM_D3DDevice_GetVertexShaderFunction FFFFFE03
#define HAS_D3DDevice_GetVertexShaderFunction 0
#endif
#ifndef SYM_D3DDevice_Reset
#define SYM_D3DDevice_Reset FFFFFE04
#define HAS_D3DDevice_Reset 0
#endif

#ifndef SYM_D3DDevice_RunPushBuffer
#define SYM_D3DDevice_RunPushBuffer FFFFFE09
#define HAS_D3DDevice_RunPushBuffer 0
#endif

#ifndef SYM_D3DDevice_IsBusy
#define SYM_D3DDevice_IsBusy FFFFFE13
#define HAS_D3DDevice_IsBusy 0
#endif
#ifndef SYM_D3DVertexBuffer_Lock2
#define SYM_D3DVertexBuffer_Lock2 FFFFFE14
#define HAS_D3DVertexBuffer_Lock2 0
#endif
#ifndef SYM_CMiniport_LoadGammaRamp
#define SYM_CMiniport_LoadGammaRamp FFFFFE18
#define HAS_CMiniport_LoadGammaRamp 0
#endif
#ifndef SYM_D3DDevice_UpdateOverlay
#define SYM_D3DDevice_UpdateOverlay FFFFFE15
#define HAS_D3DDevice_UpdateOverlay 0
#endif
#ifndef SYM_D3DDevice_GetProjectionViewportMatrix
#define SYM_D3DDevice_GetProjectionViewportMatrix FFFFFE12
#define HAS_D3DDevice_GetProjectionViewportMatrix 0
#endif
#ifndef SYM_D3D_UpdateProjectionViewport
#define SYM_D3D_UpdateProjectionViewport FFFFFE16
#define HAS_D3D_UpdateProjectionViewport 0
#endif
#ifndef SYM_D3DDevice_GetVisibilityTestResult
#define SYM_D3DDevice_GetVisibilityTestResult FFFFFE11
#define HAS_D3DDevice_GetVisibilityTestResult 0
#endif
#ifndef SYM_D3DDevice_SetVertexShaderInput
#define SYM_D3DDevice_SetVertexShaderInput FFFFFE19
#define HAS_D3DDevice_SetVertexShaderInput 0
#endif
#ifndef SYM_D3DDevice_SetVertexShaderConstant
#define SYM_D3DDevice_SetVertexShaderConstant FFFFFE10
#define HAS_D3DDevice_SetVertexShaderConstant 0
#endif
#ifndef SYM_D3DDevice_GetBackBuffer
#define SYM_D3DDevice_GetBackBuffer FFFFFE1A
#define HAS_D3DDevice_GetBackBuffer 0
#endif
#ifndef SYM_D3DDevice_GetDepthStencilSurface
#define SYM_D3DDevice_GetDepthStencilSurface FFFFFE1B
#define HAS_D3DDevice_GetDepthStencilSurface 0
#endif
#ifndef SYM_D3DDevice_GetRasterStatus
#define SYM_D3DDevice_GetRasterStatus FFFFFE1C
#define HAS_D3DDevice_GetRasterStatus 0
#endif
#ifndef SYM_D3DDevice_Present
#define SYM_D3DDevice_Present FFFFFE1D
#define HAS_D3DDevice_Present 0
#endif
#ifndef SYM_D3DDevice_DrawIndexedVerticesUP
#define SYM_D3DDevice_DrawIndexedVerticesUP FFFFFE1E
#define HAS_D3DDevice_DrawIndexedVerticesUP 0
#endif
#ifndef SYM_D3D_BlockOnNonSurfaceResource
#define SYM_D3D_BlockOnNonSurfaceResource FFFFFE1F
#define HAS_D3D_BlockOnNonSurfaceResource 0
#endif
#ifndef SYM_D3DDevice_SetBackBufferScale
#define SYM_D3DDevice_SetBackBufferScale FFFFFE20
#define HAS_D3DDevice_SetBackBufferScale 0
#endif

namespace d3d {

namespace {

// A/B switch: 0 draws on the title's thread, as before
#ifndef XBE_RENDER_THREAD
#define XBE_RENDER_THREAD 1
#endif
constexpr bool kRenderThread = XBE_RENDER_THREAD;

// perf diagnostic: title time inside one XDK draw call, into gpu::g_perf_hle_ns; the clock is read only with XBE_PERF
struct HleScope {
    bool on = diag::Perf();
    std::chrono::steady_clock::time_point t =
        on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~HleScope() {
        if (on)
            gpu::g_perf_hle_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - t).count());
    }
};

// D3D globals of this build
constexpr uint32_t kDevice = SYM(D3D_Device);        // the static CDevice, g_pDevice points at it
constexpr uint32_t kDevicePtr = SYM(D3D_pDevice);
constexpr uint32_t kIndexData = SYM(D3D_IndexData);  // index data base the inline draws read
constexpr uint32_t kDirtyFlags = SYM(D3D_DirtyFlags);
constexpr uint32_t kTextureState = SYM(D3D_DeferredTextureState);  // [4][32]
constexpr uint32_t kRenderState = SYM(D3D_RenderState);            // [166]
constexpr uint32_t kStreams = SYM(D3D_Streams);                    // [16] stride, offset, buffer
constexpr uint32_t kSimpleEncode = SYM(D3D_SimpleRenderStateEncode);

// CDevice fields mirrored so the recompiled getters and resource code see what the XDK would
constexpr uint32_t kDevPush = XDK_CDevice_Push, kDevThreshold = XDK_CDevice_PushThreshold,
                   kDevBaseVertex = XDK_CDevice_BaseVertex, kDevIndexBuffer = XDK_CDevice_IndexBuffer,
                   kDevTextures = XDK_CDevice_Textures, kDevRenderTarget = XDK_CDevice_RenderTarget,
                   kDevDepth = XDK_CDevice_Depth, kDevSwapCount = XDK_CDevice_SwapCount,
                   kDevBackBuffer = XDK_CDevice_BackBuffer, kDevFrontBuffer = XDK_CDevice_FrontBuffer,
                   kDevZScale = XDK_CDevice_ZScale, kDevSuperX = XDK_CDevice_SuperSampleX,
                   kDevSuperY = XDK_CDevice_SuperSampleY, kDevTransforms = XDK_CDevice_Transforms,
                   kDevPalettes = XDK_CDevice_Palettes, kDevReportPages = XDK_CDevice_ReportPages;
constexpr uint32_t kStageStates = XDK_TextureState_Stage, kStreamSize = XDK_Stream_Size;
float g_bb_x = 1.0f, g_bb_y = 1.0f;

// The title's state. g_state is const here: every write goes through Set, Load or Refresh, which mark the 64 byte
// blocks they write (gpu::State::Mark). The render thread's recorder compares only marked blocks with what it sent,
// so a write that did not mark would never reach the renderer.
gpu::State g_state_data;
push::ClearRegisters g_clear_registers;
const gpu::State& g_state = g_state_data;
std::array<uint32_t, 4> g_device_textures{};
std::array<uint32_t, 4> g_device_palettes{};
uint32_t g_device_rt = 0, g_device_zs = 0;

// field = v, marked
template <typename T>
void Set(const T& field, const std::type_identity_t<T>& v) {
    const_cast<T&>(field) = v;
    g_state.Mark(&field, sizeof(T));
}

// the field's bytes from the title's memory at va, marked
template <typename T>
void Load(const T& field, uint32_t va) {
    static_assert(std::is_trivially_copyable_v<T>);
    std::memcpy(const_cast<T*>(&field), HostPtr(va), sizeof(T));
    g_state.Mark(&field, sizeof(T));
}

// n bytes of the title's memory at va over g_state's bytes at p, marked when they differ
void Refresh(const void* p, uint32_t va, size_t n) {
    if (!std::memcmp(p, HostPtr(va), n)) return;
    std::memcpy(const_cast<void*>(p), HostPtr(va), n);
    g_state.Mark(p, n);
}

std::unique_ptr<gpu::Backend> g_backend;
thread_local uint32_t g_world_anisotropy = 0;
thread_local float g_draw_horizontal_scale = 1.0f;
thread_local bool g_draw_guest_screen = false;
bool g_frame_widened = true;  // gpu::Backend::WidensFrame of the backend CreateBackend made, before any wrapper
std::recursive_mutex g_lock;

std::unordered_map<uint32_t, std::shared_ptr<gpu::VertexShader>> g_vs;
std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> g_ps;
std::array<uint32_t, 3> g_buffers{};  // front, back surfaces
uint32_t g_buffer_count = 2;
uint32_t g_depth = 0;
uint32_t g_frame_w = 640, g_frame_h = 480;  // the console's frame, what the title asked CreateDevice for
uint32_t g_scratch_push = 0, g_scratch_size = 0;
uint32_t g_walk = 0;  // first scratch command not read yet

uint32_t Dev(uint32_t off) { return R32(kDevice + off); }
void SetDev(uint32_t off, uint32_t v) { W32(kDevice + off, v); }

// The device's own references: a count in bits 19 to 22 of the resource's first dword. A surface's first one
// also holds its parent. The library's functions do it when the image has them, inlined ones are done here.
void AddRef(X86Context& ctx, uint32_t res) {
    if (!res) return;
#if HAS_D3D_InternalAddRef
    GUEST_CALL(D3D_InternalAddRef, ctx, {res});
#else
    (void)ctx;
    uint32_t common = R32(res);
    if (!(common & 0x780000) && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) W32(parent, R32(parent) + 0x80000);
    W32(res, R32(res) + 0x80000);
#endif
}
void Release(X86Context& ctx, uint32_t res) {
    if (!res) return;
#if HAS_D3D_InternalRelease
    GUEST_CALL(D3D_InternalRelease, ctx, {res});
#else
    (void)ctx;
    // the library frees a resource nothing holds any more; without its function the memory stays
    auto drop = [](uint32_t r) {
        W32(r, R32(r) - 0x80000);
        if (!(R32(r) & 0x78FFFF)) LOG_FIRST(8, "d3d: resource %08X is not freed, the image has no D3D_InternalRelease", r);
    };
    uint32_t common = R32(res);
    if ((common & 0x780000) == 0x80000 && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) drop(parent);
    drop(res);
#endif
}

// The caller's references count in the low word. A surface's first one also holds its parent.
void CallerRef(uint32_t res) {
    uint32_t common = R32(res);
    if (!(common & 0xFFFF) && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) W32(parent, R32(parent) + 1);
    W32(res, common + 1);
}

void Walk(uint32_t end);
bool GraphicsPointMethod(uint32_t method, uint32_t value, bool insidePrimitive);
bool GraphicsOutputMethod(uint32_t method, uint32_t value);
bool GraphicsTestMethod(uint32_t method, uint32_t value);

// Hardware commands a caller still pushes go to a scratch buffer, rewound at every request once Walk has read it
uint32_t ScratchPush(uint32_t bytes = 0) {
    Walk(Dev(kDevPush));
    uint32_t need = std::max<uint32_t>(0x10000, (bytes + 0x1FFF) & ~0xFFFu);
    if (need > g_scratch_size) {
        if (g_scratch_push) mem::FreeContiguous(g_scratch_push);
        g_scratch_push = mem::AllocContiguous(need, 0, 0xFFFFFFFF, 0x1000);
        g_scratch_size = need;
    }
    SetDev(kDevPush, g_scratch_push);
    SetDev(kDevThreshold, g_scratch_push + g_scratch_size - 0x1000);
    g_walk = g_scratch_push;
    return g_scratch_push;
}

uint32_t g_multisample_type = 0;

gpu::Surface SurfaceOf(uint32_t header) {
    gpu::Surface s;
    s.header = header;
    if (header) {
        s.data = R32(header + 4);
        s.format = R32(header + 12);
        s.size = R32(header + 16);
        if (header == g_depth || std::find(std::begin(g_buffers), std::end(g_buffers), header) != std::end(g_buffers))
            s.linear_ss = gpu::LinearSupersampleType(g_multisample_type);
    }
    return s;
}

uint32_t NewSurface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp) {
    uint32_t pitch = (w * bpp + 63) & ~63u;
    uint32_t data = mem::AllocContiguous(pitch * h, 0, 0xFFFFFFFF, 0x1000);
    uint32_t hdr = mem::AllocSystem(24);
    W32(hdr + 0, 0x000D0001);  // surface, one reference, one internal reference held by the device
    W32(hdr + 4, mem::PhysicalFromVirtual(data));
    W32(hdr + 8, 0);
    W32(hdr + 12, 0x00010021 | (fmt << 8));  // dma A, 2D, one level
    W32(hdr + 16, (w - 1) | (h - 1) << 12 | (pitch / 64 - 1) << 24);
    W32(hdr + 20, 0);
    return hdr;
}

// D3D_DeferredTextureState index of a 5849 numbered stage state (XDK 3911 order when XDK_TextureState_Sampler != 0)
uint32_t GuestTss(uint32_t type) {
    if (!XDK_TextureState_Sampler || type >= gpu::kTssBumpEnvMat00) return type;
    return type < gpu::kTssColorOp ? type + XDK_TextureState_Sampler : type - gpu::kTssColorOp;
}

uint32_t HostTss(uint32_t guest) {
    if (!XDK_TextureState_Sampler || guest >= gpu::kTssBumpEnvMat00) return guest;
    return guest < XDK_TextureState_Sampler ? guest + gpu::kTssColorOp : guest - XDK_TextureState_Sampler;
}

// D3D_RenderState's complex states as last read or written here (G-21: detect inline LTCG setters)
std::array<uint32_t, gpu::kRsMax - gpu::kRsComplexFirst> g_library_rs{};

void SyncComplex(bool take) {
    if constexpr (!HAS_D3D_RenderState) return;
    for (uint32_t i = 0; i < g_library_rs.size(); i++) {
        uint32_t rs = gpu::kRsComplexFirst + i;
        uint32_t value = R32(kRenderState + rs * 4);
        if (value == g_library_rs[i]) continue;
        g_library_rs[i] = value;
        if (take) Set(g_state.rs[rs], value);
    }
}

void SyncDeferred() {
    SyncComplex(true);
    // deferred states live in the title's memory, the inline SetRenderState and SetTextureStageState write them
    const uint32_t points = g_state.rs[gpu::kRsPointSize];
    const uint32_t sprites = g_state.rs[gpu::kRsPointSpriteEnable];
    const uint32_t params = g_state.rs[gpu::kRsPointScaleEnable];
    Refresh(&g_state.rs[gpu::kRsDeferredFirst], kRenderState + gpu::kRsDeferredFirst * 4,
            (gpu::kRsComplexFirst - gpu::kRsDeferredFirst) * 4);
    if (points != g_state.rs[gpu::kRsPointSize]) Set(g_state.simple[gpu::kMPointSize >> 2], 0u);
    if (sprites != g_state.rs[gpu::kRsPointSpriteEnable]) Set(g_state.simple[gpu::kMPointSprite >> 2], 0u);
    if (params != g_state.rs[gpu::kRsPointScaleEnable]) Set(g_state.simple[gpu::kMPointParams >> 2], 0u);
    for (uint32_t s = 0; s < 4; s++) {
        if (!XDK_TextureState_Sampler) {
            Refresh(g_state.tss[s].data(), kTextureState + s * kStageStates * 4, gpu::kTssBumpEnvMat00 * 4);
        } else {
            uint32_t stage = kTextureState + s * kStageStates * 4;
            for (uint32_t i = 0; i < gpu::kTssBumpEnvMat00; i++) {
                uint32_t v = R32(stage + GuestTss(i) * 4);
                if (g_state.tss[s][i] != v) Set(g_state.tss[s][i], v);
            }
        }
    }
}

float ZScale(const gpu::Surface& zs) {
    uint32_t f = zs.header ? (zs.format >> 8) & 0xFF : 0x2E;
    if (f == 0x2D || f == 0x31) return gpu::kF16Max;
    return f == 0x2C || f == 0x30 ? 65535.0f : 16777215.0f;
}

// The widened frame's guest width at app::HostAspect(), 0 when host widening is
// off. Linux only: the frame target is built this wide (gpu/vulkan.cpp
// WidenedGuestWidth, the same formula), and everything below centres on it.
// Windows keeps its AspectWiden-based width in its own backend and its own
// numbers below, unchanged.
uint32_t WidenedFrameWidth() {
#if defined(_WIN32) && !defined(XBE_VK_TARGET)
    return 0;
#else
    if (diag::NativeVisibility()) return 0;
    float aspect = app::HostAspect();
    if (aspect <= 0.0f) return 0;
    return std::max(g_frame_w, uint32_t(std::lround(float(g_frame_h) * aspect)));
#endif
}

// The main frame is drawn wider than the console's so an ultrawide display shows more world. Only the main
// frame grows, so a pass drawn into an off-screen surface of another size keeps its own centre and its own
// numbers. The centre moves to the widened frame's centre (this shift, in render target pixels: a supersampled
// back buffer has SuperSampleScale of them to each pixel of the frame), the 3-D fold's horizontal scale grows
// with the frame (FrameFoldScale), and the 2-D screen matrix keeps its authored scale so menus and HUD keep
// their size and only move to the new centre. Hor+, no stretch, vertical field of view untouched. Zero on
// 16:9, with ultrawide off, or when the backend draws the console's width (gpu::Backend::WidensFrame), and
// then nothing below it runs.
float FrameCentreShift() {
#if defined(_WIN32) && !defined(XBE_VK_TARGET)
    if (!g_frame_widened) return 0;
    float dx = float(std::lround(g_frame_w * app::AspectWiden()) - long(g_frame_w)) * 0.5f;
#else
    uint32_t wide_w = WidenedFrameWidth();
    if (!wide_w) return 0;
    float dx = (float(wide_w) - float(g_frame_w)) * 0.5f;
#endif
    if (dx == 0) return 0;
    uint32_t w = 0, h = 0;
    gpu::SurfaceSize(g_state.rt.header ? g_state.rt : g_state.zs, w, h);
    return w == g_frame_w && h == g_frame_h ? dx * g_state.super_x : 0;
}

// How much wider the widened frame is than the console's, for the 3-D fold's
// horizontal scale: the fold maps post-projection NDC to frame pixels, so its
// scale grows with the frame or the widened world would squeeze back into the
// console's columns. 1 when widening is off or the current target is not the
// frame (an off-screen pass keeps its own fold, scale 1 offset 0 included).
float FrameFoldScale() {
#if defined(_WIN32) && !defined(XBE_VK_TARGET)
    return 1.0f;
#else
    uint32_t wide_w = WidenedFrameWidth();
    if (!wide_w || FrameCentreShift() == 0) return 1.0f;
    return float(wide_w) / float(g_frame_w);
#endif
}

// D3DMULTISAMPLE_TYPE: x samples in bits 4 to 7, y in bits 0 to 3, 0x1000 a multisampling type, 0x2000 a supersampling
// one. The library's mode setup (5558: 0x24FB40) makes the back buffer x by y times the frame and keeps that as its
// BackBufferScale, and its render target setup (0x24AAC0) takes SuperSampleScale from it, halved by the
// D3DRS_MULTISAMPLEMODE a multisampling type starts with: so a supersampled back buffer has x by y render target pixels
// to each of the frame's (this title asks for 0x2222, D3DMULTISAMPLE_4_SAMPLES_SUPERSAMPLE_GAUSSIAN, and doubles its own
// vertex program positions to match), and NONE (0x11) keeps the frame's. Every multisampling type is left at 1 here,
// which is the library's own value for the 2x1 and 2x2 ones; for 3x3 (0x1233) it gives 1.5, and the whole
// BackBufferScale to a title that sets D3DRS_MULTISAMPLEMODE to 0. Neither is modelled.
uint32_t g_super_x = 1, g_super_y = 1;  // the presentation's, on its back buffers

void SetMultiSampleType(uint32_t type) {
    g_multisample_type = type;
    bool super = type & 0x2000;
    g_super_x = super ? std::max(1u, type >> 4 & 0xF) : 1;
    g_super_y = super ? std::max(1u, type & 0xF) : 1;
}

// The render target's SuperSampleScale as the library's render target setup (5558: 0x24AAC0) keeps it: the
// presentation's when the target is the device's back buffer, 1 on any other surface. Into the device, where the
// library's own viewport, scissor and clear code reads it, and into g_state for the renderer. The title's surfaces
// stay the frame's size: only screen space positions are in the larger pixels.
void UpdateSuperSample() {
    bool back = Dev(kDevRenderTarget) == Dev(kDevBackBuffer);
    float x = back ? float(g_super_x) : 1.0f, y = back ? float(g_super_y) : 1.0f;
    std::memcpy(HostPtr(kDevice + kDevSuperX), &x, 4);
    std::memcpy(HostPtr(kDevice + kDevSuperY), &y, 4);
    Set(g_state.backbuffer_multisample, back ? g_multisample_type : 0u);
    Set(g_state.super_x, x);
    Set(g_state.super_y, y);
}

constexpr uint32_t kVscCount = 192;
// Where that shift lands, read off the vertex programs this title really ran - the renderer's own translations
// in out/build/verbose/cap*/*/vs_*.hlsl and the constants dumped beside them in frame.txt:
//  - world: oPos = dot(v0, c[129..132]), then oPos.xyz *= c[97].xyz, then oPos.xyz = oPos.xyz / oPos.w +
//    c[98].xyz. c97 was (320, -224, ...) and c98 (320.031, 240.031, ...): the engine's own copy of the viewport
//    fold the XDK writes to c[58] and c[59]. Its horizontal centre is c98.x.
//  - 2D and HUD: oPos = dot(v0, c[121..124]) and nothing more, never touching c[97] or c[98]. c25 to c28
//    (hardware 121 to 124) held (640,0,0,0.03125) (0,448,0,16.0312) (0,0,z,0) (0,0,0,1) in all 1770 captured
//    draws: unit screen coordinates to console pixels by dp4, with every quad's w at 1, so its horizontal
//    translation is c25.w. The 2D batcher (guest sub_001D9ED0) also pushes its model matrix to c65 to c68, but
//    no program reads that as a position transform, so it is left alone.
// Of the six programs captured, three read the fold and three read the screen matrix and none read both, so a
// draw is shifted once or not at all.
constexpr uint32_t kVscFoldScale = 97;   // the engine's viewport scale, horizontal in .x
constexpr uint32_t kVscFoldOffset = 98;  // the engine's viewport offset, horizontal in .x
constexpr uint32_t kVscScreen = 121;     // the 2D unit to pixel matrix, horizontal in .w

// a constant has just been stored: centre it when it is the horizontal translation into console pixels,
// and widen the 3-D fold's horizontal scale onto the widened frame (FrameFoldScale). This is the one
// place both moves happen: every push-buffer reader and every SetVertexShaderConstant path stores
// through here, so world draws (fold) and 2-D draws (screen matrix) cannot drift apart.
void CentreVsConstant(uint32_t r) {
    if (r == kVscFoldScale) {
        float f = FrameFoldScale();
        if (f == 1.0f) return;
        const float& x = g_state.vsc[r][0];
        Set(x, x * f);
        return;
    }
    if (r != kVscFoldOffset && r != kVscScreen) return;
    float dx = FrameCentreShift();
    if (dx == 0) return;
    const float& x = g_state.vsc[r][r == kVscFoldOffset ? 0 : 3];
    Set(x, x + dx);
}

// the vertex shader constants of one inline push packet: [kVscPush, register + 96, (dwords << 18) | kVscMethod,
// data...]. Both push buffer readers go through here, so the centre shift cannot drift between them.
constexpr uint32_t kVscPush = 0x41EA4;
constexpr uint32_t kVscMethod = 0xB80;
void StoreVsConstants(uint32_t reg, uint32_t n, const uint32_t* data) {
    for (uint32_t i = 0; i + 4 <= n; i += 4) {
        uint32_t r = reg + i / 4;
        if (r >= kVscCount) continue;
        std::array<float, 4> value;
        std::memcpy(value.data(), data + i, sizeof(value));
        Set(g_state.vsc[r], value);
        CentreVsConstant(r);
    }
}

bool g_own_constants = false;  // D3DSCM_NORESERVEDCONSTANTS: c-38 and c-37 are the title's

// c-38 and c-37 hold the viewport scale and offset, as the library's GetViewportOffsetAndScale (5558: 0x249980)
// computes them: the viewport in render target pixels, SuperSampleScale of them to each of its own, with the screen
// space offset added after the scale. Summed in the library's order, which with a scale of 1 is the frame's own.
void UpdateViewportConstants() {
    auto& v = g_state.viewport;
    Set(g_state.zscale, ZScale(g_state.zs));
    float hw = v.w * 0.5f, hh = v.h * 0.5f, sx = g_state.super_x, sy = g_state.super_y;
    if (!g_own_constants) {
        Set(g_state.vsc[58], {hw * sx * FrameFoldScale(), -hh * sy, (v.max_z - v.min_z) * g_state.zscale, 0});
        Set(g_state.vsc[59], {v.x * sx + g_state.ss_offset_x + hw * sx + FrameCentreShift(),
                              v.y * sy + g_state.ss_offset_y + hh * sy, v.min_z * g_state.zscale, 0});
    }
    // the viewport as the library's SetViewport stores it, for inlined readers
    if (XDK_CDevice_Viewport != xdk::kUnknown) {
        uint32_t p = kDevice + XDK_CDevice_Viewport;
        W32(p, v.x);
        W32(p + 4, v.y);
        W32(p + 8, v.w);
        W32(p + 12, v.h);
        std::memcpy(HostPtr(p + 16), &v.min_z, 4);
        std::memcpy(HostPtr(p + 20), &v.max_z, 4);
    }
}

void UpdateRasterDomain() {
    Set(g_state.raster_domain,
        gpu::RenderTargetRasterDomain(g_state.rs[gpu::kRsMultiSampleRenderTargetMode],
                                      g_state.rt, Dev(kDevBackBuffer)));
}

void SetComplex(uint32_t rs, uint32_t v) {
    Set(g_state.rs[rs], v);
    W32(kRenderState + rs * 4, v);
    if (rs >= gpu::kRsComplexFirst && rs < gpu::kRsMax) g_library_rs[rs - gpu::kRsComplexFirst] = v;
    if (rs == gpu::kRsZEnable) {
        auto& control = g_state.simple[0x290 / 4];
        Set(control, (control & ~0x10000u) | (v == 2 ? 0x10000u : 0u));
        Set(g_state.simple[0x30C / 4], uint32_t(v != 0));
    }
    if (rs == gpu::kRsCullMode || rs == gpu::kRsFrontFace) {
        const auto winding = g_state.rs[gpu::kRsCullMode];
        const auto front = g_state.rs[gpu::kRsFrontFace] == 0x901 ? 0x901u : 0x900u;
        Set(g_state.simple[0x308 / 4], uint32_t(winding != 0));
        Set(g_state.simple[0x39C / 4], winding == 0x408 ? 0x408u : winding == front ? 0x404u : 0x405u);
        Set(g_state.simple[0x3A0 / 4], front);
    }
    if (rs == gpu::kRsLogicOp)
        Set(g_state.simple[gpu::kMLogicOpEnable >> 2], 0u);
    if (rs == gpu::kRsMultiSampleMask) {
        auto& control = g_state.simple[gpu::kMSmoothingControl >> 2];
        // The D3D mask is the same at every pixel. Only four bits can select samples.
        Set(control, (control & 0xFFFFu) | (v & 15u) * 0x11110000u);
    }
}

void SetRenderTargetMode(uint32_t mode) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    SetComplex(gpu::kRsMultiSampleRenderTargetMode, mode);
    UpdateRasterDomain();
}

// kept in the library's array too: titles compare with it and skip a state that already matches
void SetComplexTexture(uint32_t stage, uint32_t state, uint32_t v) {
    stage &= 3;
    Set(g_state.tss[stage][state], v);
    if constexpr (HAS_D3D_DeferredTextureState && kStageStates != xdk::kUnknown)
        W32(kTextureState + (stage * kStageStates + state) * 4, v);
}

// The library's default render and texture stage states; its pushes land in the scratch buffer
void ApplyDefaultStates(X86Context& ctx) {
#if HAS_D3D_InitDefaultState
    GUEST_CALL(D3D_InitDefaultState, ctx, {});
#else
    (void)ctx;
    LOG_FIRST(1, "d3d: the image has no D3D_InitDefaultState, default states were not applied");
#endif
}

constexpr bool kVBlank = XDK_CDevice_VBlankCount != xdk::kUnknown && XDK_CDevice_VBlankEvent != xdk::kUnknown &&
                         XDK_CDevice_VBlankCallback != xdk::kUnknown;
gpu::VBlankSequence g_vblank;

// what the library's vertical blank interrupt leaves for the title: count, event, callback
void VerticalBlank(X86Context& ctx) {
    using clock = std::chrono::steady_clock;
    uint32_t info = mem::AllocSystem(12), shown = 0;
    auto next = clock::now();
    for (;;) {
        next = std::max(next + std::chrono::microseconds(16667), clock::now());
        std::this_thread::sleep_until(next);
        uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);
        SetDev(XDK_CDevice_VBlankCount, count);
        ObjectRef event = FromPointer(kDevice + XDK_CDevice_VBlankEvent);
        SetEvent(*event);
        video_trace::Event("vblank_tick", g_vblank.Notify(), count);
        if (uint32_t callback = Dev(XDK_CDevice_VBlankCallback)) {
            // blank count, swaps shown, 1 when this blank showed one
            W32(info, count);
            W32(info + 4, swaps);
            W32(info + 8, swaps != shown);
            CallGuest(ctx, callback, {info});
        }
        shown = swaps;
        // the title clears the event in its own memory before a wait, which the host object does not see
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ResetEvent(*event);
    }
}

}  // namespace

const gpu::State& State() { return g_state; }
std::recursive_mutex& Lock() { return g_lock; }

bool VertexProgramSize(uint32_t handle, uint32_t& instructions) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(handle);
    if (it == g_vs.end()) {
        LOG_FIRST(8, "d3d: program size requested for unknown handle %08X", handle);
        return false;
    }
    instructions = uint32_t(it->second->program.size() / 4);
    return true;
}

void SetPalette(uint32_t stage, uint32_t palette) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (stage < 4) {
        Set(g_state.palettes[stage], palette);
    }
}

}  // namespace d3d

using namespace d3d;

// device

namespace {
// Frame surfaces and device fields for one set of presentation parameters, shared by
// Direct3D_CreateDevice (first creation, device already zeroed by the caller) and
// D3DDevice_Reset (mode change on a live device). A Reset that asks for the surfaces
// already in place reuses them: this title Resets at every movie/scene transition, and
// allocating a fresh 640x480 front/back/depth triple each time leaked ~3.6 MB of the
// 64 MB physical space per Reset until surface allocation started failing (data
// physical 0, whose read-back then wrote over low kernel memory). Changed parameters
// still allocate fresh surfaces and leak the old ones, as before: the title may hold
// their headers, and a size/format change is rare.
void SetupPresentation(X86Context& ctx, uint32_t w, uint32_t h, uint32_t fmt, uint32_t count, uint32_t multisample,
                       uint32_t auto_depth, uint32_t depth_fmt, bool fresh) {
    g_frame_w = w;
    g_frame_h = h;
    SetMultiSampleType(multisample);
    uint32_t color_fmt = gpu::LinearColorFormat(fmt);
    const uint32_t want_count = std::min<uint32_t>(count + 1, 3);
    static uint32_t pres_w = 0, pres_h = 0, pres_fmt = 0, pres_count = 0, pres_auto_depth = 0, pres_depth_fmt = 0;
    const bool reuse = g_buffers[0] != 0 && pres_w == w && pres_h == h && pres_fmt == color_fmt &&
                       pres_count == want_count && pres_auto_depth == auto_depth && pres_depth_fmt == depth_fmt;
    if (!reuse) {
        g_buffer_count = want_count;
        for (uint32_t i = 0; i < g_buffer_count; i++) g_buffers[i] = NewSurface(w, h, color_fmt, 4);
        g_depth = 0;
        if (auto_depth) {
            uint32_t zf = gpu::LinearDepthFormat(depth_fmt);
            g_depth = NewSurface(w, h, zf, zf == 0x30 || zf == 0x31 ? 2 : 4);  // 0x30 LIN_D16, 0x31 LIN_F16
        }
        pres_w = w; pres_h = h; pres_fmt = color_fmt; pres_count = want_count;
        pres_auto_depth = auto_depth; pres_depth_fmt = depth_fmt;
    }
    if (!g_backend) {
        g_backend = gpu::CreateBackend();
        if (!g_backend->Init(w, h)) {
            LOGE("d3d: renderer init failed");
            kernel::Shutdown(1);
        }
        g_frame_widened = g_backend->WidensFrame();
        if (kRenderThread) g_backend = gpu::CreateThreadedBackend(std::move(g_backend));
    }
    // CreateDevice starts from a clean slate; Reset (like the guest body, which only
    // recreates the surfaces, re-points the target and clears) keeps the bound
    // shaders, streams and textures, so only the targets and viewport move.
    if (fresh) {
        g_state_data = gpu::State{};  // every block marked
        g_clear_registers = {};
    }
    Set(g_state.viewport, {0, 0, w, h, 0.0f, 1.0f});
    SetDev(kDevRenderTarget, g_buffers[1]);
    SetDev(kDevDepth, g_depth);
    SetDev(kDevBackBuffer, g_buffers[1]);
    SetDev(kDevFrontBuffer, g_buffers[1]);
    float one = 1.0f, zs = ZScale(SurfaceOf(g_depth));
    std::memcpy(HostPtr(kDevice + kDevZScale), &zs, 4);
    // fields the library's init sets that inlined library code and the default states read
    if (XDK_CDevice_AutoDepth != xdk::kUnknown) SetDev(XDK_CDevice_AutoDepth, g_depth);
    if (XDK_CDevice_BackBufferScale != xdk::kUnknown) {
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale), &one, 4);
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale + 4), &one, 4);
    }
    // 60 Hz, widescreen
    if (XDK_CDevice_DisplayFlags != xdk::kUnknown) SetDev(XDK_CDevice_DisplayFlags, 0x400000 | (app::Widescreen() ? 0x10000 : 0));
#if HAS_D3D_FvfShader
    if (XDK_CDevice_VertexShader != xdk::kUnknown) SetDev(XDK_CDevice_VertexShader, SYM(D3D_FvfShader));
#endif
    if (kVBlank) {
        // notification event, signalled
        SetDev(XDK_CDevice_VBlankEvent, 0x00040000);
        SetDev(XDK_CDevice_VBlankEvent + 4, 1);
        static bool started = false;
        if (!started) StartHostThread("vertical blank", VerticalBlank);
        started = true;
    }
    g_device_rt = g_buffers[1];
    g_device_zs = g_depth;
    Set(g_state.rt, SurfaceOf(g_buffers[1]));
    Set(g_state.zs, SurfaceOf(g_depth));
    UpdateSuperSample();
    UpdateRasterDomain();
    UpdateViewportConstants();
    ScratchPush();
    if (fresh) ApplyDefaultStates(ctx);
}
}  // namespace

HLE_STDCALL(Direct3D_CreateDevice, 6) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_Device), XDK_DATA(D3D_pDevice), XDK_DATA(D3D_DirtyFlags),
                XDK_DATA(D3D_DeferredTextureState), XDK_DATA(D3D_RenderState), XDK_DATA(D3D_Streams),
                XDK_DATA(D3D_SimpleRenderStateEncode));
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Push), XDK_KEY(CDevice_PushThreshold), XDK_KEY(CDevice_BaseVertex),
                XDK_KEY(CDevice_IndexBuffer), XDK_KEY(CDevice_ZScale), XDK_KEY(CDevice_SuperSampleX),
                XDK_KEY(CDevice_SuperSampleY), XDK_KEY(CDevice_Transforms), XDK_KEY(CDevice_Textures),
                XDK_KEY(CDevice_RenderTarget), XDK_KEY(CDevice_Depth), XDK_KEY(CDevice_BackBuffer),
                XDK_KEY(CDevice_FrontBuffer), XDK_KEY(CDevice_SwapCount), XDK_KEY(CDevice_Size),
                XDK_KEY(DirtyFlags_Texture), XDK_KEY(TextureState_Stage), XDK_KEY(Stream_Size),
                XDK_KEY(Stream_Stride), XDK_KEY(Stream_Buffer));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t pp = a[4];  // D3DPRESENT_PARAMETERS
    uint32_t w = R32(pp), h = R32(pp + 4), fmt = R32(pp + 8), count = std::max<uint32_t>(R32(pp + 12), 1);
    uint32_t auto_depth = R32(pp + 0x20), depth_fmt = R32(pp + 0x24), interval = R32(pp + 0x30);
    if (!w) w = 640;
    if (!h) h = 480;
    LOGI("d3d: CreateDevice %ux%u format %X buffers %u multisample %X depth %u format %X interval %X flags %X", w, h, fmt,
         count, R32(pp + 0x10), auto_depth, depth_fmt, interval, R32(pp + 0x28));
    std::memset(HostPtr(kDevice), 0, XDK_CDevice_Size);
    g_device_textures.fill(0);
    Set(g_state.textures, g_device_textures);
    g_device_palettes.fill(0);
    Set(g_state.palettes, g_device_palettes);
    if (XDK_CDevice_RefCount != 0xFFFFFFFFu) W32(kDevice + XDK_CDevice_RefCount, 1);
    W32(kDevicePtr, kDevice);
    ScratchPush();
    g_library_rs.fill(0);
    SyncComplex(false);
    SetupPresentation(ctx, w, h, fmt, count, R32(pp + 0x10), auto_depth, depth_fmt, true);
    if (a[5]) W32(a[5], kDevice);
    return 0;
}

HLE_STDCALL(D3DDevice_Release, 0) { return 1; }

// D3DDevice_Reset(pPresentationParameters), stdcall ret 4: the guest body (Sims 2 0x271570)
// kicks the GPU idle, tears down and recreates the display surfaces through the NV2A
// miniport at CDevice+0x1C28, then re-establishes the render target and clears. The host
// has no miniport, so it applies the parameters to its own device state instead, through
// the same SetupPresentation path as CreateDevice, and returns S_OK.
HLE_STDCALL(D3DDevice_Reset, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t pp = a[0];  // D3DPRESENT_PARAMETERS
    if (!pp) return 0x88760869;  // D3DERR_INVALIDCALL
    uint32_t w = R32(pp), h = R32(pp + 4), fmt = R32(pp + 8), count = std::max<uint32_t>(R32(pp + 12), 1);
    uint32_t auto_depth = R32(pp + 0x20), depth_fmt = R32(pp + 0x24), interval = R32(pp + 0x30);
    if (!w) w = 640;
    if (!h) h = 480;
    LOGI("d3d: Reset %ux%u format %X buffers %u multisample %X depth %u format %X flags %X refresh %u interval %X",
         w, h, fmt, count, R32(pp + 0x10), auto_depth, depth_fmt, R32(pp + 0x28), R32(pp + 0x2C), interval);
    if (g_backend) g_backend->Flush();  // the guest's KickOffAndWaitForIdle
    ScratchPush();
    SetupPresentation(ctx, w, h, fmt, count, R32(pp + 0x10), auto_depth, depth_fmt, false);
    // the guest tail: SetRenderTarget(back buffer, auto depth) then Clear(0, 0, 3, 0, 1.0f, 0);
    // SetupPresentation already pointed the device and g_state at the new buffers
    if (g_backend) g_backend->Clear(g_state, 0, nullptr, 3, 0, 1.0f, 0);
    return 0;
}

// synchronisation, the renderer never runs behind

namespace {
// bytes a linear pixel container spans in guest memory, from its Size dword (pitch / 64 - 1 in bits 24..31, height - 1
// in 12..23, as PersistDisplay reads it); 0 for a swizzled one, whose Size is 0 and whose span is unknown here
uint32_t SurfaceBytes(uint32_t res) {
    uint32_t size = R32(res + 0x10);
    if (!size) return 0;
    return ((size >> 24 & 0xFF) + 1) * 64 * ((size >> 12 & 0xFFF) + 1);
}
}  // namespace

HLE_STDCALL(D3D_BlockOnResource, 1) {
    uint32_t res = a[0];
    video_trace::Event("resource_lock_begin", res, res ? R32(res + 4) : 0, R32(ctx.esp));
    if (res && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint32_t type = R32(res) & 0x70000;  // 0x40000 texture, 0x50000 surface
        if (type == 0x40000 || type == 0x50000) {
            uint32_t data = mem::VirtualFromPhysical(R32(res + 4));
            // perf diagnostic: who blocks on which surface, once each
            static std::unordered_set<uint32_t> seen;
            if (diag::Perf() && seen.insert(data).second) {
                uint32_t code[4] = {}, n = 0;
                for (uint32_t i = 0; i < 32 && n < 4; i++) {
                    uint32_t v = R32(ctx.esp + i * 4);
                    if (v >= X86CodeBase && v < X86CodeEnd) code[n++] = v;
                }
                LOGI("d3d: BlockOnResource on surface %08X, stack %08X %08X %08X %08X", data, code[0], code[1], code[2], code[3]);
            }
            g_backend->Sync(data, SurfaceBytes(res));
        } else {
            g_backend->WaitResource(res);
        }
    }
    gpu::MarkDirty(res);
    video_trace::Event("resource_lock_end", res, res ? R32(res + 4) : 0);
    return 0;
}
// lock(resource, face, level, locked, rect, flags): D3DLOCK_NOOVERWRITE skips the block above, yet a
// title may read what the GPU drew
HLE_WRAP(Lock2DSurface, 6) {
    uint32_t res = a[0];
    if ((a[5] & 0x20) && res && g_backend) {  // D3DLOCK_NOOVERWRITE
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->SyncLate(mem::VirtualFromPhysical(R32(res + 4)), SurfaceBytes(res));
    }
}
HLE_STDCALL(D3DResource_BlockUntilNotBusy, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
// (vertex buffer, flags): its memory. Link time code builds wait inside it on GPU time stamps the host does not keep
HLE_STDCALL(D3DVertexBuffer_Lock2, 2) {
    constexpr uint32_t kNoWait = 0xA0;  // D3DLOCK_READONLY, D3DLOCK_NOOVERWRITE
    if (!(a[1] & kNoWait) && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    return mem::VirtualFromPhysical(R32(a[0] + 4));
}
HLE_STDCALL(D3DResource_IsBusy, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t res = a[0];
    if (!res) return 0;
    // set on the device, a surface also through its texture
    uint32_t common = R32(res), parent = (common & 0x70000) == 0x50000 ? R32(res + 0x14) : 0;
    if ((common & 0x780000) || (parent && (R32(parent) & 0x780000))) return 1;  // internal reference count
    return g_backend && g_backend->Busy(res) ? 1 : 0;
}
HLE_STDCALL(D3D_BlockOnTime, 2) { return 0; }
HLE_STDCALL(D3DDevice_BlockOnFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->WaitFence(a[0]);
    return 0;
}
HLE_STDCALL(D3DDevice_InsertFence, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3DDevice_IsFencePending, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend && g_backend->FencePending(a[0]) ? 1 : 0;
}
HLE_STDCALL(D3D_SetFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3D_KickOffAndWaitForIdle, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if constexpr (HAS_D3D_Device && kDevPush != xdk::kUnknown) Walk(Dev(kDevPush));
    if (g_backend) g_backend->Flush();
    return 0;
}
HLE_FASTCALL(CDevice_KickOff, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if constexpr (HAS_D3D_Device && kDevPush != xdk::kUnknown) Walk(Dev(kDevPush));
    return 0;
}
// (): BOOL, the GPU still runs commands. The library reads the FIFO and PGRAPH registers; the host runs what is pending
HLE_STDCALL(D3DDevice_IsBusy, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if constexpr (HAS_D3D_Device && kDevPush != xdk::kUnknown) Walk(Dev(kDevPush));
    if (g_backend) g_backend->Flush();
    return 0;
}
HLE_STDCALL(CDevice_Uninitialize, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->Flush();
    return 0;
}

HLE_STDCALL(D3DDevice_MakeSpace, 0) {
    LOG_FIRST(16, "d3d: MakeSpace from %08X, some caller still pushes hardware commands", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}
HLE_STDCALL(D3D_MakeRequestedSpace, 2) {
    LOG_FIRST(16, "d3d: MakeRequestedSpace from %08X", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}

HLE_STDCALL(D3DDevice_BlockUntilVerticalBlank, 0) {
    video_trace::Event("vblank_wait_begin", R32(ctx.esp));
    if constexpr (kVBlank) {
        // Original XDK clears this notification event's SignalState and waits
        // for the next vertical-blank interrupt (5849: 24D06B..24D07D).
        // A relative 16ms sleep adds the frame's work to every refresh period.
        ObjectRef event = FromPointer(kDevice + XDK_CDevice_VBlankEvent);
        SuspendPoint();
        const auto generation = g_vblank.Generation();
        ResetEvent(*event);
        g_vblank.WaitAfter(generation);
        SuspendPoint();
    } else {
        // Existing fallback for SDK layouts without vertical-blank metadata.
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    video_trace::Event("vblank_wait_end", R32(ctx.esp));
    return 0;
}
HLE_STDCALL(D3D_BlockOnNonSurfaceResource, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}

HLE_STDCALL(D3DDevice_GetVisibilityTestResult, 3) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_ReportPages));
    constexpr uint32_t kSlotSize = 16, kCount = 8, kStatus = 12, kPending = 0xFFFFFFFFu;
    constexpr uint32_t kTestIncomplete = 0x88760828u, kFail = 0x80004005u;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t page = Dev(kDevReportPages + (a[0] >> 8) * 4);
    if (!page) return kFail;
    uint32_t slot = page + (a[0] & 0xFF) * kSlotSize;
    if (R32(slot + kStatus) == kPending) {
        if constexpr (HAS_D3D_Device && kDevPush != xdk::kUnknown) Walk(Dev(kDevPush));
        if (g_backend) g_backend->Flush();
    }
    if (R32(slot + kStatus) == kPending) return kTestIncomplete;
    W32(a[1], R32(slot + kCount));
    if (a[2]) {
        W32(a[2], R32(slot));
        W32(a[2] + 4, R32(slot + 4));
    }
    return 0;
}

HLE_STDCALL(D3DDevice_GetRasterStatus, 1) {
    constexpr int64_t kFrameMicroseconds = 16667;
    constexpr uint32_t kBlankLines = 45, kShownLines = 480;
    uint32_t shown = g_buffers[0] ? ((R32(g_buffers[0] + 0x10) >> 12) & 0xFFF) + 1 : kShownLines;
    uint32_t lines = shown + shown * kBlankLines / kShownLines;
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    int64_t into_frame = std::chrono::duration_cast<std::chrono::microseconds>(now).count() % kFrameMicroseconds;
    uint32_t line = uint32_t(into_frame * lines / kFrameMicroseconds);
    W32(a[0], line >= shown);
    W32(a[0] + 4, line < shown ? line : 0);
    return 0;
}

HLE_STDCALL(D3DDevice_SetBackBufferScale, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_bb_x = ArgF(a, 0);
    g_bb_y = ArgF(a, 1);
    return 0;
}

HLE_STDCALL(D3DDevice_SetFlickerFilter, 1) { return 0; }
HLE_STDCALL(D3DDevice_SetSoftDisplayFilter, 1) { return 0; }
namespace {
// The overlay shows a YUY2 or UYVY surface over the frame buffer, as movie players use it. The host converts it into a
// linear A8R8G8B8 surface and presents that until the overlay is turned off.
constexpr uint32_t kFmtLinA8R8G8B8 = 0x12;
constexpr uint32_t kFmtYuy2 = 0x24;
constexpr uint32_t kFmtUyvy = 0x25;
constexpr uint32_t kMaxOverlaySide = 4096;
uint32_t g_overlay = 0;
uint32_t g_overlay_size = 0;
bool g_overlay_on = false;

uint32_t ClampByte(int v) { return uint32_t(std::clamp(v, 0, 255)); }

uint32_t YuvToArgb(int y, int u, int v) {
    int c = 298 * (y - 16) + 128;
    int d = u - 128;
    int e = v - 128;
    uint32_t r = ClampByte((c + 409 * e) >> 8);
    uint32_t g = ClampByte((c - 100 * d - 208 * e) >> 8);
    uint32_t b = ClampByte((c + 516 * d) >> 8);
    return 0xFF000000u | r << 16 | g << 8 | b;
}

bool ConvertOverlay(uint32_t surface, uint32_t rect) {
    uint32_t fmt = (R32(surface + 12) >> 8) & 0xFF;
    uint32_t size = R32(surface + 16);
    if (fmt != kFmtYuy2 && fmt != kFmtUyvy) return false;
    uint32_t x0 = R32(rect) & ~1u;
    uint32_t y0 = R32(rect + 4);
    uint32_t w = (R32(rect + 8) - x0) & ~1u;
    uint32_t h = R32(rect + 12) - y0;
    if (!w || !h || w > kMaxOverlaySide || h > kMaxOverlaySide) return false;
    if (g_overlay_size != (w | h << 16)) {
        g_overlay = NewSurface(w, h, kFmtLinA8R8G8B8, 4);
        g_overlay_size = w | h << 16;
    }
    uint32_t src_pitch = (((size >> 24) & 0xFF) + 1) * 64;
    uint32_t dst_pitch = (w * 4 + 63) & ~63u;
    const uint8_t* src = static_cast<const uint8_t*>(HostPtr(mem::VirtualFromPhysical(R32(surface + 4))));
    uint8_t* dst = static_cast<uint8_t*>(HostPtr(mem::VirtualFromPhysical(R32(g_overlay + 4))));
    // YUY2: Y0 U Y1 V, UYVY: U Y0 V Y1
    int luma = fmt == kFmtUyvy ? 1 : 0;
    int chroma = 1 - luma;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* in = src + (y0 + y) * src_pitch + x0 * 2;
        uint32_t* out = reinterpret_cast<uint32_t*>(dst + y * dst_pitch);
        for (uint32_t x = 0; x < w; x += 2, in += 4) {
            out[x] = YuvToArgb(in[luma], in[chroma], in[chroma + 2]);
            out[x + 1] = YuvToArgb(in[luma + 2], in[chroma], in[chroma + 2]);
        }
    }
    gpu::MarkDirty(g_overlay);
    return true;
}
}  // namespace

HLE_STDCALL(D3DDevice_UpdateOverlay, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if constexpr (XDK_CDevice_OverlayFlip != xdk::kUnknown && XDK_CDevice_VBlankCount != xdk::kUnknown)
        SetDev(XDK_CDevice_OverlayFlip, Dev(XDK_CDevice_VBlankCount));
    if constexpr (XDK_CDevice_OverlaySurface != xdk::kUnknown)
        SetDev(XDK_CDevice_OverlaySurface, a[0]);
    if (!a[0] || !a[1] || !ConvertOverlay(a[0], a[1])) return 0;
    g_overlay_on = true;
    if (g_backend) g_backend->Present(SurfaceOf(g_overlay), {});
    return 0;
}
HLE_STDCALL(D3DDevice_EnableOverlay, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_overlay_on = false;
    return 0;
}
// the front buffer, read back at the guest size, is kept for the next instance after a quick reboot, which may
// fade from it at its first frames
HLE_STDCALL(D3DDevice_PersistDisplay, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t front = g_buffers[0], size = R32(front + 0x10);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64, height = (size >> 12 & 0xFFF) + 1, bytes = pitch * height;
    uint32_t data = mem::VirtualFromPhysical(R32(front + 4));
    if (g_backend) g_backend->Sync(data, bytes);
    kernel::SavePersistedDisplay(R32(front), R32(front + 0xC), size, HostPtr(data), bytes);
    LOGI("d3d: PersistDisplay, %u bytes", bytes);
    return 0;
}
HLE_STDCALL(D3DDevice_FlushVertexCache, 0) { return 0; }

HLE_STDCALL(D3DDevice_SetGammaRamp, 2) {
    uint8_t ramp[768];
    std::memcpy(ramp, HostPtr(a[1]), 768);
    if (g_backend) g_backend->SetGamma(ramp);
    return 0;
}

// (miniport, ramp): the vertical blank's own load, which an inlined SetGammaRamp may call at once
HLE_STDCALL(CMiniport_LoadGammaRamp, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->SetGamma(static_cast<const uint8_t*>(HostPtr(a[1])));
    return 0;
}

// targets and presentation

HLE_STDCALL(D3DDevice_SetRenderTarget, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    uint32_t rt = a[0] ? a[0] : Dev(kDevRenderTarget), zs = a[1];
    AddRef(ctx, rt);
    uint32_t old_rt = Dev(kDevRenderTarget), old_zs = Dev(kDevDepth);
    SetDev(kDevRenderTarget, rt);
    SetDev(kDevDepth, zs);
    g_device_rt = rt;
    g_device_zs = zs;
    AddRef(ctx, zs);
    Release(ctx, old_rt);
    Release(ctx, old_zs);
    Set(g_state.rt, SurfaceOf(rt));
    Set(g_state.zs, SurfaceOf(zs));
    UpdateSuperSample();
    UpdateRasterDomain();
    // SetRenderTarget resets the viewport to the whole target and clears active scissor rects (CI-8)
    uint32_t w, h;
    gpu::SurfaceSize(g_state.rt, w, h);
    Set(g_state.viewport, {0, 0, w, h, 0.0f, 1.0f});
    Set(g_state.scissor_count, 0);
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_GetBackBuffer2, 1) {
    int32_t i = int32_t(a[0]);
    uint32_t s = i < 0 ? g_buffers[0] : g_buffers[std::min<uint32_t>(uint32_t(i) + 1, g_buffer_count - 1)];
    CallerRef(s);
    return s;
}

// XDK 3911: (index, type, out), returns an HRESULT
HLE_STDCALL(D3DDevice_GetBackBuffer, 3) {
    int32_t i = int32_t(a[0]);
    uint32_t s = i < 0 ? g_buffers[0] : g_buffers[std::min<uint32_t>(uint32_t(i) + 1, g_buffer_count - 1)];
    if (s) CallerRef(s);
    W32(a[2], s);
    return 0;
}

HLE_STDCALL(D3DDevice_GetRenderTarget2, 0) {
    uint32_t s = Dev(kDevRenderTarget);
    if (s) CallerRef(s);
    return s;
}

HLE_STDCALL(D3DDevice_GetDepthStencilSurface2, 0) {
    uint32_t s = Dev(kDevDepth);
    if (s) CallerRef(s);
    return s;
}

// XDK 3911: (out), D3DERR_NOTFOUND without a depth buffer
HLE_STDCALL(D3DDevice_GetDepthStencilSurface, 1) {
    uint32_t s = Dev(kDevDepth);
    if (s) CallerRef(s);
    W32(a[0], s);
    return s ? 0 : 0x88760866u;
}

namespace {
std::atomic<uint32_t> g_presents{0};
}  // namespace

HLE_STDCALL(D3DDevice_Swap, 1) {
    video_trace::PresentEvent("swap_begin", R32(ctx.esp));
    app::SplashFirstFrame();
    // handed over from the previous instance: the window opens on the second frame, the first picture with
    // anything drawn over it right after
    if (app::HandingOver() && g_presents >= 2) {
        {
            std::lock_guard<std::recursive_mutex> lock(g_lock);
            if (g_backend) g_backend->Flush();
        }
        app::FinishHandover();
    }
    app::WaitForFocus();
    const bool traceRender = video_trace::RenderEnabled();
    const auto lockStart = traceRender ? video_trace::Now() : 0;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const auto locked = traceRender ? video_trace::Now() : 0;
    Walk(Dev(kDevPush));
    g_presents++;
    input::AdvanceFrame();
    LOG_FIRST(8, "d3d: Swap %u", g_presents.load());
    // the kept display is shown until the title presents its own
    kernel::SetSavedDataAddress(0);
    // the ramp an inlined SetGammaRamp left for the vertical blank that shows this swap
    if (g_backend && XDK_CDevice_GammaPending != xdk::kUnknown && XDK_CDevice_GammaRamps != xdk::kUnknown) {
        // the slot an inlined SetGammaRamp writes does not always match this swap's parity, so take
        // whichever slot is pending, the one for this swap last
        uint32_t cur = Dev(kDevSwapCount) & 1;
        for (uint32_t k = 0; k < 2; k++) {
            uint32_t i = (cur + 1 + k) & 1;
            if (Dev(XDK_CDevice_GammaPending + i * 4) == 1) {
                SetDev(XDK_CDevice_GammaPending + i * 4, 0);
                g_backend->SetGamma(static_cast<const uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps + i * 0x300)));
            }
        }
    }
    if (g_backend) {
        auto prompts = app::kGame.take_button_prompts
            ? app::kGame.take_button_prompts() : std::vector<app::ButtonPrompt>{};
        g_backend->Present(SurfaceOf(g_overlay_on ? g_overlay : g_buffers[1]), std::move(prompts));
    }
    video_trace::PresentEvent("pace_begin", g_presents.load());
    app::Pace();
    video_trace::PresentEvent("pace_end", g_presents.load());
    // like the XDK, the surfaces stay put and their memory rotates: titles keep back buffer pointers and copy its data
    uint32_t last = g_buffers[g_buffer_count - 1], data = R32(last + 4), lk = R32(last + 8);
    for (uint32_t i = g_buffer_count - 1; i > 0; i--) {
        W32(g_buffers[i] + 4, R32(g_buffers[i - 1] + 4));
        W32(g_buffers[i] + 8, R32(g_buffers[i - 1] + 8));
    }
    W32(g_buffers[0] + 4, data);
    W32(g_buffers[0] + 8, lk);
    Set(g_state.rt, SurfaceOf(Dev(kDevRenderTarget)));
    uint32_t n = Dev(kDevSwapCount) + 1;
    SetDev(kDevSwapCount, n);
    if (traceRender) video_trace::RenderEvent("swap_lock", g_presents.load(),
                                             locked - lockStart, video_trace::Now() - locked);
    return n;
}

static void SyncTargetsFromGuest() {
    uint32_t guest_rt = Dev(kDevRenderTarget);
    uint32_t guest_zs = Dev(kDevDepth);
    if (guest_rt == g_device_rt && guest_zs == g_device_zs) return;
    g_device_rt = guest_rt;
    g_device_zs = guest_zs;
    Set(g_state.rt, SurfaceOf(guest_rt));
    Set(g_state.zs, SurfaceOf(guest_zs));
    UpdateSuperSample();
    UpdateRasterDomain();
    if (XDK_CDevice_Viewport != xdk::kUnknown) {
        uint32_t p = kDevice + XDK_CDevice_Viewport;
        uint32_t vw = R32(p + 8), vh = R32(p + 12);
        if (vw > 0 && vw <= 4096 && vh > 0 && vh <= 4096) {
            Set(g_state.viewport, {R32(p), R32(p + 4), vw, vh, GF(p + 16), GF(p + 20)});
        } else {
            uint32_t w = 0, h = 0;
            gpu::SurfaceSize(g_state.rt.data ? g_state.rt : g_state.zs, w, h);
            Set(g_state.viewport, {0, 0, w, h, 0.0f, 1.0f});
        }
    } else {
        uint32_t w = 0, h = 0;
        gpu::SurfaceSize(g_state.rt.data ? g_state.rt : g_state.zs, w, h);
        Set(g_state.viewport, {0, 0, w, h, 0.0f, 1.0f});
    }
    UpdateViewportConstants();
}

HLE_STDCALL(D3DDevice_Clear, 6) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    SyncTargetsFromGuest();
    const uint8_t* rects = a[0] && a[1] ? static_cast<const uint8_t*>(HostPtr(a[1])) : nullptr;
    if (g_backend) g_backend->Clear(g_state, a[0], rects, a[2], a[3], ArgF(a, 4), a[5]);
    return 0;
}

HLE_STDCALL(D3DDevice_CopyRects, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) {
        g_backend->Copy(SurfaceOf(a[0]), SurfaceOf(a[3]), a[2], a[1], a[4]);
        if (app::kGame.ordered_copy_caller && R32(ctx.esp) == app::kGame.ordered_copy_caller)
            g_backend->Flush();
    }
    return 0;
}

HLE_STDCALL(D3DDevice_SetViewport, 1) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint32_t v = a[0];
        if (v) Set(g_state.viewport, {R32(v), R32(v + 4), R32(v + 8), R32(v + 12), GF(v + 16), GF(v + 20)});
        Set(g_state.scissor_count, 0);
        UpdateViewportConstants();
    }
    if (HAS(D3D_UpdateProjectionViewport)) GUEST_CALL(D3D_UpdateProjectionViewport, ctx, {});
    return 0;
}

HLE_STDCALL(D3DDevice_SetScissors, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Set(g_state.scissor_count, std::min<uint32_t>(a[0], 8));
    for (uint32_t i = 0; i < g_state.scissor_count * 4; i++) Set(g_state.scissors[i], R32(a[2] + i * 4));
    return 0;
}

HLE_STDCALL(D3DDevice_SetScreenSpaceOffset, 2) {
    Set(g_state.ss_offset_x, ArgF(a, 0));
    Set(g_state.ss_offset_y, ArgF(a, 1));
    UpdateViewportConstants();
    return 0;
}

// Render states. An inlined draw can still be queued in the scratch push
// buffer when the title restores its previous blend, depth and texture states.
// Consume it before changing either the GPU state or the deferred guest table.

HLE_FASTCALL(D3DDevice_SetRenderState_Simple, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_walk) Walk(Dev(kDevPush));
    uint32_t method = a[0] & 0x1FFC, value = a[1];
    if (!GraphicsPointMethod(method, value, false) && !GraphicsOutputMethod(method, value) && !GraphicsTestMethod(method, value)) Set(g_state.simple[method >> 2], value);
    return 0;
}

HLE_STDCALL(D3DDevice_SetRenderStateNotInline, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_walk) Walk(Dev(kDevPush));
    uint32_t rs = a[0], v = a[1];
    if (rs < gpu::kRsDeferredFirst) {
        uint32_t method = R32(kSimpleEncode + rs * 4) & 0x1FFC;
        Set(g_state.simple[method >> 2], v);
        W32(kRenderState + rs * 4, v);  // titles read their states back from the library's table
    } else if (rs == gpu::kRsMultiSampleRenderTargetMode) {
        SetRenderTargetMode(v);
    } else if (rs < gpu::kRsMax) {
        SetComplex(rs, v);
        if (rs == gpu::kRsPointSize) Set(g_state.simple[gpu::kMPointSize >> 2], 0u);
        if (rs == gpu::kRsPointSpriteEnable) Set(g_state.simple[gpu::kMPointSprite >> 2], 0u);
        if (rs == gpu::kRsPointScaleEnable) Set(g_state.simple[gpu::kMPointParams >> 2], 0u);
    }
    return 0;
}

#define COMPLEX_STATE(name, rs)                       \
    HLE_STDCALL(D3DDevice_SetRenderState_##name, 1) { \
        SetComplex(rs, a[0]);                         \
        return 0;                                     \
    }
COMPLEX_STATE(PSTextureModes, gpu::kRsPsTextureModes)
COMPLEX_STATE(VertexBlend, gpu::kRsVertexBlend)
COMPLEX_STATE(FogColor, gpu::kRsFogColor)
COMPLEX_STATE(FillMode, gpu::kRsFillMode)
COMPLEX_STATE(BackFillMode, gpu::kRsBackFillMode)
COMPLEX_STATE(TwoSidedLighting, gpu::kRsTwoSidedLighting)
COMPLEX_STATE(NormalizeNormals, gpu::kRsNormalizeNormals)
COMPLEX_STATE(ZEnable, gpu::kRsZEnable)
COMPLEX_STATE(StencilEnable, gpu::kRsStencilEnable)
COMPLEX_STATE(StencilFail, gpu::kRsStencilFail)
COMPLEX_STATE(FrontFace, gpu::kRsFrontFace)
COMPLEX_STATE(CullMode, gpu::kRsCullMode)
COMPLEX_STATE(TextureFactor, gpu::kRsTextureFactor)
COMPLEX_STATE(LogicOp, gpu::kRsLogicOp)
COMPLEX_STATE(EdgeAntiAlias, gpu::kRsEdgeAntiAlias)
COMPLEX_STATE(MultiSampleAntiAlias, gpu::kRsMultiSampleAntiAlias)
COMPLEX_STATE(MultiSampleMask, gpu::kRsMultiSampleMask)
COMPLEX_STATE(MultiSampleMode, gpu::kRsMultiSampleMode)
HLE_STDCALL(D3DDevice_SetRenderState_MultiSampleRenderTargetMode, 1) {
    SetRenderTargetMode(a[0]);
    return 0;
}
COMPLEX_STATE(ShadowFunc, gpu::kRsShadowFunc)
COMPLEX_STATE(LineWidth, gpu::kRsLineWidth)
COMPLEX_STATE(SampleAlpha, gpu::kRsSampleAlpha)
COMPLEX_STATE(Dxt1NoiseEnable, gpu::kRsDxt1NoiseEnable)
COMPLEX_STATE(YuvEnable, gpu::kRsYuvEnable)
COMPLEX_STATE(OcclusionCullEnable, gpu::kRsOcclusionCullEnable)
COMPLEX_STATE(StencilCullEnable, gpu::kRsStencilCullEnable)
COMPLEX_STATE(RopZCmpAlwaysRead, gpu::kRsRopZCmpAlwaysRead)
COMPLEX_STATE(RopZRead, gpu::kRsRopZRead)
COMPLEX_STATE(DoNotCullUncompressed, gpu::kRsDoNotCullUncompressed)

HLE_STDCALL(D3DDevice_SetTextureState_TexCoordIndex, 2) {
    SetComplexTexture(a[0], gpu::kTssTexCoordIndex, a[1]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BumpEnv, 3) {
    if (a[1] >= gpu::kTssBumpEnvMat00 && a[1] <= gpu::kTssBumpEnvLOffset) SetComplexTexture(a[0], a[1], a[2]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BorderColor, 2) {
    SetComplexTexture(a[0], gpu::kTssBorderColor, a[1]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_ColorKeyColor, 2) {
    SetComplexTexture(a[0], gpu::kTssColorKeyColor, a[1]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureStageStateNotInline, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_walk) Walk(Dev(kDevPush));
    uint32_t stage = a[0] & 3, guest = a[1], v = a[2];
    if (guest < gpu::kTssCount) {
        Set(g_state.tss[stage][HostTss(guest)], v);
        if constexpr (HAS_D3D_DeferredTextureState && kStageStates != xdk::kUnknown)
            W32(kTextureState + (stage * kStageStates + guest) * 4, v);
    }
    return 0;
}

// the XDK's transform types: view 0, projection 1, texture 2-5, world 6-9; the renderer keeps Direct3D 8's numbers
// (view 2, projection 3, texture 16, world 256). The device copy is what GetTransform reads.
HLE_STDCALL(D3DDevice_SetTransform, 2) {
    uint32_t t = a[0];
    if (t >= 10) return 0;
    std::memcpy(HostPtr(kDevice + kDevTransforms + t * 64), HostPtr(a[1]), 64);
    uint32_t pc = t < 2 ? t + 2 : t < 6 ? t + 14 : t + 250;
    Load(g_state.transforms[pc], a[1]);
    if (t == 1 && HAS(D3D_UpdateProjectionViewport)) GUEST_CALL(D3D_UpdateProjectionViewport, ctx, {});
    return 0;
}

namespace {
float ProjectionFarW(const float* m) {
    if (m[10] == m[11] || m[10] == 0) return 1.0f;
    return (m[15] - m[14]) / (m[10] - m[11]) * m[11] + m[15];
}
}  // namespace

HLE_STDCALL(D3DDevice_GetProjectionViewportMatrix, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const auto& v = g_state.viewport;
    float hw = v.w * 0.5f, hh = v.h * 0.5f;
    const float scale[4][4] = {{hw, 0, 0, 0},
                               {0, -hh, 0, 0},
                               {0, 0, (v.max_z - v.min_z) * g_state.zscale, 0},
                               {hw, hh, v.min_z * g_state.zscale, 1}};
    const float* p = g_state.transforms[3].data();
    float w_scale = g_state.rs[gpu::kRsZEnable] == 2 ? (1.0f / ProjectionFarW(p)) * g_state.zscale : 1.0f;
    float out[16];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            float sum = 0;
            for (int k = 0; k < 4; k++) sum += p[r * 4 + k] * scale[k][c];
            out[r * 4 + c] = sum * w_scale;
        }
    }
    std::memcpy(HostPtr(a[0]), out, sizeof(out));
    return 0;
}

HLE_STDCALL(D3DDevice_SetMaterial, 1) {
    Load(g_state.material, a[0]);
    return 0;
}

// the XDK keeps its own light lists, the renderer gets a copy
HLE_WRAP(D3DDevice_SetLight, 2) {
    uint32_t i = a[0], l = a[1];
    if (i < 8 && l) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        Load(g_state.lights[i], l);
    }
}
HLE_WRAP(D3DDevice_LightEnable, 2) {
    uint32_t i = a[0], on = a[1];
    if (i < 8) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        Set(g_state.light_enable, on ? g_state.light_enable | 1u << i : g_state.light_enable & ~(1u << i));
    }
}

// resources in use

HLE_STDCALL(D3DDevice_SetTexture, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    uint32_t stage = a[0] & 3, tex = a[1];
    uint32_t old = Dev(kDevTextures + stage * 4);
    AddRef(ctx, tex);
    SetDev(kDevTextures + stage * 4, tex);
    g_device_textures[stage] = tex;
    Release(ctx, old);
    Set(g_state.textures[stage], tex);
    W32(kDirtyFlags, R32(kDirtyFlags) | XDK_DirtyFlags_Texture);
    return 0;
}

// SetPalette(stage, palette): the colours a P8 texture of the stage looks up
HLE_STDCALL(D3DDevice_SetPalette, 2) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Palettes));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    uint32_t stage = a[0] & 3, pal = a[1];
    uint32_t old = Dev(kDevPalettes + stage * 4);
    AddRef(ctx, pal);
    SetDev(kDevPalettes + stage * 4, pal);
    g_device_palettes[stage] = pal;
    Release(ctx, old);
    Set(g_state.palettes[stage], pal);
    return 0;
}

// SwitchTexture(method, data, format), fastcall: a swizzled texture of the bound one's shape replaces it. It is
// bound through a header of the stage's own holding the bound texture's fields with the new data and format.
HLE_FASTCALL(D3DDevice_SwitchTexture, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    static uint32_t headers[4];
    // texture methods from 0x1B00, 0x40 per stage
    uint32_t stage = (((a[0] & 0x1FFC) - 0x1B00) >> 6) & 3, cur = g_state.textures[stage];
    uint32_t& h = headers[stage];
    if (!h) h = mem::AllocSystem(20);
    if (cur && cur != h) std::memcpy(HostPtr(h), HostPtr(cur), 20);
    W32(h + 4, a[1]);
    W32(h + 12, a[2]);
    Set(g_state.textures[stage], h);
    return 0;
}

HLE_STDCALL(D3DDevice_SetStreamSource, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t n = a[0] & 15, vb = a[1], stride = a[2];
    uint32_t old = R32(kStreams + n * kStreamSize + XDK_Stream_Buffer);
    AddRef(ctx, vb);
    W32(kStreams + n * kStreamSize + XDK_Stream_Stride, stride);
    W32(kStreams + n * kStreamSize + XDK_Stream_Buffer, vb);
    // SetStreamSource stamps the outgoing buffer with the GPU time before
    // dropping its internal reference. Guest dynamic buffer pools poll this
    // field with IsFencePending before overwriting the vertex data.
    if (old && g_backend) W32(old + 8, g_backend->Fence());
    Release(ctx, old);
    Set(g_state.streams[n], {vb, stride});
    return 0;
}

HLE_STDCALL(D3DDevice_SetIndices, 2) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_IndexData));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t ib = a[0];
    uint32_t old = Dev(kDevIndexBuffer);
    AddRef(ctx, ib);
    W32(kIndexData, ib ? R32(ib + 4) : 0);
    SetDev(kDevIndexBuffer, ib);
    SetDev(kDevBaseVertex, a[1]);
    Release(ctx, old);
    Set(g_state.index_buffer, ib);
    Set(g_state.index_data, ib ? R32(ib + 4) : 0);
    Set(g_state.base_vertex, a[1]);
    return 0;
}

// shaders

#if defined(XDK_VertexShader_GuestHeap) && XDK_VertexShader_GuestHeap == 1
X86_EXTERN_FUNC(GUEST_ORIG(D3DDevice_CreateVertexShader));
X86_EXTERN_FUNC(GUEST_ORIG(D3DDevice_DeleteVertexShader));
#endif

HLE_STDCALL(D3DDevice_CreateVertexShader, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t decl = a[0], func = a[1], out = a[2];
    auto vs = std::make_shared<gpu::VertexShader>();
    if (decl) {
        for (uint32_t i = 0; i < 1024; i++) {
            uint32_t t = R32(decl + i * 4);
            vs->decl.push_back(t);
            if (t == 0xFFFFFFFF) break;
        }
    }
    if (func) {
        uint32_t hdr = R32(func);
        vs->program_type = hdr & 0xFFFF;
        uint32_t n = hdr >> 16;
        for (uint32_t i = 0; i < n * 4; i++) vs->program.push_back(R32(func + 4 + i * 4));
    }
    gpu::ParseDeclaration(*vs);
#if defined(XDK_VertexShader_GuestHeap) && XDK_VertexShader_GuestHeap == 1
    // The title can release this record through an inlined XDK destructor.
    // Allocate and initialize it through the same guest heap that releases it.
    uint32_t stack = ctx.esp;
    GUEST_ORIG(D3DDevice_CreateVertexShader)(ctx, kernel::g_base);
    ctx.esp = stack;
    if (int32_t(ctx.eax) < 0) return ctx.eax;
    vs->handle = R32(out);
#else
    // guest object fields titles read: they size their program slots from the instruction count
    uint32_t rec = mem::AllocSystem(32, 16);
    if (!rec) return 0x8007000E;
    W32(rec, 1);
    W32(rec + 8, uint32_t(vs->program.size() / 4));
    W32(rec + 0x10, uint32_t(vs->program.size() / 4));  // XDK 3911 layout
    vs->handle = rec | 1;
#endif
    g_vs[vs->handle] = vs;
    W32(out, vs->handle);
    LOG_FIRST(64, "d3d: vertex shader %08X, %zu decl tokens, %zu instructions, type %X", vs->handle, vs->decl.size(),
              vs->program.size() / 4, vs->program_type);
    return 0;
}

HLE_STDCALL(D3DDevice_DeleteVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
#if defined(XDK_VertexShader_GuestHeap) && XDK_VertexShader_GuestHeap == 1
    uint32_t handle = a[0], stack = ctx.esp;
    if (R32(handle & ~1u) == 1) g_vs.erase(handle);
    GUEST_ORIG(D3DDevice_DeleteVertexShader)(ctx, kernel::g_base);
    ctx.esp = stack;
#else
    auto it = g_vs.find(a[0]);
    if (it != g_vs.end()) {
        mem::FreeSystem(a[0] & ~1u);
        g_vs.erase(it);
    }
#endif
    return 0;
}

// (handle, data, size in and out): the program as it was given, the size alone without data or room
HLE_STDCALL(D3DDevice_GetVertexShaderFunction, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    uint32_t words = it == g_vs.end() ? 0 : uint32_t(it->second->program.size());
    uint32_t need = words ? 4 + words * 4 : 0, room = R32(a[2]);
    W32(a[2], need);
    if (need > room) return a[1] ? 0x88760867 : 0;  // D3DERR_MOREDATA
    if (!a[1] || !need) return 0;
    W32(a[1], it->second->program_type | words / 4 << 16);
    for (uint32_t i = 0; i < words; i++) W32(a[1] + 4 + i * 4, it->second->program[i]);
    return 0;
}

static void SetVertexShaderHandle(uint32_t h) {
    // Guest GetVertexShader reads the public handle (including FVF values),
    // not the internal shader object stored in CDevice_VertexShader.
    if (XDK_CDevice_VertexShaderHandle != xdk::kUnknown) SetDev(XDK_CDevice_VertexShaderHandle, h);
    Set(g_state.vs_handle, h);
}

namespace {
// D3DVSDE registers of the colours and the FVF bits of the front two (G-19)
constexpr uint32_t kRegDiffuse = 3, kRegSpecular = 4, kRegBackDiffuse = 7, kRegBackSpecular = 8;
constexpr uint32_t kFvfDiffuse = 0x40, kFvfSpecular = 0x80;

void ResetAbsentColours(uint32_t handle, const gpu::VertexShader* vs) {
    bool fvf = !(handle & 1);
    if (!fvf && (!vs || !vs->program.empty())) return;
    auto has = [&](uint32_t reg, uint32_t fvf_bit) {
        return fvf ? (handle & fvf_bit) != 0 : vs->inputs[reg].stream >= 0;
    };
    if (!has(kRegDiffuse, kFvfDiffuse)) Set(g_state.attr[kRegDiffuse], {1, 1, 1, 1});
    if (!has(kRegSpecular, kFvfSpecular)) Set(g_state.attr[kRegSpecular], {0, 0, 0, 0});
    if (!has(kRegBackDiffuse, 0)) Set(g_state.attr[kRegBackDiffuse], {1, 1, 1, 1});
    if (!has(kRegBackSpecular, 0)) Set(g_state.attr[kRegBackSpecular], {0, 0, 0, 0});
}
}  // namespace

HLE_STDCALL(D3DDevice_SetVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if constexpr (HAS_D3D_Device && kDevPush != xdk::kUnknown) Walk(Dev(kDevPush));
    uint32_t h = a[0];
    if (std::getenv("XBE_VK_AUDIT_DIR")) LOG_FIRST(32, "vs-audit: Set %08X", h);
    SetVertexShaderHandle(h);
    Set(g_state.vs, nullptr);
    if (h & 1) {
        auto it = g_vs.find(h);
        if (it != g_vs.end()) {
            Set(g_state.vs, it->second);
            // constants declared with the shader load when it is selected
            for (auto& [reg, v] : it->second->constants)
                if (reg < kVscCount) {
                    Set(g_state.vsc[reg], v);
                    CentreVsConstant(reg);
                }
        } else {
            LOG_FIRST(8, "d3d: SetVertexShader with unknown handle %08X", h);
        }
    }
    ResetAbsentColours(h, g_state.vs.get());
    return 0;
}

// XDK 3911: (register -96..95, data, vector count), the library adds the 96
HLE_STDCALL(D3DDevice_SetVertexShaderConstant, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t reg = a[0] + 96, src = a[1], count = a[2];
    for (uint32_t i = 0; i < count && reg < kVscCount && i < kVscCount - reg; i++) {
        Load(g_state.vsc[reg + i], src + i * 16);
        CentreVsConstant(reg + i);
    }
    return 0;
}

// (handle, stream count, stream descriptors): binds per-stream buffer, stride and offset (G-20)
HLE_STDCALL(D3DDevice_SetVertexShaderInput, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if constexpr (HAS_D3D_Device && kDevPush != xdk::kUnknown) Walk(Dev(kDevPush));
    uint32_t handle = a[0], count = std::min(a[1], 16u), desc = a[2];
    if (handle) {
        SetVertexShaderHandle(handle);
        auto it = g_vs.find(handle);
        Set(g_state.vs, it != g_vs.end() ? it->second : nullptr);
        ResetAbsentColours(handle, g_state.vs.get());
    }
    for (uint32_t i = 0; i < count && desc; i++) {
        uint32_t vb = R32(desc + i * 12);
        uint32_t stride = R32(desc + i * 12 + 4);
        uint32_t offset = R32(desc + i * 12 + 8);
        Set(g_state.streams[i], {vb, stride, offset, 0, 0});
    }
    return 0;
}

// The counted variant defaults to ECX, EDX and one stack argument.
// An explicit two-argument ABI supplies a single four-DWORD vector.
HLE_ABI_(VertexConstant1FastAbi, VertexConstant1FastArgs, "D3DDevice_SetVertexShaderConstant1Fast",
         ::hle::Fastcall(1), VertexConstant1FastAbi::map.n == 2 || VertexConstant1FastAbi::map.n == 3)
HLE_BODY_(SetVertexConstant1Fast, GUEST(D3DDevice_SetVertexShaderConstant1Fast),
          VertexConstant1FastArgs, VertexConstant1FastAbi::map.pops) {
    const uint32_t reg = a[0], src = a[1];
    const uint32_t vectors = VertexConstant1FastAbi::map.n == 2 ? 1 : a[2] / 4;
    for (uint32_t i = 0; i < vectors && reg < kVscCount && i < kVscCount - reg; i++) {
        Load(g_state.vsc[reg + i], src + i * 16);
        CentreVsConstant(reg + i);
    }
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1, 0) {
    uint32_t reg = a[0];
    if (reg < kVscCount) {
        Load(g_state.vsc[reg], a[1]);
        CentreVsConstant(reg);
    }
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant4, 0) {
    uint32_t reg = a[0], src = a[1];
    for (uint32_t i = 0; i < 4 && reg + i < kVscCount; i++) {
        Load(g_state.vsc[reg + i], src + i * 16);
        CentreVsConstant(reg + i);
    }
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstantNotInlineFast, 1) {
    uint32_t reg = a[0], src = a[1], dwords = a[2];
    for (uint32_t i = 0; i < dwords / 4 && reg + i < kVscCount; i++) {
        Load(g_state.vsc[reg + i], src + i * 16);
        CentreVsConstant(reg + i);
    }
    return 0;
}

// Vertex program memory: Load writes instructions at a slot, Select runs the program that starts at one
namespace {
constexpr uint32_t kProgramSlots = 136;
constexpr uint32_t kInstructionDwords = 4;
constexpr uint32_t kLastInstruction = 1;  // bit 0 of an instruction's fourth dword
constexpr uint32_t kVertexProgramType = 0x2078;
constexpr uint32_t kInputRegisters = 16;

std::array<uint32_t, kProgramSlots * kInstructionDwords> g_program_memory{};
std::map<uint64_t, std::shared_ptr<gpu::VertexShader>> g_selected;  // kept alive, the render thread keys by pointer

// NV097 program uploads share instruction memory with LoadVertexShader.
// Each packet may restart at B00, but the load slot advances across packets.
uint32_t g_program_load = 0;
std::shared_ptr<gpu::VertexShader> SelectedShader(uint32_t handle, uint32_t slot);

bool ProgramMethod(uint32_t method, uint32_t value) {
    if (method == 0x1E9C) {
        g_program_load = value;
        return true;
    }
    if (method == 0x1EA0) {  // a title's own program start, as SelectVertexShader(0, slot)
        if ((g_state.vs_handle & 1) && g_state.vs) Set(g_state.vs, SelectedShader(0, value));
        return true;
    }
    if (method < 0xB00 || method >= kVscMethod) return false;
    if (g_program_load < kProgramSlots) {
        const uint32_t component = (method / 4) % kInstructionDwords;
        g_program_memory[g_program_load * kInstructionDwords + component] = value;
        if (component + 1 == kInstructionDwords) ++g_program_load;
    }
    return true;
}

void StoreProgram(uint32_t slot, const std::vector<uint32_t>& words) {
    if (slot >= kProgramSlots) return;
    size_t room = g_program_memory.size() - slot * kInstructionDwords;
    std::copy_n(words.begin(), std::min(words.size(), room), g_program_memory.begin() + slot * kInstructionDwords);
}

// the instructions from slot to the last one
std::vector<uint32_t> ProgramAt(uint32_t slot) {
    std::vector<uint32_t> program;
    for (; slot < kProgramSlots; slot++) {
        const uint32_t* insn = &g_program_memory[slot * kInstructionDwords];
        program.insert(program.end(), insn, insn + kInstructionDwords);
        if (insn[3] & kLastInstruction) break;
    }
    return program;
}

// one shader object per program and input layout; handle 0 keeps the bound shader's inputs
std::shared_ptr<gpu::VertexShader> SelectedShader(uint32_t handle, uint32_t slot) {
    gpu::VertexShader vs;
    vs.program = ProgramAt(slot);
    vs.program_type = kVertexProgramType;
    if (handle) {
        auto it = g_vs.find(handle);
        if (it == g_vs.end()) return nullptr;
        vs.inputs = it->second->inputs;
        vs.stream_stride = it->second->stream_stride;
    } else {
        vs.inputs = g_state.vs->inputs;
        vs.stream_stride = g_state.vs->stream_stride;
    }
    uint64_t key = gpu::Hash(vs.program.data(), vs.program.size() * 4);
    key = gpu::Hash(vs.inputs.data(), sizeof(vs.inputs), key);
    key = gpu::Hash(vs.stream_stride.data(), sizeof(vs.stream_stride), key);
    auto& kept = g_selected[key];
    if (!kept) kept = std::make_shared<gpu::VertexShader>(std::move(vs));
    return kept;
}
}  // namespace

// (handle, slot): the program a shader was made with, stored at the slot
HLE_STDCALL(D3DDevice_LoadVertexShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it == g_vs.end()) {
        LOG_FIRST(8, "d3d: LoadVertexShader with unknown handle %08X", a[0]);
        return 0;
    }
    if (std::getenv("XBE_VK_AUDIT_DIR")) LOG_FIRST(32, "vs-audit: Load %08X slot %u insns %zu", a[0], a[1], it->second->program.size() / 4);
    StoreProgram(a[1], it->second->program);
    return 0;
}

// (handle, slot): the program at the slot runs with the handle's inputs; handle 0 only moves the start
HLE_STDCALL(D3DDevice_SelectVertexShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    uint32_t handle = a[0];
    if (std::getenv("XBE_VK_AUDIT_DIR")) LOG_FIRST(64, "vs-audit: Select %08X slot %u", handle, a[1]);
    bool program_bound = (g_state.vs_handle & 1) && g_state.vs;
    if (!handle && !program_bound) {
        LOG_FIRST(8, "d3d: SelectVertexShader at slot %u without a bound vertex shader", a[1]);
        return 0;
    }
    if (a[1] >= kProgramSlots || (handle && g_vs.find(handle) == g_vs.end())) return 0x8876086Cu;
    Set(g_state.vs, SelectedShader(handle, a[1]));
    if (handle) SetVertexShaderHandle(handle);
    return 0;
}
HLE_STDCALL(D3DDevice_SetShaderConstantMode, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_own_constants = a[0] & 0x10;  // D3DSCM_NORESERVEDCONSTANTS
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_CreatePixelShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto ps = std::make_shared<gpu::PixelShader>();
    std::memcpy(ps->def, HostPtr(a[0]), sizeof(ps->def));
    uint32_t rec = mem::AllocSystem(16, 16);
    ps->handle = rec;
    g_ps[rec] = ps;
    W32(a[1], rec);
    return 0;
}

HLE_STDCALL(D3DDevice_DeletePixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_ps.erase(a[0])) mem::FreeSystem(a[0]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if constexpr (HAS_D3D_Device && kDevPush != xdk::kUnknown) Walk(Dev(kDevPush));
    // Keep guest GetPixelShader in sync across save/restore and unbind.
    if constexpr (HAS_D3D_Device && XDK_CDevice_PixelShader != xdk::kUnknown) SetDev(XDK_CDevice_PixelShader, a[0]);
    Set(g_state.ps, nullptr);
    if (!a[0]) {
        Set(g_state.simple[gpu::kMPsCombinerCount >> 2], 0);  // back to the fixed function stages
        return 0;
    }
    auto it = g_ps.find(a[0]);
    if (it != g_ps.end()) {
        Set(g_state.ps, it->second);
    } else if (XDK_PixelShader_Definition != xdk::kUnknown) {
        // made by library code the title inlined: the object points at its definition, handles are reused
        static std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> made;
        const void* def = HostPtr(R32(a[0] + XDK_PixelShader_Definition));
        auto& ps = made[a[0]];
        if (!ps || std::memcmp(ps->def, def, sizeof(ps->def))) {
            ps = std::make_shared<gpu::PixelShader>();
            ps->handle = a[0];
            std::memcpy(ps->def, def, sizeof(ps->def));
        }
        Set(g_state.ps, ps);
    } else {
        LOG_FIRST(8, "d3d: SetPixelShader with unknown handle %08X", a[0]);
        return 0;
    }
    // the definition loads the combiner state like the XDK pushes it
    const uint32_t* d = g_state.ps->def;
    auto put = [](uint32_t method, uint32_t v) { Set(g_state.simple[method >> 2], v); };
    for (int i = 0; i < 8; i++) {
        put(gpu::kMPsAlphaInputs + i * 4, d[0 + i]);
        put(gpu::kMPsConstant0 + i * 4, d[10 + i]);
        put(gpu::kMPsConstant1 + i * 4, d[18 + i]);
        put(gpu::kMPsAlphaOutputs + i * 4, d[26 + i]);
        put(gpu::kMPsRgbInputs + i * 4, d[34 + i]);
        put(gpu::kMPsRgbOutputs + i * 4, d[45 + i]);
    }
    put(gpu::kMPsFinalAbcd, d[8]);
    put(gpu::kMPsFinalEfgh, d[9]);
    put(gpu::kMPsCompareMode, d[42]);
    put(gpu::kMPsFinalConstant0, d[43]);
    put(gpu::kMPsFinalConstant1, d[44]);
    put(gpu::kMPsCombinerCount, d[53]);
    put(gpu::kMPsDotMapping, d[55]);
    put(gpu::kMPsInputTexture, d[56]);
    SetComplex(gpu::kRsPsTextureModes, d[54]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShaderConstant, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t reg = a[0], src = a[1], n = a[2];
    for (uint32_t i = 0; i < n && reg + i < 16; i++) Load(g_state.psc[reg + i], src + i * 16);
    gpu::ApplyPixelConstants(g_state_data, reg, n);
    // what it may write: the combiner constants, eight at kMPsConstant0 then eight at kMPsConstant1, and the final two
    g_state.Mark(&g_state.simple[gpu::kMPsConstant0 >> 2], gpu::kMPsConstant1 + 8 * 4 - gpu::kMPsConstant0);
    g_state.Mark(&g_state.simple[gpu::kMPsFinalConstant0 >> 2], gpu::kMPsFinalConstant1 + 4 - gpu::kMPsFinalConstant0);
    return 0;
}

// drawing

uint32_t d3d::ExchangeWorldAnisotropy(uint32_t level) {
    return std::exchange(g_world_anisotropy, level);
}

void d3d::SharpenWorld(uint32_t percent, bool smaa) {
    if (!percent && !smaa) return;
    std::lock_guard lock(g_lock);
    if (g_backend) g_backend->Sharpen(SurfaceOf(g_buffers[1]), percent, smaa);
}

bool d3d::ExchangeGuestScreenSpace(bool enabled) {
    const bool previous = g_draw_guest_screen;
    g_draw_guest_screen = enabled;
    return previous;
}

float d3d::ExchangeDrawHorizontalScale(float scale) {
    const float previous = g_draw_horizontal_scale;
    g_draw_horizontal_scale = scale;
    return previous;
}

static void SubmitDraw(uint32_t primitive, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (!g_backend) return;
    SyncTargetsFromGuest();
    if (g_state.draw_guest_screen != g_draw_guest_screen)
        Set(g_state.draw_guest_screen, g_draw_guest_screen);
    if (g_state.draw_horizontal_scale != g_draw_horizontal_scale)
        Set(g_state.draw_horizontal_scale, g_draw_horizontal_scale);
    if (g_state.world_anisotropy != g_world_anisotropy)
        Set(g_state.world_anisotropy, g_world_anisotropy);
    const bool fixed_function = !g_state.vs || g_state.vs->program.empty();
    const bool pretransformed = !g_state.vs && (g_state.vs_handle & 0xE) == 4;
    if (fixed_function && !pretransformed) {
        // Inlined SetTransform writes directly to the guest device. Snapshot the
        // matrices used by fixed-function draws before recording their state.
        const uint32_t guest = kDevice + kDevTransforms;
        const auto& transforms = g_state.transforms;
        constexpr uint32_t matrix_size = sizeof(transforms[0]);
        Refresh(&transforms[2], guest, 2 * matrix_size);
        Refresh(&transforms[16], guest + 2 * matrix_size, 4 * matrix_size);
        Refresh(&transforms[256], guest + 6 * matrix_size, matrix_size);
    }
    // Inlined setters update the device directly. An unchanged device binding
    // leaves effective bindings set by SwitchTexture and runtime extensions intact.
    for (uint32_t stage = 0; stage < g_device_textures.size(); ++stage) {
        const uint32_t guest_texture = Dev(kDevTextures + stage * 4);
        if (guest_texture != g_device_textures[stage]) {
            g_device_textures[stage] = guest_texture;
            Set(g_state.textures[stage], guest_texture);
        }
        if constexpr (kDevPalettes != xdk::kUnknown) {
            const uint32_t guest_palette = Dev(kDevPalettes + stage * 4);
            if (guest_palette != g_device_palettes[stage]) {
                g_device_palettes[stage] = guest_palette;
                Set(g_state.palettes[stage], guest_palette);
            }
        }
    }
    g_backend->Draw(g_state, primitive, start, count, indices);
}

HLE_STDCALL(D3DDevice_DrawVertices, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    Walk(Dev(kDevPush));  // constants/attributes pushed inline since the last drain apply to this draw
    SyncDeferred();
    SubmitDraw(a[0], a[1], a[2], nullptr);
    return 0;
}

HLE_STDCALL(D3DDevice_DrawIndexedVertices, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    Walk(Dev(kDevPush));  // constants/attributes pushed inline since the last drain apply to this draw
    SyncDeferred();
    const uint8_t* indices = a[2] ? static_cast<const uint8_t*>(HostPtr(a[2])) : nullptr;
    SubmitDraw(a[0], 0, a[1], indices);
    return 0;
}

// DrawVerticesUP(prim, count, vertices, stride): the vertices are copied to a ring the render thread reads, stream 0
// points there through a vertex buffer header for the draw. A half of the ring is written again once the draws
// that read it are done.
namespace {
constexpr uint32_t kUpRing = 4u << 20, kUpHalf = kUpRing / 2;
uint32_t g_up_ring = 0, g_up_pos = 0, g_up_header = 0, g_up_fence[2] = {};

uint32_t UpVertices(const void* src, uint32_t bytes) {
    if (!g_up_ring) {
        g_up_ring = mem::AllocContiguous(kUpRing, 0, 0xFFFFFFFF, 0x1000);
        g_up_header = mem::AllocSystem(20);
        std::memset(HostPtr(g_up_header), 0, 20);
        W32(g_up_header, 1);  // a vertex buffer, one reference
    }
    bytes = std::min(bytes, kUpHalf);
    uint32_t room = (bytes + 63) & ~63u;
    uint32_t pos = g_up_pos + room > kUpRing ? 0 : g_up_pos;
    uint32_t from = g_up_pos ? (g_up_pos - 1) / kUpHalf : 1, to = (pos + room - 1) / kUpHalf;
    if (to != from) {
        g_up_fence[from] = g_backend->Fence();
        g_backend->WaitFence(g_up_fence[to]);
    }
    std::memcpy(HostPtr(g_up_ring + pos), src, bytes);
    g_up_pos = pos + room;
    W32(g_up_header + 4, mem::PhysicalFromVirtual(g_up_ring + pos));
    return g_up_header;
}

void DrawUp(uint32_t prim, uint32_t count, const void* vertices, uint32_t stride, bool sync = true,
            const uint8_t* indices = nullptr) {
    if (!g_backend || !count || !stride) return;
    if (sync) {
        Walk(Dev(kDevPush));
        SyncDeferred();
    }
    auto stream = g_state.streams[0];
    Set(g_state.streams[0], {UpVertices(vertices, count * stride), stride, 0, 0, 0});
    SubmitDraw(prim, 0, count, indices);
    Set(g_state.streams[0], stream);
}

// bytes per vertex of the bound format: stream 0 of the FVF or of the shader's declaration
uint32_t VertexBytes() {
    if (g_state.vs_handle & 1) return g_state.vs ? g_state.vs->stream_stride[0] : 0;
    gpu::VertexShader fvf;
    gpu::FvfInputs(g_state.vs_handle, fvf);
    return fvf.stream_stride[0];
}

constexpr uint32_t kBeginEnd = 0x17FC, kInlineArray = 0x1818;

void DrawInlineVertices(uint32_t prim, const std::vector<uint32_t>& vertices) {
    uint32_t stride = VertexBytes();
    size_t bytes = vertices.size() * sizeof(uint32_t);
    if (!stride || bytes % stride || bytes > kUpHalf) {
        LOG_FIRST(8, "d3d: invalid push inline vertex stride %u for %zu bytes", stride, bytes);
        return;
    }
    DrawUp(prim, uint32_t(bytes / stride), vertices.data(), stride, false);
}

uint32_t g_push_begin = 0;
}  // namespace

// Begin/End immediate mode. Titles inline Begin and the vertex data calls, so their commands are read from the scratch buffer.
namespace d3d {
namespace {
uint32_t g_im_prim = 0, g_im_mask = 0;  // open primitive, slots it wrote
float* const g_im_attr = g_state_data.attr[0].data();  // 16 slots of x y z w, kept after the primitive
std::vector<float> g_im_vertices;       // every slot per vertex
std::vector<uint32_t> g_im_inline;      // inline array uses the bound vertex declaration

// draws the open primitive: the slots it wrote are FLOAT4 inputs of the bound program, or of the fixed pipeline
void EndPrimitive() {
    if (!g_im_prim) return;
    SyncDeferred();
    if (!g_im_inline.empty()) {
        DrawInlineVertices(g_im_prim, g_im_inline);
        g_im_inline.clear();
        g_im_prim = 0;
        return;
    }
    struct Made {
        std::shared_ptr<gpu::VertexShader> from, vs;
    };
    // the render thread tells shaders apart by pointer: one object per program and slot set, the program kept alive
    static std::map<std::pair<gpu::VertexShader*, uint32_t>, Made> made;
    static std::vector<float> packed;
    uint32_t prim = g_im_prim, count = uint32_t(g_im_vertices.size() / 64), handle = g_state.vs_handle;
    g_im_prim = 0;
    if (!count) return;
    if (!(handle & 1) && (handle & 0xE) == 4) LOG_FIRST(1, "d3d: pretransformed immediate mode vertices are not supported");
    auto bound = g_state.vs, from = handle & 1 ? bound : nullptr;
    Made& m = made[{from.get(), g_im_mask}];
    if (!m.vs) {
        m.from = from;
        m.vs = std::make_shared<gpu::VertexShader>();
        if (from) {
            m.vs->program = from->program;
            m.vs->program_type = from->program_type;
        }
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) {
                m.vs->inputs[s] = {0, m.vs->stream_stride[0], 0x42};
                m.vs->stream_stride[0] += 16;
            }
    }
    packed.clear();
    for (uint32_t v = 0; v < count; v++)
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) packed.insert(packed.end(), &g_im_vertices[v * 64 + s * 4], &g_im_vertices[v * 64 + s * 4] + 4);
    Set(g_state.vs, m.vs);
    Set(g_state.vs_handle, handle | 1);
    DrawUp(prim, count, packed.data(), m.vs->stream_stride[0], false);
    Set(g_state.vs, bound);
    Set(g_state.vs_handle, handle);
}

bool GraphicsReportMethod(uint32_t method, uint32_t value) {
    static gpu::VisibilitySlots slots;
    switch (method) {
        case gpu::kMReportContext:
            Set(g_state.simple[method >> 2], value);
            return true;
        case gpu::kMClearReport:
            if (value == 1 && g_backend) g_backend->ClearVisibility();
            return true;
        case gpu::kMCountEnable:
            Set(g_state.simple[method >> 2], value & 1);
            return true;
        case gpu::kMGetReport: {
            if (!g_backend) return true;
            const uint32_t context = g_state.simple[gpu::kMReportContext >> 2];
            const uint32_t offset = gpu::VisibilityReportOffset(value, context, mem::kKernelDataSize);
            if (!offset) {
                LOG_FIRST(8, "d3d: unsupported report %08X in context %08X",
                          value, context);
                return true;
            }
            auto* words = static_cast<uint32_t*>(HostPtr(mem::VirtualFromPhysical(offset)));
            g_backend->ReportVisibility(slots.Issue(words));
            return true;
        }
        default: return false;
    }
}

bool GraphicsPointMethod(uint32_t method, uint32_t value, bool insidePrimitive) {
    // Keep an inline method newer than the already-written deferred state.
    const auto setOverride = [&](uint32_t rs, uint32_t effective) {
        if constexpr (HAS_D3D_RenderState)
            Refresh(&g_state.rs[rs], kRenderState + rs * 4, sizeof(uint32_t));
        Set(g_state.simple[method >> 2], gpu::kPointRegisterWritten | effective);
    };
    switch (method) {
        case gpu::kMPointSize:
            if (!insidePrimitive && !g_im_prim && value <= 0x1FF)
                setOverride(gpu::kRsPointSize, value);
            return true;
        case gpu::kMPointSprite:
            setOverride(gpu::kRsPointSpriteEnable, value & 1);
            return true;
        case gpu::kMPointParams:
            setOverride(gpu::kRsPointScaleEnable, value & 1);
            return true;
        case gpu::kMPointScaleA:
        case gpu::kMPointScaleB:
        case gpu::kMPointScaleC:
        case gpu::kMPointRange:
        case gpu::kMPointBias:
        case gpu::kMPointMin:
            Set(g_state.simple[method >> 2], value);
            return true;
        default: return false;
    }
}

// The raw method uses an inclusive rectangle independent of draw clipping.
bool GraphicsClearMethod(uint32_t method, uint32_t value) {
    if (g_clear_registers.Write(method, value)) return true;
    if (method != push::kClearSurface) return false;
    if (!g_backend) return true;
    SyncTargetsFromGuest();
    uint32_t flags = value & (gpu::kClearTarget | gpu::kClearZ | gpu::kClearStencil);
    float depth = 0;
    uint32_t stencil = 0;
    if (flags & (gpu::kClearZ | gpu::kClearStencil)) {
        gpu::TextureDesc storage{};
        gpu::DescribeSurface(g_state.zs, storage);
        switch (storage.format) {
            case 0x2D: case 0x31:
                depth = gpu::NormalizedF16(uint16_t(g_clear_registers.zStencil));
                flags &= ~gpu::kClearStencil;
                break;
            case 0x2C: case 0x30:
                depth = float(g_clear_registers.zStencil & 0xFFFF) / 65535.0f;
                flags &= ~gpu::kClearStencil;
                break;
            case 0x2A: case 0x2E:
                depth = float(g_clear_registers.zStencil >> 8) / 16777215.0f;
                stencil = g_clear_registers.zStencil & 0xFF;
                break;
            default:
                LOG_FIRST(4, "d3d: raw clear of depth format %02X is unsupported", storage.format);
                flags &= ~(gpu::kClearZ | gpu::kClearStencil);
                break;
        }
    }
    if (!flags) return true;
    const auto rect = g_clear_registers.Rect();
    const auto* bytes = g_clear_registers.HasRect() ? reinterpret_cast<const uint8_t*>(rect.data()) : nullptr;
    g_backend->Clear(g_state, bytes ? 1u : 0u, bytes, flags, g_clear_registers.color, depth, stencil);
    return true;
}

bool GraphicsOutputMethod(uint32_t method, uint32_t value) {
    switch (method) {
        case gpu::kMLogicOpEnable:
            Set(g_state.simple[method >> 2], gpu::kLogicOpOverride | (value & 1u));
            return true;
        case gpu::kMLogicOp: {
            auto& enable = g_state.simple[gpu::kMLogicOpEnable >> 2];
            if (!(enable & gpu::kLogicOpOverride))
                Set(enable, gpu::kLogicOpOverride | uint32_t(g_state.rs[gpu::kRsLogicOp] != 0));
            Set(g_state.simple[method >> 2], value);
            return true;
        }
        case gpu::kMSmoothingControl:
            Set(g_state.simple[method >> 2], value);
            return true;
        default: return false;
    }
}

bool GraphicsTestMethod(uint32_t method, uint32_t value) {
    switch (method) {
        case 0x290: // CONTROL0 selects W independently of DEPTH_TEST_ENABLE.
        case 0x30C:
            Set(g_state.simple[method >> 2], value);
            Set(g_state.rs[gpu::kRsZEnable], (g_state.simple[0x30C / 4] & 1) ?
                (g_state.simple[0x290 / 4] & 0x10000 ? 2u : 1u) : 0u);
            return true;
        case 0x308:
        case 0x39C:
        case 0x3A0: {
            Set(g_state.simple[method >> 2], value);
            const auto front = g_state.simple[0x3A0 / 4] == 0x901 ? 0x901u : 0x900u;
            const auto face = g_state.simple[0x39C / 4];
            Set(g_state.rs[gpu::kRsFrontFace], front);
            Set(g_state.rs[gpu::kRsCullMode], !(g_state.simple[0x308 / 4] & 1) ? 0u :
                face == 0x408 ? 0x408u : face == 0x404 ? front : front ^ 1u);
            return true;
        }
        case 0x32C: Set(g_state.rs[gpu::kRsStencilEnable], value & 1); return true;
        case 0x370: Set(g_state.rs[gpu::kRsStencilFail], value); return true;
        case gpu::kMBlendEnable:
        case gpu::kMDitherEnable:
        case gpu::kMSrcBlend:
        case gpu::kMDestBlend:
        case gpu::kMBlendColor:
        case gpu::kMBlendOp:
        case gpu::kMColorWriteEnable:
        case gpu::kMShadeMode:
        case gpu::kMAlphaTestEnable:
        case gpu::kMAlphaFunc:
        case gpu::kMAlphaRef:
        case gpu::kMZFunc:
        case gpu::kMSolidOffsetEnable:
        case gpu::kMSlopeScale:
        case gpu::kMDepthOffset:
        case gpu::kMZWriteEnable:
        case gpu::kMStencilFunc:
        case gpu::kMStencilRef:
        case gpu::kMStencilMask:
        case gpu::kMStencilWriteMask:
        case gpu::kMStencilZFail:
        case gpu::kMStencilPass:
            Set(g_state.simple[method >> 2], value);
            return true;
        default: return false;
    }
}

// Drain inline and immediate vertices from the active scratch queue.
void Walk(uint32_t end) {
    if (!g_walk || end < g_walk || end > g_scratch_push + g_scratch_size) return;
    std::span<const uint32_t> words(static_cast<const uint32_t*>(HostPtr(g_walk)), (end - g_walk) / 4);
    while (!words.empty()) {
        uint32_t head = words.front();
        push::Packet packet;
        if (!push::ReadPacket(words, packet)) {
            LOG_FIRST(8, "d3d: invalid scratch packet %08X", head);
            break;
        }
        if (head == kVscPush && !words.empty() && (words.front() & 0xE003FFFF) == kVscMethod) {
            uint32_t reg = packet.values.front();
            if (!push::ReadPacket(words, packet)) break;
            StoreVsConstants(reg, uint32_t(packet.values.size()), packet.values.data());
            continue;
        }
        uint32_t method = packet.method;
        for (uint32_t v : packet.values) {
            uint32_t m = method;
            if (!packet.repeat) method += 4;
            if (ProgramMethod(m, v)) continue;
            if (GraphicsReportMethod(m, v) || GraphicsPointMethod(m, v, g_im_prim != 0) || GraphicsTestMethod(m, v) || GraphicsOutputMethod(m, v) || GraphicsClearMethod(m, v)) continue;
            float f, *a = g_im_attr;
            bool last = true;  // the slot's last component
            std::memcpy(&f, &v, 4);
            if (m == kInlineArray && g_im_prim) {
                g_im_inline.push_back(v);
                continue;
            }
            if (m == kBeginEnd) {
                if (v) {
                    g_im_prim = v;
                    g_im_mask = 0;
                    g_im_vertices.clear();
                    g_im_inline.clear();
                } else {
                    EndPrimitive();
                }
                continue;
            } else if (m >= 0x1880 && m < 0x1900) {  // 2 floats, z = 0 and w = 1
                a += (m - 0x1880) / 8 * 4;
                last = (m - 0x1880) / 4 & 1;
                a[last] = f;
                a[2] = 0;
                a[3] = 1;
            } else if (m >= 0x1940 && m < 0x1980) {  // 4 bytes
                a += (m - 0x1940) / 4 * 4;
                for (int c = 0; c < 4; c++) a[c] = (v >> c * 8 & 0xFF) / 255.0f;
            } else if (m >= 0x1A00 && m < 0x1B00) {  // 4 floats
                a += (m - 0x1A00) / 16 * 4;
                last = ((m - 0x1A00) / 4 & 3) == 3;
                a[(m - 0x1A00) / 4 & 3] = f;
            } else if (m >= 0x1500 && m < 0x150C) {  // position, 3 floats and w = 1
                last = m == 0x1508;
                a[(m - 0x1500) / 4] = f;
                a[3] = 1;
            } else if (m >= 0x1518 && m < 0x1528) {  // position, 4 floats
                last = m == 0x1524;
                a[(m - 0x1518) / 4] = f;
            } else {
                static std::unordered_set<uint32_t> seen;
                if (seen.insert(m).second) LOGI("d3d: Walk drops method %04X (head %08X, %u values)", m, head, uint32_t(packet.values.size()));
                continue;
            }
            if (!g_im_prim) {
                g_state.Mark(&g_state.attr[0], sizeof(g_state.attr));
                continue;
            }
            g_state.Mark(&g_state.attr[0], sizeof(g_state.attr));
            g_im_mask |= 1u << (a - g_im_attr) / 4;
            if (a == g_im_attr && last) g_im_vertices.insert(g_im_vertices.end(), g_im_attr, g_im_attr + 64);
        }
    }
    g_walk = end;
}
}  // namespace
}  // namespace d3d

HLE_STDCALL(D3DDevice_DrawVerticesUP, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    DrawUp(a[0], a[1], HostPtr(a[2]), a[3]);
    return 0;
}

// XDK 3911: (prim, index count, 16 bit indices, vertices, stride)
HLE_STDCALL(D3DDevice_DrawIndexedVerticesUP, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    DrawUp(a[0], a[1], HostPtr(a[3]), a[4], true, static_cast<const uint8_t*>(HostPtr(a[2])));
    return 0;
}

// XDK 3911: (source, dest, window, dirty), all ignored as on the console
HLE_STDCALL(D3DDevice_Present, 4) {
    return hle_D3DDevice_Swap(ctx, hle_args_D3DDevice_Swap{ctx});
}

// BeginPush(dwords) hands out room for raw hardware commands, EndPush(end) runs what the title wrote there:
// a primitive between two begin/end writes with its vertices inline, any other method as a simple state.
HLE_STDCALL(D3DDevice_BeginPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_push_begin = ScratchPush(a[0] * 4);
    return g_push_begin;
}

namespace {

bool PushRange(uint32_t va, uint64_t size) {
    if (!size) return true;
    if (!va || size > (uint64_t{1} << 32) - va) return false;
    for (uint64_t page = va; page < va + size; page = (page | (mem::kPage - 1)) + 1)
        if (!mem::IsCommitted(uint32_t(page))) return false;
    return true;
}

bool ApplyPushFixups(std::span<uint32_t> words, uint32_t fixup) {
    if (!PushRange(fixup, 24)) return false;
    uint32_t data = R32(fixup + 4), offset = R32(fixup + 12), size = R32(fixup + 20);
    if (offset >= size || size > mem::kPhysicalSize || !PushRange(data, size)) return false;
    auto* bytes = static_cast<const std::byte*>(HostPtr(data + offset));
    return push::ApplyFixups(std::as_writable_bytes(words), {bytes, size - offset});
}

std::array<uint32_t, 16> g_array_offsets{}, g_array_formats{};

uint32_t ReservePushVertices(uint64_t bytes) {
    static push::VertexRingCursor cursor;
    static push::VertexRingFences fences;
    static uint32_t ring = 0;
    if (!ring) ring = mem::AllocSystem(2 * cursor.half, 64);
    if (!ring) return 0;
    const uint32_t offset = cursor.Reserve(bytes);
    if (offset == UINT32_MAX) return 0;
    const uint32_t wait = g_backend ? fences.Acquire(offset, uint32_t(bytes), *g_backend) : 0;
    if (wait) {
        g_backend->WaitFence(wait);
    }
    return ring + offset;
}

void DrawPushArrays(uint32_t prim, uint32_t start, uint32_t count, const uint16_t* indices) {
    if (!count) return;
    uint32_t first = start, last = start + count - 1;
    if (indices) {
        auto [lo, hi] = std::minmax_element(indices, indices + count);
        first = *lo;
        last = *hi;
    }
    std::array<gpu::State::Stream, 16> streams{};
    uint8_t owner[16]{}, displacement[16]{};
    uint64_t room = 0;
    const uint64_t span = uint64_t(last) - first + 1;
    auto aligned = [](uint64_t n) { return (n + 63) & ~uint64_t(63); };
    for (size_t i = 0; i < streams.size(); ++i) {
        uint32_t fmt = g_array_formats[i], type = fmt & 0xFF, stride = (fmt >> 8) & 0xFF;
        if (!(type >> 4)) continue;
        // The high bit selects DMA context B. Its address space has no HLE mapping.
        uint32_t offset = g_array_offsets[i];
        if ((offset & 0x80000000u) || !stride) {
            LOG_FIRST(8, "d3d: unsupported push vertex binding %08X/%08X", offset, fmt);
            return;
        }
        uint32_t data = mem::VirtualFromPhysical(offset);
        uint64_t begin = uint64_t(data) + uint64_t(first) * stride;
        uint64_t bytes = span * stride;
        if (begin > UINT32_MAX || !PushRange(uint32_t(begin), bytes)) {
            LOG_FIRST(8, "d3d: push vertex range is unmapped at %08X (%u–%u)", data, first, last);
            return;
        }
        streams[i] = {.stride = stride, .data = data, .type = type};
        // Each attribute used to copy span * stride, even for the same
        // interleaved record. Only share fully contained, aligned fetches.
        owner[i] = uint8_t(i);
        const uint32_t width = gpu::VertexFetchBytes(type);
        if (width && !(stride & 3)) {
            for (size_t j = 0; j < i; ++j) {
                if (streams[j].stride != stride || owner[j] != j) continue;
                const uint32_t delta = data - streams[j].data;
                if (delta && !(delta & 3) && delta < stride && width <= stride - delta) {
                    owner[i] = uint8_t(j);
                    displacement[i] = uint8_t(delta);
                    break;
                }
            }
        }
        if (owner[i] == i) room += aligned(bytes);
    }
    // Reserve before copying anything. On fallback keep every original DMA
    // base so that start and unadjusted indices apply to all streams alike.
    uint32_t dest = ReservePushVertices(room);
    const bool need_sync = !dest;
    if (dest) {
        for (size_t i = 0; i < streams.size(); ++i) {
            auto& stream = streams[i];
            if (!stream.stride) continue;
            if (owner[i] != i) {
                stream.offset = displacement[i];
                stream.data = streams[owner[i]].data;
                continue;
            }
            const uint32_t bytes = uint32_t(span * stream.stride);
            std::memcpy(HostPtr(dest), HostPtr(stream.data + first * stream.stride), bytes);
            stream.data = dest;
            dest += uint32_t(aligned(bytes));
        }
    }
    auto old_streams = g_state.streams;
    uint32_t old_base = g_state.base_vertex;
    Set(g_state.streams, streams);
    Set(g_state.base_vertex, 0u);
    if (need_sync) {
        SubmitDraw(prim, start, count, reinterpret_cast<const uint8_t*>(indices));
        // DMA bindings carry addresses alone. Complete the read before the guest can recycle the memory.
        if (g_backend) g_backend->WaitFence(g_backend->Fence());
    } else if (!indices) {
        SubmitDraw(prim, 0, count, nullptr);
    } else if (first == 0) {
        SubmitDraw(prim, start, count, reinterpret_cast<const uint8_t*>(indices));
    } else if (count <= 256) {
        uint16_t adj[256];
        for (uint32_t k = 0; k < count; ++k) adj[k] = uint16_t(indices[k] - first);
        SubmitDraw(prim, 0, count, reinterpret_cast<const uint8_t*>(adj));
    } else {
        std::vector<uint16_t> adj(count);
        for (uint32_t k = 0; k < count; ++k) adj[k] = uint16_t(indices[k] - first);
        SubmitDraw(prim, 0, count, reinterpret_cast<const uint8_t*>(adj.data()));
    }
    Set(g_state.base_vertex, old_base);
    Set(g_state.streams, old_streams);
}

void SetPushTexture(uint32_t stage, uint32_t field, uint32_t value) {
    static uint32_t headers[4]{};
    uint32_t& header = headers[stage];
    if (!header) header = mem::AllocSystem(20);
    if (!header) return;
    uint32_t current = g_state.textures[stage];
    if (current != header) {
        if (current) std::memcpy(HostPtr(header), HostPtr(current), 20);
        else {
            std::memset(HostPtr(header), 0, 20);
            W32(header, 0x40001);  // D3D texture resource, one reference
        }
    }
    W32(header + field, value);
    if (field == 12) {
        const auto& format = gpu::Format((value >> 8) & 0xFF);
        if (format.swizzled || format.compressed) W32(header + 16, 0);
    }
    Set(g_state.textures[stage], header);
}

void RunPushCommands(std::span<const uint32_t> words, uint32_t address) {
    std::vector<uint32_t> vertices;
    std::vector<uint16_t> indices;
    uint32_t prim = 0;
    push::Flow flow{words, mem::PhysicalFromVirtual(address)};
    push::Packet packet;
    while (flow.Next(packet)) {
        if (packet.method == (kVscPush & 0x1FFC) && !packet.repeat && packet.values.size() == 1 &&
            flow.pc < words.size() && (words[flow.pc] & 0xE003FFFF) == kVscMethod) {
            uint32_t reg = packet.values.front();
            if (!flow.Next(packet)) {
                LOG_FIRST(8, "d3d: truncated push shader constants");
                return;
            }
            StoreVsConstants(reg, uint32_t(packet.values.size()), packet.values.data());
            continue;
        }
        uint32_t m = packet.method;
        for (uint32_t v : packet.values) {
            uint32_t method = m;
            if (!packet.repeat) m += 4;
            if (method == 0x100) continue;  // NV097_NO_OPERATION
            if (ProgramMethod(method, v)) continue;
            if (GraphicsReportMethod(method, v) || GraphicsPointMethod(method, v, prim != 0) || GraphicsTestMethod(method, v) || GraphicsOutputMethod(method, v) || GraphicsClearMethod(method, v)) continue;
            if (method == kBeginEnd) {
                if (!v && prim) {
                    if (!indices.empty()) DrawPushArrays(prim, 0, uint32_t(indices.size()), indices.data());
                    if (!vertices.empty()) DrawInlineVertices(prim, vertices);
                }
                prim = v;
                indices.clear();
                vertices.clear();
            } else if (method == kInlineArray && prim) {
                vertices.push_back(v);
            } else if (method >= 0x1720 && method < 0x1760) {
                g_array_offsets[(method - 0x1720) / 4] = v;
            } else if (method >= 0x1760 && method < 0x17A0) {
                g_array_formats[(method - 0x1760) / 4] = v;
            } else if (method == 0x1800 && prim) {
                indices.push_back(uint16_t(v));
                indices.push_back(uint16_t(v >> 16));
            } else if (method == 0x1808 && prim && v <= UINT16_MAX) {
                indices.push_back(uint16_t(v));
            } else if (method == 0x1810 && prim && indices.empty() && vertices.empty()) {
                DrawPushArrays(prim, v & 0xFFFFFF, (v >> 24) + 1, nullptr);
            } else if (method >= 0x1B00 && method < 0x1C00 && (method & 0x3F) <= 4) {
                SetPushTexture((method - 0x1B00) / 0x40, (method & 4) ? 12 : 4, v);
            } else if (method >= 0x1800 && method <= kInlineArray) {
                LOG_FIRST(8, "d3d: unsupported push draw method %04X (%08X)", method, v);
                return;
            } else if (method >> 2 < g_state.simple.size()) {
                Set(g_state.simple[method >> 2], v);
            }
        }
    }
    if (!flow.Done()) LOG_FIRST(8, "d3d: invalid or cyclic push buffer at word %zu", flow.pc);
}

}  // namespace

HLE_STDCALL(D3DDevice_EndPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    if (g_push_begin && a[0] >= g_push_begin && a[0] <= g_scratch_push + g_scratch_size) {
        SyncDeferred();
        RunPushCommands({static_cast<const uint32_t*>(HostPtr(g_push_begin)), (a[0] - g_push_begin) / 4}, g_push_begin);
    }
    g_push_begin = 0;
    ScratchPush();
    return a[0];
}

HLE_STDCALL(D3DDevice_RunPushBuffer, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    if (!PushRange(a[0], 20)) {
        LOG_FIRST(8, "d3d: unmapped push buffer header %08X", a[0]);
        return 0;
    }
    uint32_t data = R32(a[0] + 4), size = R32(a[0] + 12), capacity = R32(a[0] + 16);
    if (size < 4 || (size & 3) || size > capacity || size > mem::kPhysicalSize || !PushRange(data, size)) {
        LOG_FIRST(8, "d3d: invalid push buffer at %08X (%u of %u bytes)", data, size, capacity);
        return 0;
    }
    // The final DWORD is reserved for the native FIFO return jump.
    std::vector<uint32_t> commands(size / 4);
    std::memcpy(commands.data(), HostPtr(data), size);
    if (a[1] && !ApplyPushFixups(commands, a[1])) {
        LOG_FIRST(8, "d3d: invalid push fixup at %08X", a[1]);
        return 0;
    }
    LOG_FIRST(8, "d3d: RunPushBuffer executes %u bytes at %08X, fixup %08X", size - 4, data, a[1]);
    Walk(Dev(kDevPush));
    SyncDeferred();
    RunPushCommands(std::span(commands).first(commands.size() - 1), data);
    return 0;
}

// frame buffer compression tiles are the console's memory controller's business
HLE_STDCALL(D3DDevice_SetTile, 2) { return 0; }

// the library's Begin pushes the start of the primitive, here it is opened
HLE_STDCALL(D3DDevice_Begin, 1) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    Walk(Dev(kDevPush));
    g_im_prim = a[0];
    g_im_mask = 0;
    g_im_vertices.clear();
    g_im_inline.clear();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) | 0x800);
    return 0;
}
// the library's End pushes the end of the primitive, here it is drawn
HLE_STDCALL(D3DDevice_End, 0) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    HleScope hle;
    Walk(Dev(kDevPush));
    EndPrimitive();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) & ~0x1800u);
    return 0;
}

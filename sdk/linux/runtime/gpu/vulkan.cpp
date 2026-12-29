// The title's Direct3D 8 calls drawn with Vulkan 1.2: the native Linux backend behind
// gpu::Backend, matching d3d12.cpp's observable behaviour (same surfaces, read-back rules,
// clear mask, gamma at present, internal-resolution scaling) on the Vulkan API instead.
// The whole file is the non-Windows CreateBackend; d3d12.cpp keeps the Windows one.
#if !defined(_WIN32) || defined(XBE_VK_TARGET)

#include "app/colour_blind.h"
#include "gpu/raster_domain.h"
#include "gpu/vulkan.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#if __has_include(<imgui.h>)
#include <imgui.h>
#if __has_include(<backends/imgui_impl_vulkan.h>)
#include <backends/imgui_impl_vulkan.h>
#define XBE_VK_IMGUI 1
#endif
#if __has_include(<backends/imgui_impl_sdl3.h>)
#include <backends/imgui_impl_sdl3.h>
#define XBE_VK_IMGUI_SDL3 1
#endif
#endif

#include "app/app.h"
#include "app/platform.h"
#include "core/diag.h"
#include "core/video_trace.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"
#include "gpu/smaa/AreaTex.h"
#include "gpu/smaa/SearchTex.h"
#include "gpu/smaa_shader.h"
#include "gpu/cas_shader.h"

#define A_CPU 1
#if defined(__GNUC__) || defined(__clang__)
#define A_GCC 1
#endif
#include "gpu/cas/ffx_a.h"
#include "gpu/cas/ffx_cas.h"
#undef A_CPU
#undef A_GCC
#include "gpu/spirv.h"
#include "gpu/graphics_cache.h"
#include "gpu/vulkan_pipeline_cache.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "gpu/vulkan_frame_fence.h"
#include "gpu/vulkan_pipeline_key.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace gpu {
namespace {

constexpr int kFrames = 3;
constexpr size_t kMaxPipelineCacheBytes = 64u << 20;
constexpr uint64_t kStaleFrames = 8;
constexpr uint64_t kUploadSize = 64ull << 20;
constexpr uint64_t kUploadReserve = 8ull << 20;
// Descriptor sets one recording segment can allocate: one per draw, blit or depth
// copy (a household frame is ~2200). EnsureSetRoom submits the segment before it
// runs out, so no draw or blit is ever dropped for want of a set.
constexpr uint32_t kSetsPerSegment = 8192;
constexpr VkFormat kBgra = VK_FORMAT_B8G8R8A8_UNORM;

// The SDL thread can wait for device idle while the renderer is still active.
// Serialize queue access without holding the UI lock across presentation.
std::mutex g_queue_lock;
template<class F, class... Args>
VkResult QueueCall(F fn, Args... args) {
    std::lock_guard lock(g_queue_lock);
    return fn(args...);
}

std::mutex g_handover_lock;
VkInstance g_instance = VK_NULL_HANDLE;
VkSurfaceKHR g_surface = VK_NULL_HANDLE;
std::vector<std::string> g_extension_storage;
std::vector<const char*> g_extensions;
VulkanHandles g_handles;
// ---- perf (mirrors d3d12.cpp's Perf/LogPerf; logged once a second under diag::Perf()) ----
using VkPerfClock = std::chrono::steady_clock;
double VkPerfMs(VkPerfClock::time_point t) { return std::chrono::duration<double, std::milli>(VkPerfClock::now() - t).count(); }
struct VkPerf {
    double draw = 0, present = 0, clear = 0, copy = 0;
    uint64_t draws = 0, skipped = 0, nopipeline = 0, nopipeShader = 0, nopipePso = 0, nopipeSet = 0, staleAlloc = 0, verts = 0, raw = 0;
    uint64_t upload = 0, overflow = 0, texups = 0, texupBytes = 0, newtex = 0;
    uint64_t targets = 0, rtups = 0, syncs = 0, shaders = 0, psos = 0, clears = 0, copies = 0;
};
VkPerf g_vkPerf;
struct VkPerfScope {
    double& acc;
    VkPerfClock::time_point t = VkPerfClock::now();
    ~VkPerfScope() { acc += VkPerfMs(t); }
};
// ---- XBE_VK_DEBUG: validation layer + debug-utils messenger (mirrors XBE_D3D12_DEBUG) ----
bool VkDebugEnabled() { static const bool on = std::getenv("XBE_VK_DEBUG") != nullptr; return on; }
VkDebugUtilsMessengerEXT g_vkMessenger = VK_NULL_HANDLE;
VKAPI_ATTR VkBool32 VKAPI_CALL VkDebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                               VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (!data || !data->pMessage) return VK_FALSE;
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) LOGE("vk-validation: %s", data->pMessage);
    else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) LOGW("vk-validation: %s", data->pMessage);
    else LOGI("vk-validation: %s", data->pMessage);
    return VK_FALSE;
}
void DestroyVkMessenger() {
    if (g_vkMessenger && g_instance) {
        auto fn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(g_instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (fn) fn(g_instance, g_vkMessenger, nullptr);
    }
    g_vkMessenger = VK_NULL_HANDLE;
}
// The window's real drawable size in pixels. On Wayland the WSI reports
// currentExtent as {UINT32_MAX, UINT32_MAX} ("the client chooses"), and the
// swapchain extent IS the window size once presented - so the swapchain must
// follow the window, never app::Output() (the settings/desktop size).
// platform::ClientSize() is SDL_GetWindowSizeInPixels cached on the window
// thread by main_sdl's resize/pixel-size event handling. A zero drawable
// cannot be presented and must not be replaced with the configured output size.
VkExtent2D DrawableExtent() {
    const auto size = app::platform::ClientSize();
    return {size.width, size.height};
}



float BitsF(uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
void ColorF(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f; o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f; o[3] = (argb >> 24) / 255.0f;
}
// DXGI_FORMAT values Assembled::elements carries (harness/compat/dxgiformat.h)
enum : uint8_t { kDxgiRgba32f = 2, kDxgiRgb32f = 6, kDxgiRgba16Snorm = 13, kDxgiRgba16Sint = 14, kDxgiRg32f = 16,
    kDxgiRgba8 = 28, kDxgiRg16Snorm = 37, kDxgiRg16Sint = 38, kDxgiR32f = 41, kDxgiR32u = 42,
    kDxgiRg8 = 49, kDxgiR16Snorm = 58, kDxgiR16Sint = 59, kDxgiR8 = 61, kDxgiBgra8 = 87 };
VkFormat VkFormatForDxgi(uint8_t f) {
    switch (f) {
        case kDxgiRgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case kDxgiRgb32f: return VK_FORMAT_R32G32B32_SFLOAT;
        case kDxgiRg32f: return VK_FORMAT_R32G32_SFLOAT;
        case kDxgiR32f: return VK_FORMAT_R32_SFLOAT;
        case kDxgiR32u: return VK_FORMAT_R32_UINT;
        case kDxgiBgra8: return VK_FORMAT_B8G8R8A8_UNORM;
        case kDxgiRgba8: return VK_FORMAT_R8G8B8A8_UNORM;
        case kDxgiRgba16Snorm: return VK_FORMAT_R16G16B16A16_SNORM;
        case kDxgiRgba16Sint: return VK_FORMAT_R16G16B16A16_SINT;
        case kDxgiRg16Snorm: return VK_FORMAT_R16G16_SNORM;
        case kDxgiRg16Sint: return VK_FORMAT_R16G16_SINT;
        case kDxgiR16Snorm: return VK_FORMAT_R16_SNORM;
        case kDxgiR16Sint: return VK_FORMAT_R16_SINT;
        case kDxgiRg8: return VK_FORMAT_R8G8_UNORM;
        case kDxgiR8: return VK_FORMAT_R8_UNORM;
        default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}
VkBlendFactor BlendFactor(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 0x300: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
        case 0x301: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
        case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 0x306: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
        case 0x307: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x8001: case 0x8003: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x8002: case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        default: return VK_BLEND_FACTOR_ONE;
    }
}
VkBlendOp BlendOpVk(uint32_t v) {
    switch (v) {
        case 0x800A: return VK_BLEND_OP_SUBTRACT;
        case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 0x8007: return VK_BLEND_OP_MIN;
        case 0x8008: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}
VkCompareOp CmpOp(uint32_t v) { return VkCompareOp(v >= 0x200 && v <= 0x207 ? v - 0x200 : 7); }
uint32_t CmpIndex(uint32_t v) { return v >= 0x200 && v <= 0x207 ? v - 0x200 : 7; }
VkStencilOp StencilOpVk(uint32_t v) {
    switch (v) {
        case 0: return VK_STENCIL_OP_ZERO;
        case 0x1E01: return VK_STENCIL_OP_REPLACE;
        case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 0x150A: return VK_STENCIL_OP_INVERT;
        case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}
VkSamplerAddressMode AddressMode(uint32_t v) {
    switch (v) {
        case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}
VkFormat HostFormatVk(Host h) {
    switch (h) {
        case Host::BC1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case Host::BC2: return VK_FORMAT_BC2_UNORM_BLOCK;
        case Host::BC3: return VK_FORMAT_BC3_UNORM_BLOCK;
        case Host::R32F: return VK_FORMAT_R32_SFLOAT;
        case Host::R16Unorm: return VK_FORMAT_R16_UNORM;
        default: return VK_FORMAT_B8G8R8A8_UNORM;
    }
}
uint8_t ShadowDepthKind(uint32_t format) {
    if (format == 0x2D || format == 0x31) return 3;
    return format == 0x2C || format == 0x30 ? 2 : 1;
}
bool HasStencil(VkFormat format) {
    return format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}
VkImageAspectFlags DepthAspects(VkFormat format) {
    return VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}
bool ReadBackFits(uint32_t data, uint32_t gw, uint32_t gh, uint32_t pitch, uint32_t size) {
    if (!pitch) return false;
    const uint64_t bytes = uint64_t(pitch) * (gh - 1) + uint64_t(gw) * 4;
    if (!size || bytes <= size) return true;
    static std::mutex m; static std::unordered_set<uint32_t> refused; bool first;
    { std::lock_guard lock(m); first = refused.insert(data).second; }
    if (first) LOG_FIRST(32, "vulkan: read-back of %08X refused, its %ux%u target needs %llu bytes, the surface has %u",
                         data, gw, gh, (unsigned long long)bytes, size);
    return false;
}
// Low physical memory holds kernel variables, never a surface: no read-back lands below 0x80010000.
bool LowPhysical(uint32_t data) { return data >= mem::kContiguousBase && data < mem::kContiguousBase + mem::kKernelDataSize; }
uint64_t MemSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    if (total <= 65536) return Hash(p, total, sig);
    for (uint32_t i = 0; i < 64; i++) sig = Hash(p + uint64_t(total - 64) * i / 63, 64, sig);
    return sig;
}
// Only optimal-tiled guest images share these allocations. A slot is
// returned by DestroyImage after the existing deferred retirement.
struct TextureBlock {
    uint32_t type;
    VkDeviceSize stride;
    uint64_t free;
};
struct ImageRes {
    VkDeviceSize offset = 0;
    bool pooled = false;
    VkImage image = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE, srvView = VK_NULL_HANDLE, stencilView = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED; VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t w = 0, h = 0, layers = 1;
    VkImageView SampleView() const { return srvView ? srvView : view; }
    bool Valid() const { return image != VK_NULL_HANDLE; }
};
struct Target {
    ImageRes res, fb, resolved;
    uint64_t identity = 0, version = 0, checkedRevision = 0, writeSeq = 0;
    float wscale = 0;
    bool depth = false, resolveDirty = true;
    uint32_t linearSS = 0;
    uint32_t gw = 0, gh = 0, w = 0, h = 0; float dx = 0;
    TextureDesc storage{};
    uint32_t data = 0, bytes = 0, readPitch = 0; uint64_t epoch = 0, sig = 0;
    bool drawn = false; std::vector<uint8_t> read;
};
VkExtent2D AttachmentExtent(const Target* rt, const Target* ds) {
    if (!rt) return {ds->w, ds->h};
    if (!ds) return {rt->w, rt->h};
    return {std::min(rt->w, ds->w), std::min(rt->h, ds->h)};
}
struct TextureKey {
    TextureDesc desc;
    uint32_t palette;
    bool operator==(const TextureKey&) const = default;
};
struct TextureKeyHash {
    size_t operator()(const TextureKey& key) const {
        const auto& d = key.desc;
        const uint32_t fields[]{d.data, d.format, d.width, d.height, d.depth, d.levels,
                                d.pitch, d.cube, d.linear, d.sign, key.palette};
        return Hash(fields, sizeof(fields));
    }
};
struct Tex {
    ImageRes res; VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t sourceBytes = 0;
    uint32_t levels = 1; uint64_t sig = 0, frame = 0, epoch = 0, revision = 0;
    uint64_t aliasIdentity = 0, aliasVersion = 0;
    std::vector<uint32_t> palette;
    // Exact index bytes and effective palette for repeatedly updated P8 images.
    std::vector<uint8_t> indexedSource;
    bool overlay_match = false;
    uint32_t overlay_variant = 0, overlay_scale = 1;
};
bool ChangedTarget(const Target& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4, pitch = t.readPitch;
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    return false;
}
bool LatchCpuWrite(Target& t) {
    if (DirtyRevision() <= std::max(t.epoch, t.checkedRevision)) return false;
    uint64_t e = DirtyEpoch(t.data, t.bytes);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !ChangedTarget(t)) return false;
    t.sig = sig; return true;
}
uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }
struct DrawTextures {
    bool scaledOverlay[4] = {};
    TexInfo info[4]; VkImageView view[4] = {}; TextureDesc desc[4]; bool hasDesc[4] = {};
    bool rt[4] = {}; float k[4] = {1,1,1,1}; float wide[4] = {}; uint32_t levels[4] = {1, 1, 1, 1};
};
struct DrawShaders {
    std::string_view vertexEpilogue;
    bool wbuffer = false, clampFarDepth = false, clipFixedDepth = false;
    bool prog = false, quad = false, fixed_transform = false; FixedKey fk;
    PointShader point = PointShader::None;
    PointRasterState pointState{};
    uint64_t vkey = 0, vh = 0, pkey = 0, ph = 0;
    VkShaderModule vs = VK_NULL_HANDLE, ps = VK_NULL_HANDLE;
};
struct GuestExtent { uint32_t w, h; float dx = 0; };
uint32_t SimpleState(const State& s, uint32_t method) { return s.simple[method >> 2]; }
const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; };
Texture2D img : register(t0); Texture2D lut : register(t1);
SamplerState ls : register(s0); SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) { O o; float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = uvrect.xy + t * uvrect.zw; return o; }
float4 psmain(O i) : SV_Target { float4 c = 0; int n = max((int)opts.z, 1); float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1); }
)";
const char* kBlitColourHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; float4 mix[3]; };
Texture2D img : register(t0); Texture2D lut : register(t1);
SamplerState ls : register(s0); SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) { O o; float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = uvrect.xy + t * uvrect.zw; return o; }
float4 psmain(O i) : SV_Target { float4 c = 0; int n = max((int)opts.z, 1); float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    float3x3 m = float3x3(mix[0].xyz, mix[1].xyz, mix[2].xyz);
    c.rgb = pow(saturate(mul(m, pow(saturate(c.rgb), 2.2))), 1 / 2.2);
    return float4(c.rgb, opts.y > 0 ? c.a : 1); }
)";
const char* kMaskedClearHlsl = R"(
cbuffer B : register(b1) { float4 color; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return color; }
)";
// Read integer stencil separately. Split z * (2^24 - 1) before rounding
// so float addition cannot round odd 24-bit integers up to the next even one.
// Cross stores both Z-buffer and W-buffer depth directly in non-inverted [0, 1].
// opts: xy = src/dst scale (1,1 at native 1x and top-left sub-rects).
const char* kPackDepthHlsl = R"(
cbuffer B : register(b1) { float4 opts; };
Texture2D<float> depthImage : register(t0);
Texture2D<uint> stencilImage : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
float4 psmain(float4 pos : SV_Position) : SV_Target {
    int3 at = int3(int2(floor(pos.xy * opts.xy)), 0);
    float z = saturate(depthImage.Load(at));
    float scaled = z * 16777216.0;
    float residue = frac(scaled) - z;
    uint d = uint(scaled);
    if (residue < -0.5) d -= 1;
    if (residue >= 0.5) d += 1;
    return float4((d >> 8) & 255, d & 255, stencilImage.Load(at), d >> 16) / 255.0;
}
)";
const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0); SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) { O o; o.uv = float2((id << 1) & 2, id & 2); o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
float psmain(O i) : SV_Depth { return img.SampleLevel(ps, i.uv, 0); }
)";

class VulkanBackend final : public Backend {
public:
    ~VulkanBackend() override { Destroy(); }
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points) override;
    void Present(const Surface& front, std::vector<app::ButtonPrompt> prompts) override;
    void Sharpen(const Surface& scene, uint32_t percent, bool smaa = false) override;
    void Sync(uint32_t data, uint32_t size) override;
    void SyncLate(uint32_t data, uint32_t size) override;
    bool DeliverLate(uint32_t data, uint32_t size) override;
    void RecordLate(uint32_t data) override;
    void Flush() override;
    void ClearVisibility() override;
    void ReportVisibility(VisibilityResult result) override;
    bool VisibilityInFlight() const override;
    void PollVisibility() override;
    void SetGamma(const uint8_t* ramp) override;
    bool WidensFrame() const override { return !diag::NativeVisibility() && app::HostAspect() > 0.0f; }
private:
    struct TargetFramebuffer {
        VkRenderPass pass;
        VkImageView color, depth;
        VkFramebuffer framebuffer;
    };
    struct DrawSetKey {
        std::array<VkBuffer, 2> buffers;
        std::array<VkDeviceSize, 2> ranges;
        std::array<VkImageView, 4> views;
        std::array<VkSampler, 4> samplers;

        bool operator==(const DrawSetKey&) const = default;
    };
    struct DrawSetHash {
        size_t operator()(const DrawSetKey& k) const {
            auto hash = Hash(k.buffers.data(), sizeof(k.buffers));
            hash = Hash(k.ranges.data(), sizeof(k.ranges), hash);
            hash = Hash(k.views.data(), sizeof(k.views), hash);
            return Hash(k.samplers.data(), sizeof(k.samplers), hash);
        }
    };
    struct Frame {
        VkCommandBuffer cmd = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; bool fencePending = false;
        VkQueryPool visibilityPool = VK_NULL_HANDLE;
        VisibilityTimeline::Ticket visibility;
        uint64_t timingSubmit = 0, timingPresent = 0;
        VkBuffer upload = VK_NULL_HANDLE; VkDeviceMemory uploadMem = VK_NULL_HANDLE; uint8_t* map = nullptr;
        // D6: uploadCoherent=false when the ring fell back to HOST_VISIBLE only; its mapped
        // range (and any non-coherent overflow allocation in uploadFlushMems) is flushed in
        // Submit before the queue sees it.
        bool uploadCoherent = true;
        std::vector<VkDeviceMemory> uploadFlushMems;
        uint64_t used = 0; VkDescriptorPool pool = VK_NULL_HANDLE; uint32_t sets = 0; uint64_t gen = 0;
        std::unordered_map<DrawSetKey, VkDescriptorSet, DrawSetHash> drawSets;
        // Map nodes survive rehash. Drop the shortcut when the pool is reset.
        const decltype(drawSets)::value_type* recentSet = nullptr;
        VkSemaphore imageAvailable = VK_NULL_HANDLE;
        std::vector<TargetFramebuffer> framebuffers;
        std::vector<std::function<void()>> garbage;
    };
    struct Alloc { VkBuffer buffer = VK_NULL_HANDLE; uint64_t off = 0; uint8_t* cpu = nullptr; };
    struct DrawUniforms {
        decltype(State::vsc) vertex{};
        // Keep both sides of alternating passes without overwriting GPU data.
        DrawConstants draw[2]{};
        Alloc vertexAlloc, drawAlloc[2];
        unsigned current = 0;
        uint64_t generation = 0;
        uint64_t vertexRevision = 0;
        float horScale = 1.0f;
    } uniforms_;
    struct Late {
        ImageRes down; VkBuffer rb[kFrames] = {}; VkDeviceMemory rbm[kFrames] = {};
        // D2/D3: fence[i] is the submission number RecordLate predicts for the copy in rb[i],
        // submitFence[i] the VkFence that submission signals (Cur().fence, resolved on the
        // render thread while recording), rbCoherent[i] whether rbm[i] needs an invalidate
        // before a CPU read. A slot is finished only when its number has actually been
        // submitted (submitCounter_ reached it) and that fence signalled; a recorded but
        // unsubmitted copy is not finished.
        uint64_t fence[kFrames] = {}, frame[kFrames] = {}, delivered = 0;
        VkFence submitFence[kFrames] = {};
        bool rbCoherent[kFrames] = {true, true, true};
        uint32_t gw = 0, gh = 0, pitch = 0, next = 0;
    };
    bool CreateDeviceAndSwap();
    VkResult CreateSwapchain();
    void DestroySwapchain();
    void DestroyInstance();
    bool ResizeSwapIfNeeded();
    void PublishHandles();
    uint32_t FindMemory(uint32_t typeBits, VkMemoryPropertyFlags props) const;
    // D6: host-visible memory for uploads/read-backs: coherent if there is any, else
    // HOST_VISIBLE only (coherent=false; caller flushes/invalidates explicitly).
    // UINT32_MAX when neither exists.
    uint32_t FindHostMemory(uint32_t typeBits, bool& coherent) const;
    // D7: a segment that never reached the queue leaves its RecordLate copies
    // recorded-but-never-submitted; drop their stamps so they are never delivered.
    void DiscardRecordedLate();
    ImageRes CreateImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                         uint32_t layers = 1, VkImageType type = VK_IMAGE_TYPE_2D, uint32_t mips = 1, bool guestTexture = false);
    VkImageView MakeView(VkImage image, VkFormat fmt, VkImageViewType type, VkImageAspectFlags aspect,
                         uint32_t levels, uint32_t layers, VkComponentMapping components = {});
    void DestroyImage(ImageRes& r);
    void DeferDestroyImage(ImageRes r);
    VkRenderPass RenderPassFor(VkFormat color, VkFormat depth, bool hasColor, bool hasDepth);
    Frame& Cur() { return frames_[frameSlot_]; }
    void AdvanceSlot() { frameSlot_ = (frameSlot_ + 1) % kFrames; }
    bool PrepareVisibility(const State& state);
    void CollectVisibility(Frame& frame);
    void EnsureRecording();
    void CheckAllocGeneration(const char* what);
    bool EnsureSetRoom(uint32_t needed = 1);
    bool Submit(bool wait, VkSemaphore waitSem = VK_NULL_HANDLE, VkSemaphore signalSem = VK_NULL_HANDLE);
    bool FrameReady();
    bool WaitFrame(Frame& f);
    bool CheckSyncResult(const char* operation, VkResult result);
    void RunGarbage(Frame& f);
    Alloc UploadAlloc(uint64_t size, uint64_t align = 256);
    void Transition(ImageRes& r, VkImageLayout want);
    void TransitionRaw(VkImage image, VkImageLayout& cur, VkImageLayout want, VkImageAspectFlags aspect);
    VkCommandBuffer Cmd() { EnsureRecording(); return Cur().cmd; }
    uint32_t WidenedGuestWidth() const;
    bool IsFrameTarget(const Target& t) const { return t.gw == guestW_ && t.gh == guestH_; }
    GuestExtent BoundExtent(const Surface& s) const;
    struct TargetSlot { uint32_t data; uint64_t key; uint32_t gw, gh; std::unordered_multimap<uint64_t, Target>::iterator it; bool sized; };
    TargetSlot FindTargetSlot(const Surface& s, bool depth, uint64_t alt);
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth);
    bool TargetStale(uint32_t data) const;
    void ReleaseTarget(std::unordered_multimap<uint64_t, Target>::iterator it);
    bool PatchLinear(Target& t);
    bool BindTargets(const State& s);
    bool PrepareAttachments(const State& s, Target* rt, Target* ds);
    void UploadTarget(Target& t, const Surface& s);
    ImageRes CreatePixelImage(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h, Host host);
    VkShaderModule CompileModule(const std::string& src, const char* entry, bool fragment, uint64_t& hash);
    void EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh);
    void EnsurePixelShader(const PixelKey& pk, DrawShaders& sh);
    VkPipeline EnsurePipeline(const PsoKey& k, VkShaderModule vs, VkShaderModule ps);
    VkPipeline EnsureBlitPipeline(VkFormat rtv, bool over, bool depthWrite = false, bool swap = false, uint32_t clearMask = 0, bool packDepth = false, bool colour = false);
    ImageRes* PackedDepth(Target& t) { return PackedDepth(t, t.w, t.h); }
    ImageRes* PackedDepth(Target& t, uint32_t w, uint32_t h);
    struct TargetMips {
        ImageRes img;
        uint32_t levels = 0;
        uint64_t written = 0;
    };
    std::unordered_map<uint32_t, TargetMips> targetMips_;
    VkImageView BindTargetMips(const TextureDesc& d, Target& t, uint32_t& levels);
    void CopyToLevel(ImageRes& src, ImageRes& dst, uint32_t level);
    VkPipeline CreatePostProcessPipeline(const std::string& vertex, const char* vertexEntry,
                                         const std::string& pixel, const char* pixelEntry, VkFormat rtv);
    VkPipeline EnsureSmaaPipeline(int pass, VkFormat rtv);
    bool EnsureSmaaResources(uint32_t w, uint32_t h);
    void RunSmaa(Target& target);
    void RunCas(Target& target, float sharpness);
    VkSampler GetSampler(const VkSamplerCreateInfo& ci, const float* customBorder = nullptr);
    VkSampler StageSamplerFor(const State& s, int i, const DrawTextures& stages, bool clampCoords);
    bool BindStageTextures(const State& s, DrawTextures& stages);
    VkImageView BindTexture(const State& s, int stage, DrawTextures& stages);
    VkImageView BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box, DrawTextures& stages);
    VkImageView BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, DrawTextures& stages);
    bool CreateTexImage(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint32_t overlayScale = 1);
    bool UploadTexImage(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p, const uint32_t* colours);
    ImageRes Feedback(Target& t);
    void FillConstants(const State& s, const DrawShaders& sh, const DrawTextures& stages, GuestExtent size, DrawConstants& c);
    void BindDrawSet(VkDescriptorSet set, const Alloc& vc, const Alloc& dc);
    VkDeviceSize uniformAlignment_ = 256;
    VkDescriptorSet AllocDrawSet(VkBuffer vcBuf, VkBuffer dcBuf,
                                 const DrawTextures& stages, const std::array<VkSampler, 4>& samplers,
                                 VkDeviceSize sharedConstantSize = 0);
    void SetViewportScissor(const State& s, GuestExtent size, uint32_t targetW, uint32_t targetH);
    bool DrawGeometry(const Assembled& a);
    void LogDraw(const State& s, uint32_t prim, uint32_t count, const Assembled& a, const DrawShaders& sh, const DrawTextures& stages,
                 const DrawConstants& c, GuestExtent size);
    bool BeginTargetPass(Target* rt, Target* ds);
    void EndPass();
    VkImageView activeColor_ = VK_NULL_HANDLE, activeDepth_ = VK_NULL_HANDLE;
    bool targetPassActive_ = false;
    VkDescriptorSet activeSet_ = VK_NULL_HANDLE;
    uint32_t activeVertexOffset_ = 0, activeDrawOffset_ = 0;
    VkPipeline activeDrawPipeline_ = VK_NULL_HANDLE;
    VkBuffer activeVertexBuffer_ = VK_NULL_HANDLE;
    VkDeviceSize activeStreamOffset_ = 0;
    VkBuffer activeIndexBuffer_ = VK_NULL_HANDLE;
    VkIndexType activeIndexType_ = VK_INDEX_TYPE_UINT16;
    VkViewport activeViewport_{};
    VkRect2D activeScissor_{};
    std::array<float, 4> activeBlend_{};
    bool drawStateSet_ = false;
    bool PrepareBlitSource(ImageRes& src, bool gamma);
    void BlitInto(Target& dst, ImageRes& src, const float uv[4], bool gamma, bool alpha, uint32_t taps, float mul, bool over);
    void BlitToImage(VkFormat rtvFormat, uint32_t w, uint32_t h, ImageRes& src, const float uv[4],
                     bool gamma, bool alpha, uint32_t taps, float mul, bool over, const std::array<float, 4>* viewportRect,
                     bool swap = false, const float* colour = nullptr);
    ImageRes ShrinkImage(ImageRes& src, uint32_t w, uint32_t h, uint32_t taps, float mul, ImageRes* reuse = nullptr);
    bool ReadBackImage(ImageRes& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
    void ReleaseReadBackImage(ImageRes& image);
    void AuditTransfers();
    void AuditDraw(const State& s, const PixelKey& pk, const DrawTextures& stages, const DrawConstants& c);
    ImageRes* ResolveLinear(Target& t);
    ImageRes PrepareCopySource(Target& t, ImageRes* reuseDown);
    bool DepthCopyDraw(const State& s);
    void UploadGammaRamp();
    void BlitFrame(Target& t, ImageRes& source, uint32_t w, uint32_t h);
    void RenderUi(VkCommandBuffer cmd, std::span<const app::ButtonPrompt> prompts);
    void ApplySettings();
    void ReleaseOldTextures();
    void CountFps();
    void LogPerf();
    void PeriodicCapture(Target* front);
    void SavePipelineCache();
    void CapSaveColor(Target& t, const char* name);
    void CapSaveColorAs(Target& t, const std::filesystem::path& file);
    void CapStep(const Surface& rt);
    void Destroy();

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t qfamily_ = 0;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat swapFormat_ = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D swapDrawable_{};
    std::vector<VkImage> swapImages_;
    std::vector<VkImageView> swapViews_;
    std::vector<VkFramebuffer> swapFbs_;
    std::vector<VkSemaphore> swapPresentReady_;
    VkRenderPass swapPass_ = VK_NULL_HANDLE;
    bool swapVsync_ = true;
    bool swapStale_ = false;  // acquire/present said SUBOPTIMAL: recreate at the next present boundary
    bool presentationFailed_ = false;
    std::atomic<bool> syncFailed_{false};  // also read by DeliverLate on the title thread
    ImageRes offscreen_;
    VkFramebuffer offscreenFb_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    Frame frames_[kFrames];
    VkQueryPool timingQueries_ = VK_NULL_HANDLE;
    uint32_t timestampBits_ = 0;
    double timestampPeriod_ = 0;
    std::array<uint64_t, 7> drawStageNs_{};
    uint64_t textureSignatureNs_ = 0;
    uint64_t frame_ = 0, presents_ = 0;
    uint32_t frameSlot_ = 0;
    bool preciseVisibility_ = false, logicOp_ = false, linearResolve_ = false;
    VisibilityTimeline visibility_;
    bool recording_ = false; uint64_t segmentGen_ = 0;  // bumped every time EnsureRecording opens a segment
    // D2: submissions successfully queued, published by Submit (render thread) after
    // vkQueueSubmit and read by DeliverLate (title thread). This atomic counter, plus
    // the VkFence each Late slot resolved at record time, replaces the old submitFences_
    // unordered_map that DeliverLate find()ed while Submit inserted/erased it: there is
    // no shared mutable container left to race, and Submit pays one atomic store per
    // segment, nothing per draw.
    std::atomic<uint64_t> submitCounter_{0};
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache_ = VK_NULL_HANDLE;
    std::filesystem::path pipelineCacheFile_;
    bool pipelineCacheDirty_ = false;
    ImageRes smaaAreaTex_, smaaSearchTex_, smaaEdges_, smaaBlend_;
    std::array<VkPipeline, 3> smaaPipelines_{};
    VkPipeline casPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool imguiPool_ = VK_NULL_HANDLE;
    VkFormat depthFormat_ = VK_FORMAT_UNDEFINED;
    bool depth16_ = false, float16Depth_ = false, float24Depth_ = false;
    uint32_t maxTextureExtent_ = 0;
    VkExtent2D maxTargetExtent_{};
    float maxAnisotropy_ = 1;
    bool shaderClipDistance_ = false;
    bool floatDepthBias_ = false;
    bool customBorderColor_ = false;
    bool anisotropy_ = false, fillNonSolid_ = false, bc_ = false;
    std::unordered_map<uint64_t, VkShaderModule> modules_;
    // D4: hashes whose HLSL failed to compile this run (kept out of modules_, which
    // never holds a null module); a vkCreateShaderModule failure is not put here, so
    // the next bind retries it instead of caching the failure.
    std::unordered_set<uint64_t> failedModules_;
    std::unordered_map<uint64_t, uint64_t> shaderSrc_;
    // Successful pipelines and modules live for the lifetime of the device.
    PsoKey lastPipelineKey_{};
    VkPipeline lastPipeline_ = VK_NULL_HANDLE;
    PixelKey lastPixelKey_{};
    VkShaderModule lastPixel_ = VK_NULL_HANDLE;
    uint64_t lastPixelHash_ = 0;
    std::unordered_map<uint64_t, VkPipeline> pipelines_, blitPipelines_;
    std::unordered_map<uint64_t, VkRenderPass> passes_;
    std::unordered_map<uint64_t, VkSampler> samplers_;
    struct SamplerKey {
        std::array<uint32_t, kTssMaxMipLevel + 1> filtering;
        uint32_t border, anisotropy, comparison;
        bool clamp, overlay;
        bool operator==(const SamplerKey&) const = default;
    };
    struct RecentSampler {
        SamplerKey key{};
        VkSampler sampler = VK_NULL_HANDLE;
    };
    std::array<RecentSampler, 4> recentSamplers_{};
    std::unordered_multimap<uint64_t, Target> targets_;
    uint64_t surfaceVersion_ = 0;
    uint64_t writeSeq_ = 0;
    void Written(Target& t) {
        t.drawn = t.resolveDirty = true;
        t.version = ++surfaceVersion_;
        t.writeSeq = ++writeSeq_;
    }
    std::unordered_map<uint32_t, uint64_t> targetUsed_;
    std::unordered_map<VkDeviceMemory, TextureBlock> textureBlocks_;
    std::unordered_map<TextureKey, Tex, TextureKeyHash> textures_;
    // Rehash preserves nodes. Invalidate all stage pointers on eviction.
    std::array<decltype(textures_)::value_type*, 4> recentTextures_{};
    std::unordered_map<uint32_t, Late> late_;
    // Recursive because Submit (which can run nested inside RecordLate's
    // PrepareCopySource flush) may need it on its D7 failure path while RecordLate
    // already holds it.
    std::recursive_mutex lateLock_;
    std::atomic<uint64_t> presentsSeen_{0};
    Target* boundRt_ = nullptr;
    Target* boundDs_ = nullptr;
    Target* drawRt_ = nullptr;
    Target* drawDs_ = nullptr;
    uint32_t guestW_ = 640, guestH_ = 480, bbW_ = 0, bbH_ = 0;
    float scale_ = 1.0f, widen_ = 1.0f, hostAspect_ = 0.0f;
    ImageRes lut_;
    uint8_t ramp_[768] = {};
    bool rampDirty_ = false, gamma_ = false;
    ImageRes nullImage_;
    VkSampler nullSampler_ = VK_NULL_HANDLE;
    Assembled asm_;
    FILE* cap_ = nullptr;
    std::filesystem::path capDir_;
    uint32_t capI_ = 0, capRt_ = 0;
    double fps_ = 0;
    std::chrono::steady_clock::time_point fpsT_ = std::chrono::steady_clock::now();
    uint64_t fpsN_ = 0;
    VkPerfClock::time_point perfT_ = VkPerfClock::now();
    uint64_t perfFrames_ = 0;
    uint64_t presentLogged_ = 0;
    bool destroyed_ = false;
};
}  // namespace

// The handover functions of vulkan.h: external, in gpu::, over the anonymous state above.
void SetVulkanInstanceExtensions(const char* const* extensions, uint32_t count) {
    std::lock_guard lock(g_handover_lock);
    g_extension_storage.clear(); g_extensions.clear();
    for (uint32_t i = 0; i < count; i++) g_extension_storage.emplace_back(extensions[i]);
    for (auto& e : g_extension_storage) g_extensions.push_back(e.c_str());
}
VkInstance VulkanInstance() {
    std::lock_guard lock(g_handover_lock);
    if (g_instance) return g_instance;
    std::vector<const char*> exts = g_extensions;
    auto add = [&](const char* name) {
        if (std::find_if(exts.begin(), exts.end(), [&](const char* e) { return !std::strcmp(e, name); }) == exts.end()) exts.push_back(name);
    };
    add(VK_KHR_SURFACE_EXTENSION_NAME);
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> avail(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, avail.data());
    for (auto& a : avail) if (!std::strcmp(a.extensionName, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) add(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    std::vector<const char*> layers;
    if (VkDebugEnabled()) {
        uint32_t lcount = 0; vkEnumerateInstanceLayerProperties(&lcount, nullptr);
        std::vector<VkLayerProperties> lavail(lcount); vkEnumerateInstanceLayerProperties(&lcount, lavail.data());
        bool haveLayer = false;
        for (auto& l : lavail) if (!std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation")) haveLayer = true;
        if (haveLayer) layers.push_back("VK_LAYER_KHRONOS_validation");
        else LOGW("vulkan: XBE_VK_DEBUG set but VK_LAYER_KHRONOS_validation is not available");
        bool haveDebug = false;
        for (auto& a : avail) if (!std::strcmp(a.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) haveDebug = true;
        if (haveDebug) add(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        else LOGW("vulkan: XBE_VK_DEBUG set but VK_EXT_debug_utils is not available");
    }
    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "xbe-recomp"; appInfo.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &appInfo; ci.enabledExtensionCount = uint32_t(exts.size()); ci.ppEnabledExtensionNames = exts.data();
    ci.enabledLayerCount = uint32_t(layers.size()); ci.ppEnabledLayerNames = layers.data();
    VkDebugUtilsMessengerCreateInfoEXT msgCi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    if (VkDebugEnabled() && !layers.empty()) {
        msgCi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        msgCi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        msgCi.pfnUserCallback = VkDebugCallback;
        ci.pNext = &msgCi;
    }
    if (vkCreateInstance(&ci, nullptr, &g_instance) != VK_SUCCESS) { LOGE("vulkan: vkCreateInstance failed"); g_instance = VK_NULL_HANDLE; return g_instance; }
    if (VkDebugEnabled() && !layers.empty() && g_instance) {
        auto fn = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(g_instance, "vkCreateDebugUtilsMessengerEXT"));
        if (fn && fn(g_instance, &msgCi, nullptr, &g_vkMessenger) != VK_SUCCESS) g_vkMessenger = VK_NULL_HANDLE;
        LOGI("vulkan: XBE_VK_DEBUG validation layer + debug utils enabled (messenger %p)", (void*)g_vkMessenger);
    }
    return g_instance;
}
void SetVulkanSurface(VkInstance instance, VkSurfaceKHR surface) {
    std::lock_guard lock(g_handover_lock);
    g_instance = instance; g_surface = surface;
    g_handles.instance = instance; g_handles.surface = surface;
}
VkSurfaceKHR VulkanSurface() { std::lock_guard lock(g_handover_lock); return g_surface; }
VkResult WaitForVulkanIdle(VkDevice device) {
    return QueueCall(vkDeviceWaitIdle, device);
}

VulkanHandles GetVulkanHandles() {
    std::lock_guard lock(g_handover_lock);
    return g_handles;
}

namespace {
uint32_t VulkanBackend::FindMemory(uint32_t typeBits, VkMemoryPropertyFlags props) const {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(physical_, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
    // D6: no match is UINT32_MAX, never type 0: type 0 may not be in typeBits at all, and
    // every caller now bails on the sentinel instead of binding/mapping through it.
    return UINT32_MAX;
}
uint32_t VulkanBackend::FindHostMemory(uint32_t typeBits, bool& coherent) const {
    coherent = true;
    uint32_t t = FindMemory(typeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t != UINT32_MAX) return t;
    // D6: fall back to HOST_VISIBLE alone, not to an arbitrary type; the caller then
    // flushes before GPU reads and invalidates before CPU reads.
    coherent = false;
    return FindMemory(typeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
}
VkImageView VulkanBackend::MakeView(VkImage image, VkFormat fmt, VkImageViewType type, VkImageAspectFlags aspect,
                                    uint32_t levels, uint32_t layers, VkComponentMapping components) {
    VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ci.image = image; ci.viewType = type; ci.format = fmt;
    ci.components = components;
    ci.subresourceRange.aspectMask = aspect; ci.subresourceRange.levelCount = levels; ci.subresourceRange.layerCount = layers;
    VkImageView view = VK_NULL_HANDLE; vkCreateImageView(device_, &ci, nullptr, &view); return view;
}
ImageRes VulkanBackend::CreateImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                                    uint32_t layers, VkImageType type, uint32_t mips, bool guestTexture) {
    // AuditDraw reads sampled BGRA uploads as well as render targets. Request
    // transfer-source capability when creating them, only in that diagnostic.
    if (fmt == kBgra && std::getenv("XBE_VK_AUDIT_DIR")) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ImageRes r; r.format = fmt; r.w = std::max(w, 1u); r.h = std::max(h, 1u); r.layers = layers;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = type; ci.format = fmt; ci.extent = {r.w, r.h, type == VK_IMAGE_TYPE_3D ? layers : 1};
    ci.mipLevels = mips; ci.arrayLayers = type == VK_IMAGE_TYPE_3D ? 1 : layers; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = usage; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (layers == 6 && type == VK_IMAGE_TYPE_2D) ci.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    VkComponentMapping components{};
    if (fmt == VK_FORMAT_R16_UNORM) {
        // Guest Y16 is sampled as (1, Y, Y, 1). Keep the unsigned scalar at 16 bits.
        components = {VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R,
                      VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
        constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        VkFormatProperties formatProps{};
        vkGetPhysicalDeviceFormatProperties(physical_, fmt, &formatProps);
        if ((formatProps.optimalTilingFeatures & required) != required) {
            LOG_FIRST(4, "vulkan: Y16 needs R16_UNORM sampling, linear filtering and transfer destination support");
            return r;
        }
        VkImageFormatProperties imageProps{};
        const VkResult supported = vkGetPhysicalDeviceImageFormatProperties(
            physical_, fmt, ci.imageType, ci.tiling, ci.usage, ci.flags, &imageProps);
        if (supported != VK_SUCCESS || ci.extent.width > imageProps.maxExtent.width ||
            ci.extent.height > imageProps.maxExtent.height || ci.extent.depth > imageProps.maxExtent.depth ||
            ci.mipLevels > imageProps.maxMipLevels || ci.arrayLayers > imageProps.maxArrayLayers ||
            !(imageProps.sampleCounts & ci.samples)) {
            LOG_FIRST(4, "vulkan: unsupported Y16 image %ux%ux%u, %u levels, %u layers (VkResult %d)",
                      ci.extent.width, ci.extent.height, ci.extent.depth, ci.mipLevels, ci.arrayLayers, int(supported));
            return r;
        }
    }
    const VkResult created = vkCreateImage(device_, &ci, nullptr, &r.image);
    if (created != VK_SUCCESS) {
        r.image = VK_NULL_HANDLE;
        LOG_FIRST(8, "vulkan: image %ux%ux%u format %d creation failed (%d)",
                  ci.extent.width, ci.extent.height, ci.extent.depth, int(fmt), int(created));
        return r;
    }
    VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    requirements.pNext = &dedicated;
    VkImageMemoryRequirementsInfo2 request{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
    request.image = r.image;
    vkGetImageMemoryRequirements2(device_, &request, &requirements);
    const auto& mr = requirements.memoryRequirements;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size; ai.memoryTypeIndex = FindMemory(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    // D6: bail cleanly (destroying the partial image) when no type fits, allocation
    // fails, or the bind fails, instead of handing out an image bound to nothing.
    VkResult allocated = VK_ERROR_FEATURE_NOT_PRESENT;
    VkMemoryDedicatedAllocateInfo single{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    single.image = r.image;
    if (dedicated.requiresDedicatedAllocation || dedicated.prefersDedicatedAllocation) ai.pNext = &single;
    if (ai.memoryTypeIndex != UINT32_MAX) {
        if (guestTexture && !ai.pNext && mr.size <= 65536 && mr.alignment <= 65536) {
            const auto stride = std::bit_ceil(std::max(mr.size, mr.alignment));
            for (auto& [memory, block] : textureBlocks_) {
                if (block.type != ai.memoryTypeIndex || block.stride != stride || !block.free) continue;
                r.mem = memory;
                r.offset = stride * std::countr_zero(block.free);
                block.free &= block.free - 1;
                r.pooled = true;
                break;
            }
            if (!r.pooled) {
                auto page = ai;
                page.allocationSize = 64 * stride;
                if (vkAllocateMemory(device_, &page, nullptr, &r.mem) == VK_SUCCESS) {
                    textureBlocks_.emplace(r.mem, TextureBlock{ai.memoryTypeIndex, stride, UINT64_MAX - 1});
                    r.pooled = true;
                }
            }
        }
        allocated = r.pooled ? VK_SUCCESS : vkAllocateMemory(device_, &ai, nullptr, &r.mem);
    }
    if (allocated != VK_SUCCESS) {
        LOG_FIRST(8, "vulkan: image %ux%u format %d allocation of %llu bytes failed (%d)", r.w, r.h, int(fmt),
                  static_cast<unsigned long long>(mr.size), int(allocated));
        vkDestroyImage(device_, r.image, nullptr); r.image = VK_NULL_HANDLE; return r;
    }
    if (vkBindImageMemory(device_, r.image, r.mem, r.offset) != VK_SUCCESS) { DestroyImage(r); return r; }
    VkImageViewType vt = type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D : layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    r.view = MakeView(r.image, fmt, vt, aspect, mips, type == VK_IMAGE_TYPE_3D ? 1 : layers, components);
    if (!r.view) { DestroyImage(r); return r; }
    if (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
        r.srvView = MakeView(r.image, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1);
        if (!r.srvView) { DestroyImage(r); return r; }
    }
    return r;
}
void VulkanBackend::DestroyImage(ImageRes& r) {
    if (!device_) return;
    if (r.stencilView) vkDestroyImageView(device_, r.stencilView, nullptr);
    if (r.srvView) vkDestroyImageView(device_, r.srvView, nullptr);
    if (r.view) vkDestroyImageView(device_, r.view, nullptr);
    if (r.image) vkDestroyImage(device_, r.image, nullptr);
    if (r.pooled) {
        auto& block = textureBlocks_.at(r.mem);
        block.free |= uint64_t(1) << (r.offset / block.stride);
        if (block.free == UINT64_MAX) {
            textureBlocks_.erase(r.mem);
            vkFreeMemory(device_, r.mem, nullptr);
        }
    } else if (r.mem) vkFreeMemory(device_, r.mem, nullptr);
    r = ImageRes{};
}
void VulkanBackend::DeferDestroyImage(ImageRes r) { if (r.image) Cur().garbage.push_back([this, r]() mutable { DestroyImage(r); }); }
void VulkanBackend::TransitionRaw(VkImage image, VkImageLayout& cur, VkImageLayout want, VkImageAspectFlags aspect) {
    if (cur == want) return;
    EndPass();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = cur; b.newLayout = want; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image; b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS; b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    auto stageAccess = [](VkImageLayout l, VkAccessFlags& a, VkPipelineStageFlags& s) {
        switch (l) {
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: a = VK_ACCESS_TRANSFER_WRITE_BIT; s = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: a = VK_ACCESS_TRANSFER_READ_BIT; s = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: a = VK_ACCESS_SHADER_READ_BIT; s = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; break;
            case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: a = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT; s = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; break;
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                a = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
                s = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                break;
            case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: a = 0; s = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT; break;
            default: a = 0; s = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; break;
        }
    };
    VkAccessFlags sa, da; VkPipelineStageFlags ss, ds; stageAccess(cur, sa, ss); stageAccess(want, da, ds);
    b.srcAccessMask = sa; b.dstAccessMask = da;
    vkCmdPipelineBarrier(Cmd(), ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
    cur = want;
}
void VulkanBackend::Transition(ImageRes& r, VkImageLayout want) {
    bool depth = r.format == VK_FORMAT_D24_UNORM_S8_UINT || r.format == VK_FORMAT_D32_SFLOAT_S8_UINT || r.format == VK_FORMAT_D32_SFLOAT || r.format == VK_FORMAT_D16_UNORM;
    VkImageAspectFlags aspect = depth ? DepthAspects(r.format) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT);
    TransitionRaw(r.image, r.layout, want, aspect);
}
VkRenderPass VulkanBackend::RenderPassFor(VkFormat color, VkFormat depth, bool hasColor, bool hasDepth) {
    uint64_t key = (uint64_t(hasColor) << 63) | (uint64_t(hasDepth) << 62) | (uint64_t(color) << 20) | uint64_t(depth);
    auto it = passes_.find(key); if (it != passes_.end()) return it->second;
    VkAttachmentDescription at[2]{}; VkAttachmentReference refs[2]{}; uint32_t n = 0;
    const VkAttachmentReference* colorRef = nullptr; const VkAttachmentReference* depthRef = nullptr;
    if (hasColor) {
        at[n].format = color; at[n].samples = VK_SAMPLE_COUNT_1_BIT; at[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        at[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE; at[n].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        at[n].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; refs[n] = {n, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        colorRef = &refs[n]; n++;
    }
    if (hasDepth) {
        at[n].format = depth; at[n].samples = VK_SAMPLE_COUNT_1_BIT; at[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        at[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at[n].stencilLoadOp = HasStencil(depth) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at[n].stencilStoreOp = HasStencil(depth) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at[n].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        at[n].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; refs[n] = {n, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        depthRef = &refs[n]; n++;
    }
    VkSubpassDescription sub{}; sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = hasColor ? 1 : 0; sub.pColorAttachments = colorRef; sub.pDepthStencilAttachment = depthRef;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep.dstStageMask = dep.srcStageMask;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = dep.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = n; ci.pAttachments = at; ci.subpassCount = 1; ci.pSubpasses = &sub; ci.dependencyCount = 1; ci.pDependencies = &dep;
    VkRenderPass rp = VK_NULL_HANDLE; vkCreateRenderPass(device_, &ci, nullptr, &rp); passes_[key] = rp; return rp;
}
void VulkanBackend::EnsureRecording() {
    if (recording_) return;
    Frame& f = Cur();
    // Entry points and synchronous submissions establish retirement before a segment is opened.
    assert(!f.fencePending && !syncFailed_.load(std::memory_order_relaxed));
    vkResetCommandBuffer(f.cmd, 0); vkResetDescriptorPool(device_, f.pool, 0); f.used = 0; f.sets = 0; f.recentSet = nullptr; f.drawSets.clear(); f.gen = ++segmentGen_; f.uploadFlushMems.clear();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(f.cmd, &bi); recording_ = true;
    if (timingQueries_) {
        const uint32_t first = uint32_t(&f - frames_) * 2;
        vkCmdResetQueryPool(f.cmd, timingQueries_, first, 2);
        vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timingQueries_, first);
    }
}
// An allocation is only valid in the segment that will record its use: it must be
// handed out while that segment is open, stamped with its generation. Anything
// handed out before EnsureRecording opens the segment is reset away by it - the
// upload ring offset is reused and the descriptor set freed - which is the stale
// case this counts. Both allocators call EnsureRecording first, so this stays 0;
// it fires if that ordering is ever broken again.
void VulkanBackend::CheckAllocGeneration(const char* what) {
    Frame& f = Cur();
    if (recording_ && f.gen == segmentGen_) return;
    g_vkPerf.staleAlloc++;
    LOG_FIRST(16, "vulkan: stale %s allocation: no open segment (frame gen %llu, segment gen %llu, present %llu)", what, (unsigned long long)f.gen, (unsigned long long)segmentGen_, (unsigned long long)presents_);
}
// Outside any render pass, before work that allocates a descriptor set (and before
// its uploads, since a flush restarts the upload ring as well): a segment that has
// used its pool is submitted here, because inside a pass it cannot be.
bool VulkanBackend::EnsureSetRoom(uint32_t needed) {
    return !syncFailed_.load(std::memory_order_relaxed) &&
           (!recording_ || (Cur().sets + needed <= kSetsPerSegment && visibility_.QueryCount() < kSetsPerSegment) || Submit(true));
}
void VulkanBackend::RunGarbage(Frame& f) {
    // Attachment views may be in this segment's deferred destruction list.
    for (const auto& fb : f.framebuffers) vkDestroyFramebuffer(device_, fb.framebuffer, nullptr);
    f.framebuffers.clear();
    for (auto& fn : f.garbage) fn();
    f.garbage.clear();
}
bool VulkanBackend::CheckSyncResult(const char* operation, VkResult result) {
    if (result == VK_SUCCESS) return true;
    syncFailed_.store(true, std::memory_order_release);
    LOGE("vulkan: %s failed (%d); stopping renderer before reusing submitted resources", operation, int(result));
    app::RequestQuit("vulkan: GPU synchronization failed");
    return false;
}
bool VulkanBackend::FrameReady() {
    if (syncFailed_.load(std::memory_order_relaxed)) return false;
    Frame& f = Cur();
    return !f.fencePending || WaitFrame(f);
}
void VulkanBackend::ClearVisibility() {
    if (!syncFailed_.load(std::memory_order_relaxed)) visibility_.Clear();
}
void VulkanBackend::ReportVisibility(VisibilityResult result) {
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    visibility_.Report(std::move(result));
    if (!visibility_.QueryCount()) {
        visibility_.Seal();
    } else if (Submit(false)) {
        // Let the GPU make progress even if the guest polls before Present.
        AdvanceSlot();
    }
}
bool VulkanBackend::VisibilityInFlight() const {
    if (syncFailed_.load(std::memory_order_relaxed)) return false;
    for (const auto& frame : frames_) if (frame.visibility) return true;
    return false;
}
void VulkanBackend::PollVisibility() {
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    for (auto& frame : frames_) {
        if (!frame.visibility) continue;
        const VkResult status = vkGetFenceStatus(device_, frame.fence);
        if (status == VK_SUCCESS) CollectVisibility(frame);
        else if (status != VK_NOT_READY && !CheckSyncResult("vkGetFenceStatus for visibility", status)) return;
    }
}
void VulkanBackend::CollectVisibility(Frame& frame) {
    if (!frame.visibility) return;
    std::vector<uint64_t> counts(frame.visibility->queries);
    const VkResult status = vkGetQueryPoolResults(device_, frame.visibilityPool, 0,
        frame.visibility->queries, counts.size() * sizeof(uint64_t), counts.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (status != VK_SUCCESS) {
        LOG_FIRST(8, "vulkan: precise visibility result unavailable (%d)", int(status));
        counts.clear();
    }
    visibility_.Complete(frame.visibility, std::move(counts));
    frame.visibility.reset();
}
bool VulkanBackend::PrepareVisibility(const State& s) {
    const auto native = [&](const Target* t) {
        return !t || (t->dx == 0 &&
                      NativeVisibilityExtent(t->w, t->h, t->gw, t->gh, s.draw_horizontal_scale, s.super_x, s.super_y));
    };
    if (!preciseVisibility_ || !native(boundRt_) || !native(boundDs_) ||
        s.raster_domain != RasterDomain::Native ||
        ((s.rs[kRsZEnable] || s.rs[kRsStencilEnable]) && !boundDs_) ||
        (s.rs[kRsStencilEnable] && !HasStencil(boundDs_->res.format))) {
        LOG_FIRST(4, "vulkan: visibility needs precise queries and native, compatible attachments; for host scaling use XBE_NATIVE_VISIBILITY=1 at launch");
        return false;
    }
    Frame& frame = Cur();
    if (!frame.visibilityPool) {
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = kSetsPerSegment;
        VkQueryPool pool = VK_NULL_HANDLE;
        if (vkCreateQueryPool(device_, &info, nullptr, &pool) != VK_SUCCESS) {
            LOG_FIRST(4, "vulkan: could not create precise visibility query pool");
            return false;
        }
        frame.visibilityPool = pool;
    }
    // At most one query is recorded per descriptor-backed guest draw.
    if (!visibility_.QueryCount()) {
        EndPass();
        vkCmdResetQueryPool(Cmd(), frame.visibilityPool, 0, kSetsPerSegment);
    }
    return true;
}
bool VulkanBackend::WaitFrame(Frame& f) {
    if (f.fencePending) {
        const VkResult result = CompleteFrameFence(f.fencePending, [&] {
            return vkWaitForFences(device_, 1, &f.fence, VK_TRUE, UINT64_MAX);
        });
        if (!CheckSyncResult("vkWaitForFences", result)) return false;
        CollectVisibility(f);
        if (timingQueries_) {
            uint64_t ticks[2]{};
            const uint32_t first = uint32_t(&f - frames_) * 2;
            if (vkGetQueryPoolResults(device_, timingQueries_, first, 2, sizeof(ticks),
                                      ticks, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                const uint64_t mask = UINT64_MAX >> (64 - timestampBits_);
                const uint64_t elapsed = (ticks[1] - ticks[0]) & mask;
                video_trace::RenderEvent("gpu_segment", f.timingSubmit, f.timingPresent,
                                   uint64_t(double(elapsed) * timestampPeriod_), f.gen);
            }
        }
    }
    RunGarbage(f);
    return true;
}
void VulkanBackend::DiscardRecordedLate() {
    // D7/D3: called only when a segment never reached the queue. Every Late slot
    // stamped ahead of submitCounter_ was recorded into that segment and will never
    // run, so clear its stamp: DeliverLate must not deliver its buffer, and
    // RecordLate may reuse the slot (the GPU never wrote it).
    std::lock_guard lock(lateLock_);
    uint64_t submitted = submitCounter_.load(std::memory_order_acquire);
    for (auto& [data, l] : late_) {
        (void)data;
        for (int i = 0; i < kFrames; i++)
            if (l.fence[i] > submitted) { l.fence[i] = 0; l.submitFence[i] = VK_NULL_HANDLE; }
    }
}
bool VulkanBackend::Submit(bool wait, VkSemaphore waitSem, VkSemaphore signalSem) {
    EndPass();
    if (syncFailed_.load(std::memory_order_relaxed)) return false;
    if (!recording_) return !wait || !device_ || CheckSyncResult("vkQueueWaitIdle", QueueCall(vkQueueWaitIdle, queue_));
    Frame& f = Cur();
    auto visibility = visibility_.Seal();
    // A discarded segment may have changed the CPU's tracked image layouts.
    // Stop on any submit-path failure instead of recording against that state.
    const auto failSegment = [&](const char* operation, VkResult result) {
        visibility_.Complete(visibility, {});
        DiscardRecordedLate();
        return CheckSyncResult(operation, result);
    };
    if (timingQueries_)
        vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timingQueries_,
                            uint32_t(&f - frames_) * 2 + 1);
    const VkResult ended = vkEndCommandBuffer(f.cmd);
    recording_ = false;
    if (ended != VK_SUCCESS) return failSegment("vkEndCommandBuffer", ended);
    const VkResult reset = vkResetFences(device_, 1, &f.fence);
    if (reset != VK_SUCCESS) return failSegment("vkResetFences", reset);
    const auto flush = [&](VkDeviceMemory memory) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = memory;
        range.size = VK_WHOLE_SIZE;
        const VkResult result = vkFlushMappedMemoryRanges(device_, 1, &range);
        return result == VK_SUCCESS || failSegment("vkFlushMappedMemoryRanges", result);
    };
    if (!f.uploadCoherent && !flush(f.uploadMem)) return false;
    for (VkDeviceMemory memory : f.uploadFlushMems)
        if (!flush(memory)) return false;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &f.cmd;
    if (waitSem) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &waitSem; si.pWaitDstStageMask = &stage; }
    if (signalSem) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &signalSem; }
    const VkResult submitted = QueueCall(vkQueueSubmit, queue_, 1, &si, f.fence);
    if (submitted != VK_SUCCESS) return failSegment("vkQueueSubmit", submitted);
    f.fencePending = true;
    f.visibility = std::move(visibility);
    // D2: publish the submission only after vkQueueSubmit succeeded; DeliverLate
    // (title thread) reads this atomic and the per-slot VkFence, never a shared map.
    const uint64_t submission = submitCounter_.fetch_add(1, std::memory_order_release) + 1;
    if (timingQueries_) {
        f.timingSubmit = submission;
        f.timingPresent = presents_;
        video_trace::RenderEvent("gpu_submit", submission, presents_, f.gen);
    }
    if (wait) {
        if (!WaitFrame(f)) return false;
        f.used = 0;
    }
    return true;
}
void VulkanBackend::Flush() { if (Submit(true)) PollVisibility(); }
VulkanBackend::Alloc VulkanBackend::UploadAlloc(uint64_t size, uint64_t align) {
    // The ring belongs to the open segment: allocating after a submit but before the
    // next segment starts would hand out space that segment's reset then reuses.
    EnsureRecording(); CheckAllocGeneration("upload");
    Frame& f = Cur();
    uint64_t o = (f.used + align - 1) & ~(align - 1);
    if (o + size <= kUploadSize) { f.used = o + size; g_vkPerf.upload += size; return {f.upload, o, f.map + o}; }
    g_vkPerf.overflow++;
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = std::max<uint64_t>(size, 1);
    ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (vkCreateBuffer(device_, &ci, nullptr, &buf) != VK_SUCCESS) return {};
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(device_, buf, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    // D6: no suitable host memory, a failed allocate/bind, or a failed map hands out
    // nothing (callers already drop the draw on a null cpu) instead of arithmetic on null.
    bool coherent = true;
    ai.allocationSize = mr.size; ai.memoryTypeIndex = FindHostMemory(mr.memoryTypeBits, coherent);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device_, &ai, nullptr, &mem) != VK_SUCCESS) { vkDestroyBuffer(device_, buf, nullptr); return {}; }
    if (vkBindBufferMemory(device_, buf, mem, 0) != VK_SUCCESS) { vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); return {}; }
    void* p = nullptr;
    if (vkMapMemory(device_, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) { vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); return {}; }
    if (!coherent) f.uploadFlushMems.push_back(mem);  // D6: flushed in Submit
    f.garbage.push_back([this, buf, mem] { vkUnmapMemory(device_, mem); vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); });
    g_vkPerf.upload += size;
    return {buf, 0, static_cast<uint8_t*>(p)};
}
bool CheckInitResult(const char* operation, VkResult result) {
    if (result == VK_SUCCESS) return true;
    LOGE("vulkan: %s failed during initialization (%d)", operation, int(result));
    return false;
}
// ---- Init ----
bool VulkanBackend::Init(uint32_t width, uint32_t height) {
    guestW_ = width; guestH_ = height;
    instance_ = VulkanInstance();
    surface_ = VulkanSurface();
    if (!instance_) return false;
    if (!CreateDeviceAndSwap()) return false;
    {
        VkDescriptorSetLayoutBinding b[10]{};
        for (int i = 0; i < 10; i++) { b[i].binding = uint32_t(i); b[i].descriptorCount = 1; b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT; }
        b[0].descriptorType = b[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        for (int i = 2; i < 6; i++) b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        for (int i = 6; i < 10; i++) b[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 10; ci.pBindings = b;
        if (!CheckInitResult("vkCreateDescriptorSetLayout", vkCreateDescriptorSetLayout(device_, &ci, nullptr, &setLayout_))) return false;
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = 1; li.pSetLayouts = &setLayout_;
        if (!CheckInitResult("vkCreatePipelineLayout", vkCreatePipelineLayout(device_, &li, nullptr, &pipelineLayout_))) return false;
    }
    {
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; ci.queueFamilyIndex = qfamily_;
        if (!CheckInitResult("vkCreateCommandPool", vkCreateCommandPool(device_, &ci, nullptr, &pool_))) return false;
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto& f : frames_) {
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = pool_; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
            if (!CheckInitResult("vkAllocateCommandBuffers", vkAllocateCommandBuffers(device_, &ai, &f.cmd))) return false;
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            if (!CheckInitResult("vkCreateFence", vkCreateFence(device_, &fi, nullptr, &f.fence))) return false;
            if (!CheckInitResult("vkCreateSemaphore", vkCreateSemaphore(device_, &si, nullptr, &f.imageAvailable))) return false;
            // kSetsPerSegment sets of the one layout (2 uniform + 4 combined + 4
            // sampler descriptors each), so the set count is the only limit
            VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * kSetsPerSegment}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * kSetsPerSegment}, {VK_DESCRIPTOR_TYPE_SAMPLER, 4 * kSetsPerSegment}};
            VkDescriptorPoolCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            di.maxSets = kSetsPerSegment; di.poolSizeCount = 3; di.pPoolSizes = sizes;
            if (!CheckInitResult("vkCreateDescriptorPool", vkCreateDescriptorPool(device_, &di, nullptr, &f.pool))) return false;
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = kUploadSize;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
            // D6: a ring that cannot be created, allocated, bound or mapped fails Init
            // outright; otherwise UploadAlloc would hand out f.map + o on a null map and
            // the first draw's memcpy would fault. Partial handles are destroyed and
            // nulled so Destroy does not touch them again.
            if (vkCreateBuffer(device_, &bi, nullptr, &f.upload) != VK_SUCCESS) {
                LOGE("vulkan: upload ring buffer creation failed; Init fails (D6)");
                return false;
            }
            VkMemoryRequirements mr; vkGetBufferMemoryRequirements(device_, f.upload, &mr);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size; mai.memoryTypeIndex = FindHostMemory(mr.memoryTypeBits, f.uploadCoherent);
            if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device_, &mai, nullptr, &f.uploadMem) != VK_SUCCESS) {
                LOGE("vulkan: upload ring allocation failed (no host-visible memory type or out of memory); Init fails (D6)");
                vkDestroyBuffer(device_, f.upload, nullptr); f.upload = VK_NULL_HANDLE;
                return false;
            }
            if (vkBindBufferMemory(device_, f.upload, f.uploadMem, 0) != VK_SUCCESS ||
                vkMapMemory(device_, f.uploadMem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&f.map)) != VK_SUCCESS || !f.map) {
                LOGE("vulkan: upload ring bind/map failed; Init fails (D6)");
                f.map = nullptr;
                vkDestroyBuffer(device_, f.upload, nullptr); f.upload = VK_NULL_HANDLE;
                vkFreeMemory(device_, f.uploadMem, nullptr); f.uploadMem = VK_NULL_HANDLE;
                return false;
            }
        }
    }
    nullImage_ = CreateImage(1, 1, kBgra, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!nullImage_.Valid()) { LOGE("vulkan: could not create fallback texture"); return false; }
    {
        Transition(nullImage_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}; VkClearColorValue black{};
        vkCmdClearColorImage(Cmd(), nullImage_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        Transition(nullImage_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        if (!CheckInitResult("vkCreateSampler", vkCreateSampler(device_, &si, nullptr, &nullSampler_))) return false;
    }
    lut_ = CreateImage(256, 1, kBgra, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!lut_.Valid()) { LOGE("vulkan: could not create gamma texture"); return false; }
    for (int i = 0; i < 256; i++) ramp_[i] = ramp_[256 + i] = ramp_[512 + i] = uint8_t(i);
    rampDirty_ = true;
    if (diag::NativeVisibility()) {
        LOGI("vulkan: native visibility mode, using the guest raster size for this process");
    } else {
        scale_ = app::RenderScale(guestH_); widen_ = app::AspectWiden(); hostAspect_ = app::HostAspect();
    }
    {
        VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(physical_, &props);
        char prefix[64];
        std::snprintf(prefix, sizeof(prefix), "%04x-%04x-drv%08x-", props.vendorID,
                      props.deviceID, props.driverVersion);
        std::string key = prefix;
        constexpr char hex[] = "0123456789abcdef";
        for (const uint8_t byte : props.pipelineCacheUUID) {
            key += hex[byte >> 4];
            key += hex[byte & 15];
        }
        const auto cacheDir = app::UserdataDir() / "cache";
        SetSpirvCacheDir(cacheDir, key);
        pipelineCacheFile_ = cacheDir / key / "pipeline.bin";
        std::vector<uint8_t> blob;
        if (std::ifstream f(pipelineCacheFile_, std::ios::binary | std::ios::ate); f) {
            const auto bytes = f.tellg();
            if (bytes >= 32 && bytes <= std::streamoff(kMaxPipelineCacheBytes)) {
                blob.resize(size_t(bytes));
                f.seekg(0);
                if (!f.read(reinterpret_cast<char*>(blob.data()), std::streamsize(bytes)) ||
                    !CompatiblePipelineCache(blob, props)) blob.clear();
            }
            if (blob.empty()) LOGW("vulkan: ignoring invalid or incompatible pipeline cache");
        }
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        ci.initialDataSize = blob.size(); ci.pInitialData = blob.empty() ? nullptr : blob.data();
        VkResult created = vkCreatePipelineCache(device_, &ci, nullptr, &pipelineCache_);
        if (created != VK_SUCCESS && !blob.empty()) {
            LOGW("vulkan: pipeline cache rejected by driver (%d); retrying empty", int(created));
            ci.initialDataSize = 0; ci.pInitialData = nullptr;
            pipelineCache_ = VK_NULL_HANDLE;
            created = vkCreatePipelineCache(device_, &ci, nullptr, &pipelineCache_);
        }
        if (created != VK_SUCCESS) {
            pipelineCache_ = VK_NULL_HANDLE;
            LOGW("vulkan: could not create pipeline cache (%d)", int(created));
        }
        LOGR("Vulkan adapter: %s (vendor %04x device %04x, driver %u)", props.deviceName, props.vendorID, props.deviceID, props.driverVersion);
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024}};
        VkDescriptorPoolCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        di.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT; di.maxSets = 1024; di.poolSizeCount = 2; di.pPoolSizes = ps;
        if (surface_ && !CheckInitResult("vkCreateDescriptorPool for UI",
            vkCreateDescriptorPool(device_, &di, nullptr, &imguiPool_))) return false;
    }
    if (std::getenv("XBE_VK_AUDIT_DIR")) AuditTransfers();
    if (syncFailed_.load(std::memory_order_relaxed)) return false;
    PublishHandles();
    LOGI("vulkan: %ux%u guest, %ux%u window, render scale %.3f, HLSL->SPIR-V by DXC (libdxcompiler) with glslang fallback", width, height, bbW_, bbH_, scale_);
    return true;
}
bool VulkanBackend::CreateDeviceAndSwap() {
    uint32_t count = 0; vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count); vkEnumeratePhysicalDevices(instance_, &count, devices.data());
    int bestScore = -1; uint32_t bestFamily = 0;
    for (auto dev : devices) {
        VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(dev, &props);
        if (props.apiVersion < VK_API_VERSION_1_2) continue;
        uint32_t qcount = 0; vkGetPhysicalDeviceQueueFamilyProperties(dev, &qcount, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qcount); vkGetPhysicalDeviceQueueFamilyProperties(dev, &qcount, qfs.data());
        for (uint32_t i = 0; i < qcount; i++) {
            if (!(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            if (surface_) { VkBool32 present = VK_FALSE; vkGetPhysicalDeviceSurfaceSupportKHR(dev, i, surface_, &present); if (!present) continue; }
            int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 30 : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 20 : 10;
            VkPhysicalDeviceFeatures feats; vkGetPhysicalDeviceFeatures(dev, &feats);
            if (feats.textureCompressionBC) score += 5;
            if (score > bestScore) { bestScore = score; physical_ = dev; bestFamily = i; timestampBits_ = qfs[i].timestampValidBits; timestampPeriod_ = props.limits.timestampPeriod; }
            break;
        }
    }
    if (!physical_) { LOGE("vulkan: no Vulkan 1.2 physical device with a suitable graphics queue"); return false; }
    qfamily_ = bestFamily;
    VkPhysicalDeviceProperties limits; vkGetPhysicalDeviceProperties(physical_, &limits);
    uniformAlignment_ = std::max<VkDeviceSize>(256, limits.limits.minUniformBufferOffsetAlignment);
    maxAnisotropy_ = limits.limits.maxSamplerAnisotropy;
    maxTextureExtent_ = limits.limits.maxImageDimension2D;
    maxTargetExtent_ = {std::min(maxTextureExtent_, limits.limits.maxFramebufferWidth),
                        std::min(maxTextureExtent_, limits.limits.maxFramebufferHeight)};
    VkPhysicalDeviceFeatures feats; vkGetPhysicalDeviceFeatures(physical_, &feats);
    anisotropy_ = feats.samplerAnisotropy; fillNonSolid_ = feats.fillModeNonSolid; bc_ = feats.textureCompressionBC;
    std::vector<const char*> exts;
    if (surface_) exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    uint32_t extensionCount = 0;
    std::vector<VkExtensionProperties> extensions;
    if (vkEnumerateDeviceExtensionProperties(physical_, nullptr, &extensionCount, nullptr) == VK_SUCCESS) {
        extensions.resize(extensionCount);
        if (vkEnumerateDeviceExtensionProperties(physical_, nullptr, &extensionCount, extensions.data()) != VK_SUCCESS)
            extensions.clear();
    }
    auto hasExt = [&](const char* name) {
        return std::any_of(extensions.begin(), extensions.end(), [name](const auto& ext) {
            return std::strcmp(ext.extensionName, name) == 0;
        });
    };
    void* nextFeature = nullptr;
#ifdef VK_EXT_depth_bias_control
    VkPhysicalDeviceDepthBiasControlFeaturesEXT biasFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
    if (hasExt(VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        features.pNext = &biasFeatures;
        vkGetPhysicalDeviceFeatures2(physical_, &features);
        floatDepthBias_ = biasFeatures.depthBiasControl && biasFeatures.floatRepresentation;
        if (floatDepthBias_) {
            biasFeatures.leastRepresentableValueForceUnormRepresentation = VK_FALSE;
            biasFeatures.depthBiasExact = VK_FALSE;
            biasFeatures.pNext = nextFeature;
            nextFeature = &biasFeatures;
            exts.push_back(VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME);
        }
    }
#endif
#ifdef VK_EXT_custom_border_color
    VkPhysicalDeviceCustomBorderColorFeaturesEXT borderFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (hasExt(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        features.pNext = &borderFeatures;
        vkGetPhysicalDeviceFeatures2(physical_, &features);
        customBorderColor_ = borderFeatures.customBorderColors && borderFeatures.customBorderColorWithoutFormat;
        if (customBorderColor_) {
            borderFeatures.pNext = nextFeature;
            nextFeature = &borderFeatures;
            exts.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
        }
    }
#endif
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = qfamily_; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures want{}; want.samplerAnisotropy = anisotropy_; want.fillModeNonSolid = fillNonSolid_; want.textureCompressionBC = bc_; want.depthClamp = feats.depthClamp;
    want.occlusionQueryPrecise = feats.occlusionQueryPrecise;
    want.logicOp = feats.logicOp;
    shaderClipDistance_ = want.shaderClipDistance = feats.shaderClipDistance;
    logicOp_ = want.logicOp;
    preciseVisibility_ = want.occlusionQueryPrecise;
    VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    ci.queueCreateInfoCount = 1; ci.pQueueCreateInfos = &qi; ci.enabledExtensionCount = uint32_t(exts.size()); ci.ppEnabledExtensionNames = exts.data(); ci.pEnabledFeatures = &want;
    ci.pNext = nextFeature;
    if (vkCreateDevice(physical_, &ci, nullptr, &device_) != VK_SUCCESS) { LOGE("vulkan: vkCreateDevice failed"); return false; }
    vkGetDeviceQueue(device_, qfamily_, 0, &queue_);
    if (timestampBits_ && video_trace::RenderEnabled()) {
        VkQueryPoolCreateInfo queries{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
        queries.queryCount = 2 * kFrames;
        if (vkCreateQueryPool(device_, &queries, nullptr, &timingQueries_) != VK_SUCCESS)
            timingQueries_ = VK_NULL_HANDLE;
    }
    constexpr VkFormatFeatureFlags depthFeatures = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const auto supportsDepth = [&](VkFormat f) {
        VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(physical_, f, &fp);
        return (fp.optimalTilingFeatures & depthFeatures) == depthFeatures;
    };
    VkFormatProperties colorProps{};
    vkGetPhysicalDeviceFormatProperties(physical_, kBgra, &colorProps);
    constexpr VkFormatFeatureFlags linearBlit = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
         VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    linearResolve_ = (colorProps.optimalTilingFeatures & linearBlit) == linearBlit;
    float16Depth_ = supportsDepth(VK_FORMAT_D32_SFLOAT);
    float24Depth_ = supportsDepth(VK_FORMAT_D32_SFLOAT_S8_UINT);
    depth16_ = supportsDepth(VK_FORMAT_D16_UNORM);
    for (VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT}) {
        if (supportsDepth(f)) { depthFormat_ = f; break; }
    }
    if (surface_) {
        const VkResult result = CreateSwapchain();
        return result == VK_NOT_READY || result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_INCOMPLETE ||
            CheckInitResult("initial swapchain", result);
    }
    bbW_ = guestW_; bbH_ = guestH_; swapFormat_ = kBgra;
    swapPass_ = RenderPassFor(swapFormat_, VK_FORMAT_UNDEFINED, true, false);
    // headless: the swap pass above loads; the offscreen present still works, nothing is shown
    offscreen_ = CreateImage(bbW_, bbH_, swapFormat_, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = swapPass_; fi.attachmentCount = 1; fi.pAttachments = &offscreen_.view; fi.width = bbW_; fi.height = bbH_; fi.layers = 1;
    if (!offscreen_.Valid() || !swapPass_) {
        LOGE("vulkan: could not create offscreen present target");
        return false;
    }
    return CheckInitResult("vkCreateFramebuffer for offscreen present",
                           vkCreateFramebuffer(device_, &fi, nullptr, &offscreenFb_));
}
VkResult VulkanBackend::CreateSwapchain() {
    const VkExtent2D drawable = DrawableExtent();
    if (!drawable.width || !drawable.height) return VK_NOT_READY;
    VkSurfaceCapabilitiesKHR caps{};
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps);
    if (result != VK_SUCCESS) return result;
    if (!caps.maxImageExtent.width || !caps.maxImageExtent.height ||
        !caps.currentExtent.width || !caps.currentExtent.height) return VK_NOT_READY;
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    uint32_t fcount = 0;
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &fcount, nullptr);
    if (result != VK_SUCCESS) return result;
    if (!fcount) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    std::vector<VkSurfaceFormatKHR> formats(fcount);
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &fcount, formats.data());
    if (result != VK_SUCCESS) return result;
    formats.resize(fcount);
    if (formats.empty()) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkFormat desired = swapPass_ ? swapFormat_ : kBgra;
    auto match = std::find_if(formats.begin(), formats.end(), [&](const VkSurfaceFormatKHR& f) {
        return f.format == desired && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    if (match == formats.end())
        match = std::find_if(formats.begin(), formats.end(), [&](const VkSurfaceFormatKHR& f) { return f.format == desired; });
    auto chosen = match != formats.end() ? *match : formats.front();
    if (formats.size() == 1 && chosen.format == VK_FORMAT_UNDEFINED) chosen.format = desired;
    // The overlay and the presentation pipelines share a render pass for this format.
    if (swapPass_ && chosen.format != swapFormat_) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent = {std::clamp(drawable.width, caps.minImageExtent.width, caps.maxImageExtent.width),
                  std::clamp(drawable.height, caps.minImageExtent.height, caps.maxImageExtent.height)};
    }
    const bool vsync = app::Get().vsync;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!vsync) {
        uint32_t count = 0;
        result = vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &count, nullptr);
        if (result != VK_SUCCESS) return result;
        if (count) {
            std::vector<VkPresentModeKHR> modes(count);
            result = vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &count, modes.data());
            if (result != VK_SUCCESS) return result;
            modes.resize(count);
            for (auto m : modes) if (m == VK_PRESENT_MODE_MAILBOX_KHR) mode = m;
            for (auto m : modes) if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = m;
        }
    }
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (auto candidate : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                           VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR}) {
        if (caps.supportedCompositeAlpha & candidate) { alpha = candidate; break; }
    }
    if (swapchain_) {
        if (!Submit(true)) return VK_ERROR_DEVICE_LOST;
        result = WaitForVulkanIdle(device_);
        if (!CheckSyncResult("vkDeviceWaitIdle", result)) return result;
        DestroySwapchain();
    }
    uint32_t imageCount = std::max<uint32_t>(kFrames, caps.minImageCount);
    if (caps.maxImageCount) imageCount = std::min(imageCount, caps.maxImageCount);
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_; ci.minImageCount = imageCount; ci.imageFormat = chosen.format; ci.imageColorSpace = chosen.colorSpace;
    ci.imageExtent = extent; ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = alpha; ci.presentMode = mode; ci.clipped = VK_TRUE;
    result = vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_);
    if (result != VK_SUCCESS) { swapchain_ = VK_NULL_HANDLE; return result; }
    swapFormat_ = chosen.format;
    uint32_t n = 0;
    result = vkGetSwapchainImagesKHR(device_, swapchain_, &n, nullptr);
    if (result != VK_SUCCESS || !n) {
        DestroySwapchain();
        return result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    swapImages_.resize(n);
    result = vkGetSwapchainImagesKHR(device_, swapchain_, &n, swapImages_.data());
    if (result != VK_SUCCESS || !n) {
        DestroySwapchain();
        return result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    swapImages_.resize(n);
    if (!swapPass_) {
        VkAttachmentDescription at{}; at.format = swapFormat_; at.samples = VK_SAMPLE_COUNT_1_BIT;
        at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{}; sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
        // External dependencies make the UNDEFINED->COLOR_ATTACHMENT->PRESENT transitions
        // synchronised with the acquire semaphore (waited on at COLOR_ATTACHMENT_OUTPUT)
        // and with the present engine's read. Without them the layout transition is
        // unsynchronised and the presented image can be read while it is written.
        VkSubpassDependency deps[2]{};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL; deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].srcAccessMask = 0; deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].srcSubpass = 0; deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; deps[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; deps[1].dstAccessMask = 0;
        VkRenderPassCreateInfo ri{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        ri.attachmentCount = 1; ri.pAttachments = &at; ri.subpassCount = 1; ri.pSubpasses = &sub;
        ri.dependencyCount = 2; ri.pDependencies = deps;
        result = vkCreateRenderPass(device_, &ri, nullptr, &swapPass_);
        if (result != VK_SUCCESS) {
            swapPass_ = VK_NULL_HANDLE;
            DestroySwapchain();
            return result;
        }
    }
    swapViews_.assign(n, VK_NULL_HANDLE); swapFbs_.assign(n, VK_NULL_HANDLE);
    swapPresentReady_.assign(n, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < n; i++) {
        swapViews_[i] = MakeView(swapImages_[i], swapFormat_, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = swapPass_; fi.attachmentCount = 1; fi.pAttachments = &swapViews_[i]; fi.width = extent.width; fi.height = extent.height; fi.layers = 1;
        result = swapViews_[i] ? vkCreateFramebuffer(device_, &fi, nullptr, &swapFbs_[i]) : VK_ERROR_INITIALIZATION_FAILED;
        if (result == VK_SUCCESS) result = vkCreateSemaphore(device_, &si, nullptr, &swapPresentReady_[i]);
        if (result != VK_SUCCESS) {
            LOGE("vulkan: could not create resources for swapchain image %u", i);
            DestroySwapchain();
            return result;
        }
    }
    bbW_ = extent.width; bbH_ = extent.height;
    swapDrawable_ = drawable;
    swapVsync_ = vsync;
    swapStale_ = false;
    LOGR("vulkan: swapchain %ux%u (window drawable %ux%u, surface currentExtent %ux%u, present mode %u)",
         bbW_, bbH_, drawable.width, drawable.height, caps.currentExtent.width, caps.currentExtent.height, unsigned(mode));
    return VK_SUCCESS;
}
void VulkanBackend::DestroySwapchain() {
    if (!device_) return;
    for (auto fb : swapFbs_) if (fb) vkDestroyFramebuffer(device_, fb, nullptr);
    for (auto v : swapViews_) if (v) vkDestroyImageView(device_, v, nullptr);
    for (auto sem : swapPresentReady_) if (sem) vkDestroySemaphore(device_, sem, nullptr);
    swapPresentReady_.clear();
    swapFbs_.clear(); swapViews_.clear(); swapImages_.clear();
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
}
void VulkanBackend::PublishHandles() {
    std::lock_guard lock(g_handover_lock);
    g_handles.instance = instance_; g_handles.physicalDevice = physical_; g_handles.device = device_;
    g_handles.graphicsQueue = queue_; g_handles.graphicsQueueFamily = qfamily_;
    g_handles.descriptorPool = imguiPool_; g_handles.pipelineCache = pipelineCache_;
    g_handles.renderPass = swapPass_; g_handles.colorFormat = swapFormat_;
    g_handles.minImageCount = 2; g_handles.imageCount = uint32_t(swapImages_.size());
    g_handles.surface = surface_;
}
bool VulkanBackend::ResizeSwapIfNeeded() {
    if (!surface_) return true;
    const VkExtent2D drawable = DrawableExtent();
    if (!drawable.width || !drawable.height || app::platform::IsMinimized()) return false;
    if (swapchain_ && !swapStale_ && app::Get().vsync == swapVsync_ &&
        drawable.width == swapDrawable_.width && drawable.height == swapDrawable_.height)
        return true;
    const VkResult result = CreateSwapchain();
    if (result == VK_SUCCESS) {
        PublishHandles();
        return true;
    }
    if (result != VK_NOT_READY && result != VK_ERROR_OUT_OF_DATE_KHR && result != VK_INCOMPLETE &&
        !syncFailed_.load(std::memory_order_relaxed)) {
        LOGE("vulkan: swapchain recreation failed (%d)", int(result));
        presentationFailed_ = true;
        app::RequestQuit("vulkan: swapchain recreation failed");
    }
    return false;
}
// ---- targets ----
// Hor+ ultrawide widening: at app::HostAspect() (wider than 16:9, ultrawide on)
// the frame target is built wider than the guest's buffer by that aspect at the
// same height, so the guest's projection (overridden to the same aspect in
// title hooks) shows more world at the sides at an unchanged vertical
// field of view. The gained columns sit half on each side (Target::dx); the
// XDK layer centres both the 3-D fold and the 2-D screen matrix by the same dx
// (sdk/runtime/xdk/d3d8.cpp FrameCentreShift), and BlitFrame presents the
// widened target whole. Off (aspect 0) every number here is the console's.
uint32_t VulkanBackend::WidenedGuestWidth() const {
    float aspect = hostAspect_;
    if (aspect <= 0.0f) return guestW_;
    return std::max(guestW_, uint32_t(std::lround(float(guestH_) * aspect)));
}
GuestExtent VulkanBackend::BoundExtent(const Surface& s) const {
    GuestExtent e{}; SurfaceSize(s, e.w, e.h);
    const Target* t = boundRt_ ? boundRt_ : boundDs_;
    if (t && t->dx != 0 && t->gw == e.w && t->gh == e.h) { e.dx = t->dx; e.w = t->gw + uint32_t(std::lround(t->dx * 2)); }
    return e;
}
uint64_t VulkanBackend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = TargetMapKey(data, depth);
    if (!(depth && (gw != guestW_ || gh != guestH_))) return key;
    return key | uint64_t(gw) << 34 | uint64_t(gh) << 48;
}
VulkanBackend::TargetSlot VulkanBackend::FindTargetSlot(const Surface& s, bool depth, uint64_t alt) {
    TargetSlot slot{};
    slot.data = TextureAddress(s.data);
    TextureDesc storage{};
    const bool described = DescribeSurface(s, storage);
    slot.gw = described ? storage.width : 640;
    slot.gh = described ? storage.height : 480;
    slot.key = SizedTargetKey(slot.data, depth, slot.gw, slot.gh) | alt;
    const auto [first, last] = targets_.equal_range(slot.key);
    slot.it = targets_.end();
    for (auto it = first; it != last; ++it) {
        const auto& t = it->second;
        if (depth && (storage.format != t.storage.format || storage.linear != t.storage.linear ||
                      storage.pitch != t.storage.pitch || storage.width != t.storage.width ||
                      storage.height != t.storage.height)) continue;
        const bool sameStorage = storage.linear == t.storage.linear && storage.pitch == t.storage.pitch &&
            (storage.format == t.storage.format ||
             (!depth && (storage.format == 0x12 || storage.format == 0x1E) &&
              (t.storage.format == 0x12 || t.storage.format == 0x1E)));
        const bool sameExtent = sameStorage && t.gw == slot.gw && t.gh == slot.gh &&
            t.linearSS == (linearResolve_ ? LinearSupersampleType(s.linear_ss) : 0);
        if (depth && (t.gw != slot.gw || t.gh != slot.gh)) continue;
        slot.it = it;
        slot.sized = sameExtent;
        break;
    }
    return slot;
}
Target* VulkanBackend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, 0);
    if (!slot.sized) return nullptr;
    targetUsed_[slot.data] = frame_; return &slot.it->second;
}
void VulkanBackend::ReleaseTarget(std::unordered_multimap<uint64_t, Target>::iterator it) {
    if (boundRt_ == &it->second || boundDs_ == &it->second) boundRt_ = boundDs_ = nullptr;
    DeferDestroyImage(it->second.res); DeferDestroyImage(it->second.fb); DeferDestroyImage(it->second.resolved); targets_.erase(it);
}
Target* VulkanBackend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, 0);
    targetUsed_[slot.data] = frame_;
    if (slot.sized) return &slot.it->second;
    Target t; t.depth = depth; t.gw = slot.gw; t.gh = slot.gh;
    uint32_t gw = IsFrameTarget(t) ? WidenedGuestWidth() : t.gw;
    t.dx = (gw - t.gw) / 2.0f;
    t.linearSS = linearResolve_ ? LinearSupersampleType(s.linear_ss) : 0;
    if (!t.linearSS && s.linear_ss) {
        LOG_FIRST(4, "vulkan: device lacks linear color resolve for Xbox supersampling");
    }
    DescribeSurface(s, t.storage);
    const bool fixed16 = depth && ShadowDepthKind(t.storage.format) == 2;
    // Hardware comparison filtering covers adjacent host texels. Keep the guest
    // texel footprint on offscreen D16 maps without scaling down the frame.
    const bool nativeShadow = fixed16 && !IsFrameTarget(t) && !t.linearSS &&
        app::kGame.native_offscreen_d16_extent == std::pair{t.gw, t.gh};
    const float targetScale = nativeShadow ? 1.0f : scale_;
    const auto scaled = [targetScale](uint32_t size) { return std::max(1.0, std::round(double(size * targetScale))); };
    // Give the camera's wider frustum native pixel density while preserving
    // guest viewport, sampling coordinates and offscreen shadow-map extents.
    const double frameWidth = IsFrameTarget(t) && widen_ > 1.0f && hostAspect_ == 0.0f
        ? std::round(scaled(t.gh) * widen_ * (16.0 / 9.0)) : scaled(gw);
    const double width = frameWidth * (t.linearSS ? (t.linearSS >> 4) & 15u : 1);
    const double height = scaled(t.gh) * (t.linearSS ? t.linearSS & 15u : 1);
    if (!(width <= maxTargetExtent_.width && height <= maxTargetExtent_.height)) {
        LOG_FIRST(4, "vulkan: requested target %.0fx%.0f exceeds framebuffer/image limits %ux%u",
                  width, height, maxTargetExtent_.width, maxTargetExtent_.height);
        return nullptr;
    }
    t.w = uint32_t(width); t.h = uint32_t(height);
    if (depth) {
        VkFormat format = fixed16 && depth16_ ? VK_FORMAT_D16_UNORM : depthFormat_;
        if (ShadowDepthKind(t.storage.format) == 3 && float16Depth_) format = VK_FORMAT_D32_SFLOAT;
        if ((t.storage.format == 0x2B || t.storage.format == 0x2F) && float24Depth_)
            format = VK_FORMAT_D32_SFLOAT_S8_UINT;
        if (format == VK_FORMAT_UNDEFINED) {
            LOG_FIRST(4, "vulkan: device has no compatible depth format for the guest surface");
            return nullptr;
        }
        t.res = CreateImage(t.w, t.h, format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, DepthAspects(format));
    } else {
        t.res = CreateImage(t.w, t.h, kBgra, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (!t.res.Valid()) return nullptr;
    if (slot.it != targets_.end()) ReleaseTarget(slot.it);
    t.identity = ++surfaceVersion_;
    t.data = slot.data;
    t.bytes = TotalSize(t.storage);
    if (!depth && t.storage.linear && (t.storage.format == 0x12 || t.storage.format == 0x1E) &&
        t.storage.width == t.gw && t.storage.height == t.gh && t.storage.pitch >= uint64_t(t.gw) * 4 &&
        ReadBackFits(t.data, t.gw, t.gh, t.storage.pitch, t.bytes)) {
        t.readPitch = t.storage.pitch;
    }
    if (depth) {
        Transition(t.res, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageSubresourceRange range{DepthAspects(t.res.format), 0, 1, 0, 1}; VkClearDepthStencilValue v{1.0f, 0};
        vkCmdClearDepthStencilImage(Cmd(), t.res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        Transition(t.res, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    } else {
        Transition(t.res, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}; VkClearColorValue black{};
        vkCmdClearColorImage(Cmd(), t.res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        Transition(t.res, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    t.epoch = DirtyEpoch(slot.data, t.bytes); t.sig = MemSig(slot.data, t.bytes);
    g_vkPerf.targets++;
    LOGR("vulkan: target %08X %s %ux%u (guest %ux%u, scale %.3f)", t.data, depth ? "ds" : "rt", t.w, t.h, t.gw, t.gh, targetScale);
    return &targets_.emplace(slot.key, std::move(t))->second;
}
bool VulkanBackend::TargetStale(uint32_t data) const {
    auto it = targetUsed_.find(data); uint64_t used = it == targetUsed_.end() ? 0 : it->second;
    return frame_ - used > kStaleFrames;
}
bool LinearColor(const Target& t) {
    return !t.depth && t.storage.format == 0x12 && t.readPitch && !t.linearSS &&
           t.w == t.gw && t.h == t.gh && t.dx == 0;
}

// A dirty interval names bytes in RAM, not permission to replace the entire
// GPU image. Copy only whole BGRA pixels in the intersection with active rows.
bool VulkanBackend::PatchLinear(Target& t) {
    if (!LinearColor(t) || !t.version) return true;
    const auto revision = DirtyRevision();
    if (revision <= std::max(t.epoch, t.checkedRevision)) return true;
    std::vector<DirtySpan> spans;
    const auto epoch = DirtySpansSince(t.data, t.bytes, t.epoch, spans);
    if (spans.empty()) { t.checkedRevision = revision; return true; }
    std::vector<VkBufferImageCopy> regions;
    size_t bytes = 0;
    for (const auto& span : spans) {
        const uint64_t end = uint64_t(span.offset) + span.size;
        for (uint32_t y = span.offset / t.readPitch; y < t.gh; ++y) {
            const uint64_t row = uint64_t(y) * t.readPitch;
            if (row >= end) break;
            const auto left = std::max<uint64_t>(row, span.offset);
            const auto right = std::min(end, row + t.gw * 4);
            if (left >= right) continue;
            if ((left | right) & 3) return true; // legacy path for sub-pixel edits
            VkBufferImageCopy r{};
            r.bufferOffset = bytes;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageOffset = {int32_t((left - row) / 4), int32_t(y), 0};
            r.imageExtent = {uint32_t((right - left) / 4), 1, 1};
            bytes += right - left;
            if (!regions.empty()) {
                auto& prev = regions.back();
                if (prev.imageOffset.x == r.imageOffset.x && prev.imageExtent.width == r.imageExtent.width &&
                    uint32_t(prev.imageOffset.y) + prev.imageExtent.height == y) {
                    ++prev.imageExtent.height;
                    continue;
                }
            }
            regions.push_back(r);
        }
    }
    if (bytes) {
        EndPass();
        auto upload = UploadAlloc(bytes, 16);
        if (!upload.cpu) return false;
        const auto* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
        for (auto& r : regions) {
            const size_t width = r.imageExtent.width * 4;
            for (uint32_t y = 0; y < r.imageExtent.height; ++y) {
                const size_t offset = size_t(r.imageOffset.y + y) * t.readPitch + r.imageOffset.x * 4;
                std::memcpy(upload.cpu + r.bufferOffset + y * width, guest + offset, width);
            }
            r.bufferOffset += upload.off;
        }
        Transition(t.res, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(Cmd(), upload.buffer, t.res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               uint32_t(regions.size()), regions.data());
        Transition(t.res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        Written(t);
    }
    t.epoch = epoch;
    t.checkedRevision = revision;
    return true;
}

bool VulkanBackend::BindTargets(const State& s) {
    Target* rt = EnsureTarget(s.rt, false);
    Target* ds = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h) && SimpleState(s, kMColorWriteEnable) == 0)
        rt = nullptr;  // A depth-only pass may still address the whole shadow map.
    if (!rt && !ds) return false;
    return PrepareAttachments(s, rt, ds);
}
bool VulkanBackend::PrepareAttachments(const State& s, Target* rt, Target* ds) {
    if (rt) {
        if (!PatchLinear(*rt)) return false;
        if (LatchCpuWrite(*rt)) UploadTarget(*rt, s.rt);
        if (syncFailed_.load(std::memory_order_relaxed)) return false;
        Transition(rt->res, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        rt->drawn = true;
        video_trace::Event("gpu_write", presents_, rt->data);
    }
    if (ds) { Transition(ds->res, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL); ds->drawn = true; }
    boundRt_ = rt; boundDs_ = ds; return true;
}
// ---- shaders / pipelines ----
VkShaderModule VulkanBackend::CompileModule(const std::string& src, const char* entry, bool fragment, uint64_t& hash) {
    uint64_t seed = Hash(entry, std::strlen(entry), fragment ? 0x7073ull : 0x7673ull);
    hash = Hash(src.data(), src.size(), seed);
    auto it = modules_.find(hash); if (it != modules_.end()) return it->second;
    if (failedModules_.count(hash)) return VK_NULL_HANDLE;  // D4: known HLSL compile failure this run
    std::vector<uint32_t> words; std::string error; VkShaderModule mod = VK_NULL_HANDLE;
    if (CompileHlslToSpirv(src, entry, fragment, words, &error) && !words.empty()) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = words.size() * 4; ci.pCode = words.data();
        // D4: a failed create (e.g. SPIR-V from a truncated cache file that passed the
        // old magic-only check) is logged with the shader hash, the on-disk cache entry
        // is discarded so the next run recompiles it, and the null module is never
        // cached: the next bind retries instead of skipping every draw forever.
        VkResult r = vkCreateShaderModule(device_, &ci, nullptr, &mod);
        if (r != VK_SUCCESS) {
            LOGE("vulkan: vkCreateShaderModule failed %d for %s shader %016llx; discarding its shader-cache entry (D4)", int(r), fragment ? "ps" : "vs", (unsigned long long)hash);
            DiscardCachedSpirv(src, entry, fragment);
            return VK_NULL_HANDLE;
        }
    } else {
        LOGE("vulkan: %s shader compile failed: %s", fragment ? "ps" : "vs", error.c_str()); LOGE("%s", src.c_str());
        failedModules_.insert(hash);
        return VK_NULL_HANDLE;
    }
    if (mod) g_vkPerf.shaders++;
    modules_[hash] = mod; return mod;
}
void VulkanBackend::EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh) {
    auto it = shaderSrc_.find(sh.vkey);
    if (it != shaderSrc_.end()) {
        // D4: modules_ never holds null; a missing entry means a device-side create
        // failure, which falls through and retries instead of reading a cached null.
        auto mit = modules_.find(it->second);
        if (mit != modules_.end()) { sh.vs = mit->second; sh.vh = it->second; return; }
        if (failedModules_.count(it->second)) { sh.vs = VK_NULL_HANDLE; sh.vh = it->second; return; }
    }
    std::string src = sh.prog ? VertexProgramHlsl(s.vs->program, a.regs, a.decode, sh.point, sh.vertexEpilogue)
                              : FixedVertexHlsl(a.regs, a.pretransformed, a.decode, sh.fk, sh.point, sh.clipFixedDepth);
    if (sh.wbuffer && !sh.fixed_transform) {
        // Screen-space Z is not the depth coordinate in W mode.
        const auto output = src.find("    o.pos = q;");
        if (output != std::string::npos) src.insert(output, "    q.z = 0;\n");
    }
    if (sh.clampFarDepth) {
        const auto output = src.find("    o.pos = q;");
        if (output != std::string::npos)
            src.insert(output, "    if (q.w > 0) q.z = min(q.z, q.w);\n");
    }
    if (sh.quad) src = QuadHlsl(std::move(src));
    sh.vs = CompileModule(src, "main", false, sh.vh); shaderSrc_[sh.vkey] = sh.vh;
}
void VulkanBackend::EnsurePixelShader(const PixelKey& pk, DrawShaders& sh) {
    constexpr uint64_t kSalt = 0x9E3779B97F4A7C15ull;
    auto it = shaderSrc_.find(sh.pkey ^ kSalt);
    if (it != shaderSrc_.end()) {
        auto mit = modules_.find(it->second);
        if (mit != modules_.end()) { sh.ps = mit->second; sh.ph = it->second; return; }
        if (failedModules_.count(it->second)) { sh.ps = VK_NULL_HANDLE; sh.ph = it->second; return; }
    }
    sh.ps = CompileModule(PixelHlsl(pk), "main", true, sh.ph); shaderSrc_[sh.pkey ^ kSalt] = sh.ph;
}
VkSampler VulkanBackend::GetSampler(const VkSamplerCreateInfo& ci, const float* customBorder) {
    const bool hasCustom = customBorder != nullptr;
    uint64_t key = Hash(&ci, sizeof(ci));
    if (hasCustom) key = Hash(customBorder, 4 * sizeof(float), key);
    auto [it, inserted] = samplers_.try_emplace(key, VK_NULL_HANDLE);
    if (inserted) {
        VkSamplerCreateInfo info = ci;
#ifdef VK_EXT_custom_border_color
        VkSamplerCustomBorderColorCreateInfoEXT borderInfo{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
        if (hasCustom && customBorderColor_) {
            std::memcpy(borderInfo.customBorderColor.float32, customBorder, sizeof(borderInfo.customBorderColor.float32));
            borderInfo.format = VK_FORMAT_UNDEFINED;
            info.pNext = &borderInfo;
        }
#endif
        vkCreateSampler(device_, &info, nullptr, &it->second);
    }
    return it->second;
}
VkPipeline VulkanBackend::EnsurePipeline(const PsoKey& k, VkShaderModule vs, VkShaderModule ps) {
    if (lastPipeline_ && std::memcmp(&k, &lastPipelineKey_, sizeof(k)) == 0) return lastPipeline_;
    std::memcpy(&lastPipelineKey_, &k, sizeof(k));
    lastPipeline_ = VK_NULL_HANDLE;
    uint64_t h = PipelineHash(k);
    auto it = pipelines_.find(h); if (it != pipelines_.end()) return lastPipeline_ = it->second;
    VkVertexInputAttributeDescription attrs[16]; VkVertexInputBindingDescription binds[16];
    uint32_t na = 0, nb = 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.input.regs >> r) & 1)) continue;
        uint32_t e = k.input.elements[r];
        // SPIR-V location is NOT the guest register number: DXC/glslang number the
        // shader's ATTR<r> inputs sequentially (0,1,2,...) in declaration order
        // (VsInputs declares them in ascending register order, as this loop walks).
        // Using r here left every non-contiguous register set (e.g. regs 0,3,9)
        // reading undefined (0) attributes: positions survived (register 0 is
        // first) but texcoords were all zero, so textured draws sampled texel
        // (0,0) and the frame was the texture's corner colour, changing per frame.
        attrs[na].location = na; attrs[na].binding = (e >> 8) & 0xFF; attrs[na].format = VkFormatForDxgi(uint8_t(e & 0xFF)); attrs[na].offset = e >> 16; na++;
    }
    const bool points = k.topo == uint32_t(Topology::Points);
    const VkVertexInputRate rate = points ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
    for (uint32_t b = 0; b < 16; b++) {
        if (k.input.bindings & (1u << b))
            binds[nb++] = {b, k.input.strides[b], rate};
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = nb; vi.pVertexBindingDescriptions = binds; vi.vertexAttributeDescriptionCount = na; vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = points ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : k.topo == 1 ? (k.strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_LINE_LIST) : (k.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = (!points && k.fill == 0x1B01 && fillNonSolid_) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.cullMode = k.cull;
    rs.frontFace = k.ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE; rs.lineWidth = 1.0f;
    rs.depthClampEnable = VK_FALSE;
#ifdef VK_EXT_depth_bias_control
    VkDepthBiasRepresentationInfoEXT representation{VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT};
#endif
    if (k.zbias || k.zslope != 0) {
        rs.depthBiasEnable = VK_TRUE;
        const bool d16 = k.dsfmt == VK_FORMAT_D16_UNORM;
        rs.depthBiasConstantFactor = k.zbias * (d16 ? 65535.0f / 16777215.0f : 1.0f);
#ifdef VK_EXT_depth_bias_control
        if (k.dsfmt == VK_FORMAT_D32_SFLOAT_S8_UINT && floatDepthBias_) {
            representation.depthBiasRepresentation = VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT;
            rs.pNext = &representation;
            rs.depthBiasConstantFactor = k.zbias / 16777215.0f;
        }
#endif
        rs.depthBiasSlopeFactor = k.zslope;
    }
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = k.zen; dss.depthWriteEnable = k.zwrite; dss.depthCompareOp = CmpOp(k.zfunc); dss.stencilTestEnable = k.sten;
    VkStencilOpState sop{}; sop.failOp = StencilOpVk(k.sfail); sop.depthFailOp = StencilOpVk(k.szfail); sop.passOp = StencilOpVk(k.spass);
    sop.compareOp = CmpOp(k.sfunc); sop.compareMask = k.smask; sop.writeMask = k.swmask; sop.reference = k.sref;
    dss.front = dss.back = sop;
    VkPipelineColorBlendAttachmentState cb{};
    cb.blendEnable = k.blend; cb.srcColorBlendFactor = BlendFactor(k.src, false); cb.dstColorBlendFactor = BlendFactor(k.dst, false);
    cb.colorBlendOp = BlendOpVk(k.op); cb.srcAlphaBlendFactor = BlendFactor(k.src, true); cb.dstAlphaBlendFactor = BlendFactor(k.dst, true);
    cb.alphaBlendOp = BlendOpVk(k.op); cb.colorWriteMask = VkColorComponentFlags(k.wmask & 0xF);
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = k.rtfmt != VK_FORMAT_UNDEFINED ? 1 : 0; cbs.pAttachments = &cb;
    if (k.logic) {
        cbs.logicOpEnable = VK_TRUE;
        cbs.logicOp = VkLogicOp(k.logic - 0x1500);
    }
    cbs.blendConstants[0] = cbs.blendConstants[1] = cbs.blendConstants[2] = cbs.blendConstants[3] = 0;
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dyns{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dyns.dynamicStateCount = 3; dyns.pDynamicStates = dyn;
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = ps; stages[1].pName = "main";
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2; ci.pStages = stages; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &dss; ci.pColorBlendState = &cbs;
    ci.pDynamicState = &dyns; ci.layout = pipelineLayout_;
    ci.renderPass = RenderPassFor(VkFormat(k.rtfmt), VkFormat(k.dsfmt), k.rtfmt != VK_FORMAT_UNDEFINED, k.dsfmt != VK_FORMAT_UNDEFINED); ci.subpass = 0;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult pr = vkCreateGraphicsPipelines(device_, pipelineCache_, 1, &ci, nullptr, &pipe);
    if (pr != VK_SUCCESS) LOGE("vulkan: pipeline creation failed: VkResult %d vs %llx ps %llx", int(pr), (unsigned long long)k.vs, (unsigned long long)k.ps);
    if (pipe) {
        ++g_vkPerf.psos;
        pipelineCacheDirty_ = true;
    }
    pipelines_[h] = lastPipeline_ = pipe; return pipe;
}
VkPipeline VulkanBackend::EnsureBlitPipeline(VkFormat rtv, bool over, bool depthWrite, bool swap, uint32_t clearMask, bool packDepth, bool colour) {
    uint64_t key = (uint64_t(colour) << 62) | (uint64_t(packDepth) << 63) | (uint64_t(clearMask) << 35) | (uint64_t(rtv) << 3) | (over ? 1 : 0) | (depthWrite ? 2 : 0) | (swap ? 4 : 0);
    auto it = blitPipelines_.find(key); if (it != blitPipelines_.end()) return it->second;
    const char* shader = packDepth ? kPackDepthHlsl : clearMask ? kMaskedClearHlsl : depthWrite ? kDepthHlsl : colour ? kBlitColourHlsl : kBlitHlsl;
    uint64_t h; VkShaderModule vs = CompileModule(shader, "vs", false, h);
    VkShaderModule ps = CompileModule(shader, "psmain", true, h);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vs && ps) {
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        if (depthWrite) { dss.depthTestEnable = VK_TRUE; dss.depthWriteEnable = VK_TRUE; dss.depthCompareOp = VK_COMPARE_OP_ALWAYS; }
        VkPipelineColorBlendAttachmentState cb{}; cb.colorWriteMask = clearMask ? clearMask : 0xF;
        if (over) { cb.blendEnable = VK_TRUE; cb.srcColorBlendFactor = VK_BLEND_FACTOR_ONE; cb.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO; cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE; }
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cbs.attachmentCount = depthWrite ? 0 : 1; cbs.pAttachments = &cb;
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyns{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dyns.dynamicStateCount = 2; dyns.pDynamicStates = dyn;
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = "vs";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = ps; stages[1].pName = "psmain";
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 2; ci.pStages = stages; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
        ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &dss; ci.pColorBlendState = &cbs;
        ci.pDynamicState = &dyns; ci.layout = pipelineLayout_;
        ci.renderPass = depthWrite ? RenderPassFor(VK_FORMAT_UNDEFINED, rtv, false, true)
                                   : swap ? swapPass_ : RenderPassFor(rtv, VK_FORMAT_UNDEFINED, true, false);
        ci.subpass = 0;
        const VkResult result = vkCreateGraphicsPipelines(device_, pipelineCache_, 1, &ci, nullptr, &pipe);
        if (result != VK_SUCCESS) LOG_FIRST(4, "vulkan: blit pipeline failed (%d)", int(result));
    }
    if (pipe) {
        ++g_vkPerf.psos;
        pipelineCacheDirty_ = true;
    }
    blitPipelines_[key] = pipe; return pipe;
}
// ---- textures ----
TexKind TextureKindOf(const TextureDesc& d) { if (d.cube) return kTexCube; if (d.depth > 1) return kTex3D; return kTex2D; }
bool VulkanBackend::CreateTexImage(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint32_t overlayScale) {
    if (tx.res.Valid()) DeferDestroyImage(tx.res);
    tx = Tex{};
    tx.sourceBytes = TotalSize(d);
    tx.fmt = HostFormatVk(fi.host);
    if (fi.depth) {
        constexpr VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(physical_, VK_FORMAT_D32_SFLOAT, &props);
        if (d.cube || d.depth != 1 || (props.optimalTilingFeatures & needed) != needed) {
            LOG_FIRST(4, "vulkan: guest shadow texture needs a sampled 2D D32_SFLOAT transfer destination");
            return false;
        }
        tx.fmt = VK_FORMAT_D32_SFLOAT;
    }
    tx.overlay_scale = overlayScale;
    uint32_t w = d.width * overlayScale, h = d.height * overlayScale;
    tx.levels = overlayScale > 1 ? std::bit_width(overlayScale) : d.levels;
    if (fi.compressed && ((w & 3) || (h & 3))) { w = (w + 3) & ~3u; h = (h + 3) & ~3u; tx.levels = 1; }
    VkImageType type = d.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    uint32_t layers = d.cube ? 6 : (type == VK_IMAGE_TYPE_3D ? d.depth : 1);
    tx.res = CreateImage(w, h, tx.fmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         fi.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, layers, type, tx.levels, true);
    if (tx.res.Valid()) g_vkPerf.newtex++;
    return tx.res.Valid();
}
bool VulkanBackend::UploadTexImage(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p, const uint32_t* colours) {
    // A P8 chain is contiguous in guest memory. Keep an exact snapshot
    // only after a re-upload, avoiding storage for immutable assets.
    if (d.format == 0x0B && colours && !d.sign && !d.linear && !d.cube && d.depth == 1 &&
        !tx.overlay_variant && std::has_single_bit(d.width) && std::has_single_bit(d.height) && tx.levels <= 16) {
        const size_t total = tx.sourceBytes;
        constexpr size_t paletteBytes = 256 * sizeof(uint32_t);
        auto& prior = tx.indexedSource;
        const bool compare = prior.size() == total + paletteBytes &&
                             std::memcmp(prior.data() + total, colours, paletteBytes) == 0;
        VkBufferImageCopy copies[16]{};
        size_t source[16], offset = 0, bytes = 0;
        uint32_t count = 0;
        for (uint32_t l = 0; l < tx.levels; ++l) {
            const auto w = std::max(1u, d.width >> l), h = std::max(1u, d.height >> l);
            const size_t size = size_t(w) * h;
            if (!compare || std::memcmp(prior.data() + offset, p + offset, size) != 0) {
                source[count] = offset;
                copies[count].bufferOffset = bytes;
                copies[count].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
                copies[count].imageExtent = {w, h, 1};
                ++count;
                bytes += size * 4;
            }
            offset += size;
        }
        if (!count) return true;
        if (tx.frame && total <= 65536) {
            prior.resize(total + paletteBytes);
            std::memcpy(prior.data(), p, total);
            std::memcpy(prior.data() + total, colours, paletteBytes);
            p = prior.data();
        }
        EndPass();
        Transition(tx.res, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Alloc a = UploadAlloc(bytes, 16);
        if (!a.cpu) return false;
        const bool trace = video_trace::RenderEnabled();
        for (uint32_t i = 0; i < count; ++i) {
            const auto w = copies[i].imageExtent.width, h = copies[i].imageExtent.height;
            const auto start = trace ? video_trace::Now() : 0;
            ExpandP8(p + source[i], w, h, colours, a.cpu + copies[i].bufferOffset);
            if (trace) video_trace::RenderEvent("texture_decode", presents_, video_trace::Now() - start,
                                                size_t(w) * h * 4, d.format);
            copies[i].bufferOffset += a.off;
        }
        g_vkPerf.texups += count;
        g_vkPerf.texupBytes += bytes;
        vkCmdCopyBufferToImage(Cmd(), a.buffer, tx.res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, copies);
        Transition(tx.res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return true;
    }
    tx.indexedSource.clear();
    EndPass();
    Transition(tx.res, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (tx.overlay_scale > 1) {
        std::vector<uint8_t> decoded;
        uint32_t pitch = 0;
        DecodeLevel(d, 0, 0, p, colours, decoded, pitch);
        if (decoded.empty()) return false;
        const auto scale = tx.overlay_scale;
        uint32_t w = d.width * scale, h = d.height * scale;
        std::vector<uint8_t> pixels(size_t(w) * h * 4);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
                std::memcpy(pixels.data() + (size_t(y) * w + x) * 4,
                            decoded.data() + size_t(y / scale) * pitch + x / scale * 4, 4);
        app::kGame.indexed_texture_overlay->apply_variant(pixels.data(), w * 4, tx.overlay_variant);
        // Keep the guest UVs and provide filtered minification down to the native level.
        for (uint32_t level = 0; level < tx.levels; ++level) {
            Alloc upload = UploadAlloc(size_t(w) * h * 4, 16);
            if (!upload.cpu) return false;
            std::memcpy(upload.cpu, pixels.data(), size_t(w) * h * 4);
            VkBufferImageCopy region{};
            region.bufferOffset = upload.off;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
            region.imageExtent = {w, h, 1};
            vkCmdCopyBufferToImage(Cmd(), upload.buffer, tx.res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            if (level + 1 == tx.levels) break;
            for (uint32_t y = 0; y < h / 2; ++y)
                for (uint32_t x = 0; x < w / 2 * 4; ++x) {
                    const size_t src = size_t(y * 2) * w * 4 + (x / 4 * 2) * 4 + x % 4;
                    pixels[size_t(y) * (w / 2) * 4 + x] =
                        uint8_t((unsigned(pixels[src]) + pixels[src + 4] +
                                 pixels[src + w * 4] + pixels[src + w * 4 + 4] + 2) / 4);
                }
            w /= 2;
            h /= 2;
        }
        Transition(tx.res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return true;
    }
    uint32_t faces = d.cube ? 6 : 1; std::vector<uint8_t> px;
    const bool trace = video_trace::RenderEnabled();
    for (uint32_t f = 0; f < faces; f++) for (uint32_t l = 0; l < tx.levels; l++) {
        const uint64_t start = trace ? video_trace::Now() : 0;
        uint32_t pitch = 0; DecodeLevel(d, l, f, p, colours, px, pitch);
        if (trace) video_trace::RenderEvent("texture_decode", presents_, video_trace::Now() - start,
                                      px.size(), d.format);
        if (px.empty()) continue;
        if (tx.overlay_variant && l == 0 && f == 0) {
            const auto& overlay = *app::kGame.indexed_texture_overlay;
            if (overlay.apply_variant) overlay.apply_variant(px.data(), pitch, tx.overlay_variant);
            else overlay.apply(px.data(), pitch);
        }
        g_vkPerf.texups++; g_vkPerf.texupBytes += px.size();
        uint32_t lw = std::max(1u, d.width >> l), lh = std::max(1u, d.height >> l);
        if (fi.compressed) { lw = (lw + 3) & ~3u; lh = (lh + 3) & ~3u; }
        Alloc a = UploadAlloc(px.size(), 16); if (!a.cpu) return false;
        std::memcpy(a.cpu, px.data(), px.size());
        VkBufferImageCopy region{}; region.bufferOffset = a.off;
        region.imageSubresource.aspectMask = fi.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = l;
        region.imageSubresource.baseArrayLayer = d.depth > 1 ? 0 : f; region.imageSubresource.layerCount = 1;
        region.imageExtent = {lw, lh, d.depth > 1 ? std::max(1u, d.depth >> l) : 1};
        vkCmdCopyBufferToImage(Cmd(), a.buffer, tx.res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    Transition(tx.res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}
struct StagePalette {
    uint32_t va = 0;
    size_t entries = 0;

    const void* Data() const { return kernel::HostPtr(va); }
    size_t Bytes() const { return entries * sizeof(uint32_t); }
};
StagePalette ReadStagePalette(const State& s, int stage, const TextureDesc& d) {
    const uint32_t header = s.palettes[size_t(stage)];
    if (d.format != 0x0B || !header) return {};
    return {TextureAddress(kernel::R32(header + 4)), size_t(256) >> (kernel::R32(header) >> 30)};
}
// Merge two monotonically ordered lists of active scanlines. Padding in one
// layout can be real texture data in the other, so intersect bytes before
// deriving texel coordinates. Coalesce consecutive rows for the common crop.
std::vector<VkImageCopy> ColorIntersections(const Target& src, const TextureDesc& dst) {
    std::vector<VkImageCopy> copies;
    for (uint32_t sy = 0, dy = 0; sy < src.gh && dy < dst.height;) {
        const uint64_t s = src.data + uint64_t(sy) * src.readPitch;
        const uint64_t d = dst.data + uint64_t(dy) * dst.pitch;
        const uint64_t se = s + src.gw * 4, de = d + dst.width * 4;
        const auto start = std::max(s, d), end = std::min(se, de);
        if (start < end) {
            VkImageCopy r{};
            r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.srcOffset = {int32_t((start - s) / 4), int32_t(sy), 0};
            r.dstOffset = {int32_t((start - d) / 4), int32_t(dy), 0};
            r.extent = {uint32_t((end - start) / 4), 1, 1};
            const auto* prev = copies.empty() ? nullptr : &copies.back();
            if (prev && prev->extent.width == r.extent.width &&
                prev->srcOffset.x == r.srcOffset.x && prev->dstOffset.x == r.dstOffset.x &&
                uint32_t(prev->srcOffset.y) + prev->extent.height == sy &&
                uint32_t(prev->dstOffset.y) + prev->extent.height == dy)
                ++copies.back().extent.height;
            else
                copies.push_back(r);
        }
        if (se <= de) ++sy;
        if (de <= se) ++dy;
    }
    return copies;
}

VkImageView VulkanBackend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    const StagePalette palette = ReadStagePalette(s, stage, d);
    const TextureKey key{d, palette.va};
    auto& recent = recentTextures_[stage];
    if (!recent || recent->first != key) recent = &*textures_.try_emplace(key).first;
    Tex& tx = recent->second;
    const bool first = !tx.res.Valid();
    auto discard = [&]() -> VkImageView {
        recentTextures_.fill(nullptr);
        DeferDestroyImage(tx.res);
        textures_.erase(key);
        return VK_NULL_HANDLE;
    };
    if (first && !CreateTexImage(tx, d, fi)) return discard();
    const uint32_t total = tx.sourceBytes;
    // Exact layouts have already taken BindTargetTexture. Only reconcile a
    // single live linear producer here. Several simultaneous render targets
    // sharing rows require finer ownership information than a draw serial.
    Target* alias = nullptr;
    if (d.format == 0x12 && d.linear && d.levels == 1 && d.depth == 1 && !d.cube &&
        !(d.data & 3) && d.pitch >= 4 * d.width) {
        for (auto& [id, t] : targets_) {
            if (!t.drawn || !t.version || !LinearColor(t) || (t.data & 3) ||
                uint64_t(t.data) + t.bytes <= d.data || uint64_t(d.data) + total <= t.data ||
                TargetStale(t.data)) continue;
            if (alias) { alias = nullptr; break; }
            alias = &t;
        }
        if (alias && !PatchLinear(*alias)) return VK_NULL_HANDLE;
    }
    const uint64_t revision = DirtyRevision();
    const bool nextFrame = tx.frame != presents_ + 1;
    // Compare the actual bytes so even direct guest writes stay visible.
    const bool paletteChanged = tx.palette.size() != palette.entries ||
        (palette.entries && std::memcmp(tx.palette.data(), palette.Data(), palette.Bytes()) != 0);
    // A replacement may cover fewer texels even at the same base. Restore
    // the guest backdrop before overlaying a different producer.
    const bool restore = tx.aliasIdentity && (!alias || tx.aliasIdentity != alias->identity);
    if (first || nextFrame || paletteChanged || tx.revision != revision || restore) {
        const uint64_t epoch = first || tx.revision != revision ? DirtyEpoch(d.data, total) : tx.epoch;
        if (paletteChanged) {
            tx.palette.resize(palette.entries);
            if (palette.entries) std::memcpy(tx.palette.data(), palette.Data(), palette.Bytes());
        }
        const bool written = epoch != tx.epoch;
        const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        uint64_t sig = tx.sig;
        if (first || nextFrame || written || paletteChanged) {
            static const bool traceDetail = video_trace::RenderEnabled() && std::getenv("XBE_RENDER_DETAIL");
            const auto start = traceDetail ? video_trace::Now() : 0;
            sig = MemSig(d.data, total);
            if (traceDetail) textureSignatureNs_ += video_trace::Now() - start;
        }
        const bool changed = first || written || sig != tx.sig || paletteChanged || restore;
        uint32_t colours[256]{};
        if (palette.entries) std::memcpy(colours, tx.palette.data(), palette.Bytes());
        const auto* overlay = app::kGame.indexed_texture_overlay;
        if (changed) {
            tx.overlay_match = overlay && overlay->matches && overlay->variant &&
                               (overlay->apply || overlay->apply_variant) && palette.va && !d.linear && !d.cube && d.depth == 1 && d.levels == 1 &&
                               overlay->matches(d.width, d.height, p, colours);
        }
        uint32_t variant = tx.overlay_match ? overlay->variant() : 0;
        uint32_t scale = variant && overlay->apply_variant && overlay->scale ? overlay->scale(variant) : 1;
        if (!std::has_single_bit(scale) || scale > 4 ||
            (scale > 1 && (std::max(d.width, d.height) > maxTextureExtent_ / scale ||
                           uint64_t(d.width) * d.height * scale * scale * 4 > kUploadSize))) {
            LOG_FIRST(4, "vulkan: ignoring indexed overlay with invalid scale %u", scale);
            variant = 0;
            scale = 1;
        }
        if (changed || variant != tx.overlay_variant || scale != tx.overlay_scale) {
            if (scale != tx.overlay_scale) {
                if (!CreateTexImage(tx, d, fi, scale)) return discard();
                tx.overlay_match = true;
            }
            tx.aliasIdentity = tx.aliasVersion = 0;
            tx.sig = sig;
            tx.overlay_variant = variant;
            if (palette.va && overlay && overlay->map_palette)
                overlay->map_palette(d, p, colours);
            if (!UploadTexImage(tx, d, fi, p, palette.va ? colours : nullptr)) return discard();
        }
        tx.epoch = epoch;
        tx.revision = revision;
        tx.frame = presents_ + 1;
    }
    if (alias && alias->version != tx.aliasVersion) {
        const auto copies = ColorIntersections(*alias, d);
        if (!copies.empty()) {
            EndPass();
            Transition(alias->res, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            Transition(tx.res, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdCopyImage(Cmd(), alias->res.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           tx.res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           uint32_t(copies.size()), copies.data());
            // An earlier stage of this same draw may already sample the source.
            Transition(alias->res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            Transition(tx.res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        tx.aliasIdentity = copies.empty() ? 0 : alias->identity;
        tx.aliasVersion = alias->version;
    }
    if (alias && tx.aliasIdentity) targetUsed_[alias->data] = frame_;
    if (fi.depth) info.shadow = ShadowDepthKind(d.format);
    info.flags |= uint8_t(d.sign * kTexSign);
    stages.scaledOverlay[stage] = tx.overlay_scale > 1;
    if (g_shader_hooks && info.kind == kTex2D && !fi.depth && !tx.overlay_variant)
        info.flags |= g_shader_hooks->TextureFlags(s, stage, d) & ~(kTexWide | 0xF0u);
    return tx.res.SampleView();
}
ImageRes VulkanBackend::Feedback(Target& t) {
    EndPass();
    if (!t.fb.Valid()) {
        t.fb = CreateImage(t.res.w, t.res.h, t.res.format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           t.depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 1);
        if (!t.fb.Valid()) return t.fb;
    }
    VkImageLayout was = t.res.layout;
    Transition(t.res, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); Transition(t.fb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy region{};
    region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = t.depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT);
    region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1; region.extent = {t.res.w, t.res.h, 1};
    vkCmdCopyImage(Cmd(), t.res.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.fb.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    Transition(t.fb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); Transition(t.res, was);
    return t.fb;
}
VkImageView VulkanBackend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box, DrawTextures& stages) {
    if (video_trace::Enabled() && stage == 0)
        video_trace::Event("sample_rt_before", presents_, d.data, MemSig(d.data, t.bytes), t.sig);
    TexInfo& info = stages.info[stage];
    if (&t == drawDs_) { LOG_FIRST(8, "vulkan: stage %d samples the depth buffer it draws with, reads nothing", stage); return VK_NULL_HANDLE; }
    bool feedback = &t == drawRt_; stages.rt[stage] = true;
    if (!PatchLinear(t)) return VK_NULL_HANDLE;
    if (!t.depth && LatchCpuWrite(t)) { Surface su; su.header = s.textures[size_t(stage)]; UploadTarget(t, su); }
    if (syncFailed_.load(std::memory_order_relaxed)) return VK_NULL_HANDLE;
    if (video_trace::Enabled() && stage == 0 && !t.depth)
        video_trace::Event("sample_rt_after", presents_, d.data, MemSig(d.data, t.bytes), t.sig);
    info.kind = kTex2D;
    Target* rt = FindTarget(s.rt, false);
    ImageRes* resolved = t.linearSS && !t.depth ? ResolveLinear(t) : nullptr;
    if (t.linearSS && !t.depth && !resolved) return VK_NULL_HANDLE;
    float k = float(resolved ? resolved->w : t.w) / (t.gw * stages.k[stage]);
    if (!t.depth && box && k > 1.01f && rt && rt != &t && (t.gw > rt->gw || t.gh > rt->gh)) { stages.wide[stage] = k; info.flags |= kTexWide; }
    if (resolved) {
        Transition(*resolved, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return resolved->SampleView();
    }
    if (feedback) { ImageRes fb = Feedback(t); return fb.Valid() ? fb.SampleView() : VK_NULL_HANDLE; }
    if (!t.depth && d.levels > 1) {
        if (VkImageView mips = BindTargetMips(d, t, stages.levels[stage])) return mips;
    }
    Transition(t.res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (t.depth) info.shadow = ShadowDepthKind(d.format);
    info.kind = kTex2D; return t.res.SampleView();
}
namespace {
constexpr uint32_t kMaxTargetMips = 16;
struct DrawnLevels {
    Target* level[kMaxTargetMips] = {};
    uint32_t count = 0;
    uint64_t newest = 0;
};
DrawnLevels FindDrawnLevels(std::unordered_multimap<uint64_t, Target>& targets, const TextureDesc& d, Target& level0) {
    DrawnLevels out;
    out.level[0] = &level0;
    out.count = 1;
    out.newest = level0.writeSeq;
    const uint32_t maxLevels = std::min(d.levels, kMaxTargetMips);
    for (uint32_t l = 1; l < maxLevels; l++) {
        const uint32_t mw = std::max(d.width >> l, 1u);
        const uint32_t mh = std::max(d.height >> l, 1u);
        const uint32_t addr = d.data + LevelOffset(d, l);
        const auto [begin, end] = targets.equal_range(TargetMapKey(addr, false));
        Target* found = nullptr;
        for (auto it = begin; it != end; ++it) {
            Target& cand = it->second;
            if (!cand.drawn || cand.depth || cand.gw != mw || cand.gh != mh) continue;
            if (cand.storage.format != level0.storage.format &&
                !((cand.storage.format == 0x12 || cand.storage.format == 0x1E) &&
                  (level0.storage.format == 0x12 || level0.storage.format == 0x1E))) continue;
            found = &cand;
            break;
        }
        if (!found) break;
        out.level[l] = found;
        out.count = l + 1;
        out.newest = std::max(out.newest, found->writeSeq);
    }
    return out;
}
}  // namespace
void VulkanBackend::CopyToLevel(ImageRes& src, ImageRes& dst, uint32_t level) {
    EndPass();
    Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    Transition(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {int32_t(src.w), int32_t(src.h), 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
    b.dstOffsets[1] = {int32_t(std::max(dst.w >> level, 1u)), int32_t(std::max(dst.h >> level, 1u)), 1};
    vkCmdBlitImage(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
}
VkImageView VulkanBackend::BindTargetMips(const TextureDesc& d, Target& t, uint32_t& levels) {
    const DrawnLevels drawn = FindDrawnLevels(targets_, d, t);
    if (drawn.count <= 1) return VK_NULL_HANDLE;
    TargetMips& m = targetMips_[d.data];
    ImageRes* baseImg = t.linearSS ? ResolveLinear(t) : &t.res;
    if (!baseImg || !baseImg->Valid()) return VK_NULL_HANDLE;
    const bool same = m.img.Valid() && m.img.w == baseImg->w && m.img.h == baseImg->h &&
                      m.img.format == baseImg->format && m.levels == drawn.count;
    if (!same) {
        DeferDestroyImage(m.img);
        m = TargetMips{};
        m.img = CreateImage(baseImg->w, baseImg->h, baseImg->format,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, 1, VK_IMAGE_TYPE_2D, drawn.count);
        if (!m.img.Valid()) return VK_NULL_HANDLE;
        m.levels = drawn.count;
    }
    if (m.written != drawn.newest) {
        for (uint32_t l = 0; l < drawn.count; l++) {
            Target& lt = *drawn.level[l];
            if (!PatchLinear(lt)) return VK_NULL_HANDLE;
            ImageRes* src = lt.linearSS ? ResolveLinear(lt) : &lt.res;
            if (!src || !src->Valid()) return VK_NULL_HANDLE;
            CopyToLevel(*src, m.img, l);
        }
        m.written = drawn.newest;
    }
    Transition(m.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    levels = drawn.count;
    return m.img.SampleView();
}
bool CanPackDepth(const Target& t, const TextureDesc& d) {
    return t.depth && t.storage.format == 0x2E && t.storage.linear && HasStencil(t.res.format) &&
           !t.linearSS && t.dx == 0 && t.w >= t.gw && t.h >= t.gh &&
           t.storage.width == t.gw && t.storage.height == t.gh &&
           d.width <= t.gw && d.height <= t.gh && t.storage.pitch == d.pitch &&
           t.storage.pitch >= 4 * t.gw;
}
// Exact 1x guard used by CPU read-back paths (Sync / Clear).
bool CanPackDepth(const Target& t) {
    return t.w == t.gw && t.h == t.gh && CanPackDepth(t, t.storage);
}

// The packed image belongs to the source, so descriptor sets and framebuffers
// retire with the same segment rules as other target resolves.
ImageRes* VulkanBackend::PackedDepth(Target& t, uint32_t w, uint32_t h) {
    if (!t.resolved.Valid() || t.resolved.w != w || t.resolved.h != h) {
        DeferDestroyImage(t.resolved);
        t.resolved = CreateImage(w, h, kBgra, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!t.resolved.Valid()) return nullptr;
        t.resolveDirty = true;
    }
    if (!t.resolveDirty) return &t.resolved;
    if (!t.res.stencilView)
        t.res.stencilView = MakeView(t.res.image, t.res.format, VK_IMAGE_VIEW_TYPE_2D,
                                     VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1);
    if (!t.res.stencilView) return nullptr;
    const auto pipe = EnsureBlitPipeline(kBgra, false, false, false, 0, true);
    if (!pipe || !PrepareBlitSource(t.res, false)) return nullptr;
    DrawTextures inputs{};
    inputs.view[0] = t.res.SampleView();
    inputs.view[1] = t.res.stencilView;
    const auto cb = UploadAlloc(256, uniformAlignment_);
    if (!cb.cpu) return nullptr;
    const float opts[4] = {1.0f, 1.0f, t.wscale, 0.0f};
    std::memcpy(cb.cpu, opts, sizeof(opts));
    const auto set = AllocDrawSet(cb.buffer, cb.buffer, inputs, {}, 256);
    Target output{};
    output.w = w;
    output.h = h;
    output.res = t.resolved;
    const bool ready = set && BeginTargetPass(&output, nullptr);
    t.resolved.layout = output.res.layout;
    if (!ready) return nullptr;
    vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    BindDrawSet(set, cb, cb);
    VkViewport vp{0, float(h), float(w), -float(h), 0, 1};
    VkRect2D rect{{0, 0}, {w, h}};
    vkCmdSetViewport(Cmd(), 0, 1, &vp);
    vkCmdSetScissor(Cmd(), 0, 1, &rect);
    vkCmdDraw(Cmd(), 3, 1, 0, 0);
    EndPass();
    t.resolveDirty = false;
    return &t.resolved;
}

VkImageView VulkanBackend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    TexInfo& info = stages.info[stage]; info = {};
    stages.rt[stage] = false; stages.k[stage] = 1; stages.wide[stage] = 0; stages.hasDesc[stage] = false;
    TextureDesc d; uint32_t header = s.textures[size_t(stage)];
    if (!header) return VK_NULL_HANDLE;
    if (!DescribeStage(s, stage, d)) { LOG_FIRST(8, "vulkan: stage %d texture %08X is no texture, reads nothing", stage, header); return VK_NULL_HANDLE; }
    stages.desc[stage] = d; stages.hasDesc[stage] = true;
    const FormatInfo& fi = Format(d.format);
    info.kind = TextureKindOf(d); info.rect = d.linear;
    // The BGRA color-target view cannot represent guest Y16 bytes or sampled channels.
    if (fi.host == Host::R16Unorm || d.cube || d.depth != 1 || fi.compressed)
        return BindGuestTexture(s, stage, d, fi, stages);
    const auto [first, last] = targets_.equal_range(SizedTargetKey(d.data, fi.depth, d.width, d.height));
    if (d.levels > 1) {
        if (!fi.depth) {
            for (auto tit = first; tit != last; ++tit) {
                const auto& storage = tit->second.storage;
                const bool sameLayout = d.width == storage.width && d.height == storage.height &&
                                        d.linear == storage.linear && d.pitch == storage.pitch;
                const bool sameFormat = d.format == storage.format ||
                    ((d.format == 0x12 || d.format == 0x1E) && (storage.format == 0x12 || storage.format == 0x1E));
                if (sameLayout && sameFormat && FindDrawnLevels(targets_, d, tit->second).count > 1)
                    return BindTargetTexture(s, stage, d, tit->second, true, stages);
            }
        }
        return BindGuestTexture(s, stage, d, fi, stages);
    }
    if (d.format == 0x12 && d.linear) {
        for (auto& [tk, z] : targets_) {
            if (!z.depth || z.data != d.data || &z == drawDs_ || !z.drawn || !CanPackDepth(z, d) ||
                TargetStale(z.data) || (first != last && first->second.version >= z.version) ||
                DirtyEpoch(z.data, z.bytes) > z.epoch)
                continue;
            const uint32_t pw = std::min(z.w, (z.w * d.width + z.gw - 1) / z.gw);
            const uint32_t ph = std::min(z.h, (z.h * d.height + z.gh - 1) / z.gh);
            ImageRes* packed = PackedDepth(z, pw, ph);
            if (!packed) return VK_NULL_HANDLE;
            targetUsed_[z.data] = frame_;
            Transition(*packed, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            return packed->SampleView();
        }
    }
    for (auto tit = first; tit != last; ++tit) {
        const auto& storage = tit->second.storage;
        const bool sameLayout = d.width == storage.width && d.height == storage.height &&
                                d.linear == storage.linear && d.pitch == storage.pitch;
        const bool sameFormat = d.format == storage.format ||
            (!fi.depth && (d.format == 0x12 || d.format == 0x1E) &&
                           (storage.format == 0x12 || storage.format == 0x1E));
        if (sameLayout && sameFormat) return BindTargetTexture(s, stage, d, tit->second, true, stages);
    }
    return BindGuestTexture(s, stage, d, fi, stages);
}
bool VulkanBackend::BindStageTextures(const State& s, DrawTextures& stages) {
    drawRt_ = boundRt_; drawDs_ = boundDs_;
    for (int i = 0; i < 4; i++) {
        stages.view[i] = BindTexture(s, i, stages);
        if (syncFailed_.load(std::memory_order_relaxed)) return false;
    }
    // Binding textures may perform transfers or feedback but does not
    // replace targets. Recheck writes and layouts on the same pair.
    return PrepareAttachments(s, drawRt_, drawDs_);
}
VkSampler VulkanBackend::StageSamplerFor(const State& s, int i, const DrawTextures& stages, bool clampCoords) {
    const auto& t = s.tss[size_t(i)];
    auto lin = [](uint32_t f) { return f >= 2; };
    bool anisoWanted = t[kTssMinFilter] == 3 || t[kTssMagFilter] == 3;
    uint32_t an = anisoWanted ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    const uint32_t mode = (s.rs[kRsPsTextureModes] >> (i * 5)) & 31;
    const auto& texture = stages.desc[i];
    const bool ordinaryTexture = stages.hasDesc[i] && !stages.rt[i] && !stages.scaledOverlay[i] &&
        stages.info[i].kind == kTex2D && !stages.info[i].shadow && !texture.linear &&
        texture.levels > 1 && (!s.ps || mode == 1 || mode == 2);
    if (!anisoWanted && s.world_anisotropy == UINT32_MAX && app::Get().aniso &&
        lin(t[kTssMinFilter]) && t[kTssMipFilter] && !stages.info[i].shadow)
        an = app::Get().aniso;
    if (!anisoWanted && s.world_anisotropy != UINT32_MAX && s.world_anisotropy && s.rs[kRsZEnable] && ordinaryTexture &&
        t[kTssMinFilter] == 2 && t[kTssMagFilter] == 2 && t[kTssMipFilter] &&
        t[kTssAddressU] <= 3 && t[kTssAddressV] <= 3)
        an = s.world_anisotropy;
    // Compare the inputs before expanding them into a Vulkan create info.
    // Include the effective overrides, including the distinction between
    // disabled comparison and an enabled comparison with index zero.
    SamplerKey key;
    std::copy_n(t.begin(), key.filtering.size(), key.filtering.begin());
    key.border = t[kTssBorderColor];
    key.anisotropy = an;
    key.comparison = stages.info[i].shadow ? 1u + CmpIndex(s.rs[kRsShadowFunc]) : 0u;
    key.clamp = clampCoords && (t[kTssAddressU] == 1 || t[kTssAddressV] == 1);
    key.overlay = stages.scaledOverlay[i];
    auto& recent = recentSamplers_[i];
    if (recent.sampler && recent.key == key) return recent.sampler;

    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = lin(t[kTssMagFilter]) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = lin(t[kTssMinFilter]) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = t[kTssMipFilter] == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = AddressMode(clampCoords && t[kTssAddressU] == 1 ? 3 : t[kTssAddressU]);
    ci.addressModeV = AddressMode(clampCoords && t[kTssAddressV] == 1 ? 3 : t[kTssAddressV]);
    ci.addressModeW = AddressMode(t[kTssAddressW]);
    ci.mipLodBias = BitsF(t[kTssMipLodBias]); ci.minLod = float(t[kTssMaxMipLevel]);
    ci.maxLod = t[kTssMipFilter] ? VK_LOD_CLAMP_NONE : ci.minLod;
    float bc[4]; ColorF(t[kTssBorderColor], bc);
    const bool borderBlack = !bc[0] && !bc[1] && !bc[2] && !bc[3];
    const bool borderWhite = bc[0] == 1.f && bc[1] == 1.f && bc[2] == 1.f && bc[3] == 1.f;
    const bool useCustomBorder = customBorderColor_ && !borderBlack && !borderWhite;
#ifdef VK_EXT_custom_border_color
    ci.borderColor = useCustomBorder ? VK_BORDER_COLOR_FLOAT_CUSTOM_EXT
                   : borderBlack     ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                                     : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
#else
    ci.borderColor = borderBlack ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
#endif
    if (an > 1 && anisotropy_) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = std::min(float(std::min(an, 16u)), maxAnisotropy_);
    }
    if (stages.info[i].shadow) {
        static const uint8_t swap[8] = {0, 4, 2, 6, 1, 5, 3, 7};
        ci.compareEnable = VK_TRUE; ci.compareOp = VkCompareOp(swap[CmpIndex(s.rs[kRsShadowFunc])]);
        ci.magFilter = ci.minFilter = (lin(t[kTssMinFilter]) || lin(t[kTssMagFilter])) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        ci.anisotropyEnable = VK_FALSE;
    }
    if (stages.scaledOverlay[i]) {
        ci.magFilter = ci.minFilter = VK_FILTER_LINEAR;
        ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        ci.mipLodBias = ci.minLod = 0.f;
        ci.maxLod = VK_LOD_CLAMP_NONE;
    }
    recent.key = key;
    recent.sampler = GetSampler(ci, useCustomBorder ? bc : nullptr);
    return recent.sampler;
}
// ---- constants ----
void FillFog(const State& s, bool prog, DrawConstants& c) {
    if (!s.rs[kRsFogEnable]) return;
    if (prog && s.rs[kRsFogTableMode] == 0) { c.fog[0] = 1; c.fog[1] = 0; c.fog[2] = 0; c.fog[3] = 3.0f; return; }
    c.fog[0] = BitsF(s.rs[kRsFogStart]); c.fog[1] = BitsF(s.rs[kRsFogEnd]); c.fog[2] = BitsF(s.rs[kRsFogDensity]); c.fog[3] = float(s.rs[kRsFogTableMode]);
}
void MatMulC(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) for (int col = 0; col < 4; col++) o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] + x[r * 4 + 3] * y[12 + col];
}
void TransposeC(const float* m, float* o) { for (int r = 0; r < 4; r++) for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col]; }
void VulkanBackend::FillConstants(const State& s, const DrawShaders& sh, const DrawTextures& stages, GuestExtent size, DrawConstants& c) {
    // a vertex program's screen space positions are the render target's pixels, SuperSampleScale of them to each of
    // the frame's on a supersampled back buffer; fixed function and pretransformed positions stay in the frame's
    const auto extent = DrawPositionExtent(s, sh.prog, boundRt_ != nullptr, size.w, size.h);
    c.surf[0] = extent.width;
    c.surf[1] = extent.height;
    c.surf[2] = 1.0f / s.zscale;
    const bool is2d = sh.quad || (!sh.prog && !sh.fixed_transform) ||
                      (sh.prog && s.vs && s.vs->program.size() == 12);
    if (size.dx != 0.0f && is2d) {
        if (stages.hasDesc[0]) {
            c.surf[3] = size.dx * (extent.width / float(size.w));
        } else {
            const Target* tg = boundRt_ ? boundRt_ : boundDs_;
            if (tg && size.w > 0) c.surf[0] = float(tg->gw) * (extent.width / float(size.w));
            c.surf[3] = 0.0f;
        }
    } else {
        c.surf[3] = 0.0f;
    }
    if (sh.point != PointShader::None) {
        c.point[0] = sh.pointState.size;
        c.point[1] = sh.pointState.shaderOutput ? 1.f : 0.f;
    }
    ColorF(s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(CmpIndex(SimpleState(s, kMAlphaFunc))) : 7.0f;
    c.misc[2] = float(CmpIndex(s.rs[kRsShadowFunc])); c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
    c.attr = s.attr;
    FillFog(s, sh.prog, c);
    for (int i = 0; i < 8; i++) { ColorF(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]); ColorF(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]); }
    ColorF(SimpleState(s, kMPsFinalConstant0), c.pc[16]); ColorF(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    ColorF(s.rs[kRsTextureFactor], c.tfactor);
    for (int i = 0; i < 4; i++) {
        if (stages.hasDesc[i]) {
            const TextureDesc& d = stages.desc[i];
            c.texsize[i][0] = float(d.width); c.texsize[i][1] = float(d.height);
            // The color render-to-texture alignment offset would shift a
            // shadow comparison footprint relative to its guest RAM view.
            if (stages.rt[i] && !stages.info[i].shadow) {
                float k = stages.k[i];
                c.texsize[i][2] = -0.5f / (float(d.width) * k); c.texsize[i][3] = -0.5f / (float(d.height) * k);
                if (stages.wide[i] > 0) { float n = std::ceil(3.0f * stages.wide[i] * 0.5f); c.spread[i][0] = 3.0f / (n * float(d.width) * k); c.spread[i][1] = 3.0f / (n * float(d.height) * k); c.spread[i][2] = n; }
            }
        }
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = BitsF(t[kTssBumpEnvMat00]); c.bump[i][1] = BitsF(t[kTssBumpEnvMat01]); c.bump[i][2] = BitsF(t[kTssBumpEnvMat10]); c.bump[i][3] = BitsF(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = BitsF(t[kTssBumpEnvLScale]); c.bumpl[i][1] = BitsF(t[kTssBumpEnvLOffset]);
    }
    if (sh.fixed_transform) {
        constexpr size_t kTsView = 2, kTsProj = 3, kTsTex0 = 16, kTsWorld = 256;
        float wv[16], wvp[16], full[16];
        MatMulC(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
        MatMulC(wv, s.transforms[kTsProj].data(), wvp);
        const auto& v = s.viewport;
        const float vw = (size.dx != 0.0f && app::kGame.hor_plus_vsc_row >= 0) ? float(v.w) : float(v.w + size.dx * 2);
        float sx = vw / size.w, sy = float(v.h) / size.h;
        float ox = (2.0f * (v.x + size.dx) + v.w) / size.w - 1, oy = 1 - (2.0f * v.y + v.h) / size.h;
        float vpm[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, v.max_z - v.min_z, 0, ox, oy, v.min_z, 1};
        if (sh.clipFixedDepth)
            for (int i = 0; i < 4; ++i) c.clipZ[i] = wvp[i * 4 + 2];
        MatMulC(wvp, vpm, full); TransposeC(full, c.wvp); TransposeC(wv, c.wv);
        float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) + wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
        float id = det != 0 ? 1.0f / det : 0; float nrm[16] = {};
        for (int r = 0; r < 3; r++) for (int col = 0; col < 3; col++) { int r1 = (r + 1) % 3, r2 = (r + 2) % 3, c1 = (col + 1) % 3, c2 = (col + 2) % 3; nrm[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id; }
        TransposeC(nrm, c.wvn);
        for (int t = 0; t < 4; t++) TransposeC(s.transforms[kTsTex0 + size_t(t)].data(), c.tm[t]);
        std::memcpy(c.mat, s.material.data(), sizeof(float) * 16); c.mat[4][0] = s.material[16];
        ColorF(s.rs[kRsAmbient], c.amb);
        const float* vm = s.transforms[kTsView].data();
        for (int i = 0; i < 8; i++) {
            if (!((sh.fk.types >> (i * 2)) & 3)) continue;
            float f[26]; std::memcpy(f, s.lights[size_t(i)].data(), sizeof(f)); auto& o = c.lt[i];
            for (int j = 0; j < 4; j++) { o[0][j] = f[1 + j]; o[1][j] = f[5 + j]; o[2][j] = f[9 + j]; }
            for (int j = 0; j < 3; j++) { o[3][j] = f[13] * vm[j] + f[14] * vm[4 + j] + f[15] * vm[8 + j] + vm[12 + j]; o[4][j] = f[16] * vm[j] + f[17] * vm[4 + j] + f[18] * vm[8 + j]; }
            o[3][3] = f[19]; o[4][3] = f[20]; o[5][0] = f[21]; o[5][1] = f[22]; o[5][2] = f[23];
            o[6][0] = std::cos(f[24] * 0.5f); o[6][1] = std::cos(f[25] * 0.5f);
        }
    }
}
bool TexcoordRectOf(const Assembled& a, int reg, float lo[2], float hi[2]) {
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > 4096 || !(a.regs >> reg & 1)) return false;
    const VertexElement& e = a.elements[size_t(reg)];
    if (e.format != kDxgiRg32f && e.format != kDxgiRgba32f) return false;
    const VertexBuffer& vb = a.buffers[e.buffer];
    if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
    const uint32_t inBuffer = vb.bytes / vb.stride;
    lo[0] = lo[1] = 3.4028235e38f; hi[0] = hi[1] = -3.4028235e38f;
    auto read = [&](uint32_t v) { float uv[2]; std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
        if (!std::isfinite(uv[0]) || !std::isfinite(uv[1])) return false;
        lo[0] = std::min(lo[0], uv[0]); lo[1] = std::min(lo[1], uv[1]); hi[0] = std::max(hi[0], uv[0]); hi[1] = std::max(hi[1], uv[1]); return true; };
    if (!a.indices.empty()) { if (a.indices.size() > 12288) return false; for (uint32_t idx : a.indices) if (idx >= inBuffer || !read(idx)) return false; }
    else for (uint32_t v = 0; v < a.vertex_count; v++) if (!read(v)) return false;
    return hi[0] > lo[0] && hi[1] > lo[1];
}
void FillUvRect(const State& s, uint32_t prim, uint32_t count, const Assembled& a, const DrawShaders& sh, const DrawTextures& stages, DrawConstants& c) {
    static const bool kOff = std::getenv("XBE_NO_UVRECT") != nullptr;
    if (kOff || prim != 8 || count != 4 || a.vertex_count != 4) return;
    int candidate = -1;
    if (!sh.prog) candidate = -2;
    else { for (int r = 1; r < 16; r++) { if (!(a.regs >> r & 1)) continue; const VertexElement& e = a.elements[size_t(r)]; if (e.format != kDxgiRg32f && e.format != kDxgiRgba32f) continue; if (candidate >= 0) return; candidate = r; } if (candidate < 0) return; }
    for (int i = 0; i < 4; i++) {
        if (!stages.view[i] || stages.rt[i] || stages.info[i].kind != kTex2D || stages.info[i].shadow || (stages.info[i].flags & kTexWide) || !s.textures[size_t(i)] || !stages.hasDesc[i]) continue;
        const TextureDesc& d = stages.desc[i];
        if (!d.width || !d.height || d.levels != 1) continue;
        if (!sh.prog && ((sh.fk.tex[i] >> 4) & 7)) continue;
        const int reg = candidate >= 0 ? candidate : 9 + int(sh.fk.tex[i] & 3);
        float lo[2], hi[2]; if (!TexcoordRectOf(a, reg, lo, hi)) continue;
        const float w = float(d.width), hgt = float(d.height); float l, t, r, b;
        if (stages.info[i].rect) { if (lo[0] < -0.5f || lo[1] < -0.5f || hi[0] > w + 0.5f || hi[1] > hgt + 0.5f) continue; l = (lo[0] + 0.5f) / w; r = (hi[0] - 0.5f) / w; t = (lo[1] + 0.5f) / hgt; b = (hi[1] - 0.5f) / hgt; }
        else { if (lo[0] < -1e-4f || lo[1] < -1e-4f || hi[0] > 1.0001f || hi[1] > 1.0001f) continue; l = lo[0] + 0.5f / w; r = hi[0] - 0.5f / w; t = lo[1] + 0.5f / hgt; b = hi[1] - 0.5f / hgt; }
        if (r <= l) { l = r = (l + r) * 0.5f; r += 1e-7f; } if (b <= t) { t = b = (t + b) * 0.5f; b += 1e-7f; }
        c.uvrect[i][0] = l; c.uvrect[i][1] = t; c.uvrect[i][2] = r; c.uvrect[i][3] = b;
    }
}
bool UnitTexcoordsOf(const Assembled& a) {
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > 4096) return false;
    bool any = false;
    for (int r = 0; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != kDxgiRg32f) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) { float uv[2]; std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv)); if (!(uv[0] >= -1e-4f && uv[0] <= 1.0001f && uv[1] >= -1e-4f && uv[1] <= 1.0001f)) return false; }
        any = true;
    }
    return any;
}
void VulkanBackend::BindDrawSet(VkDescriptorSet set, const Alloc& vc, const Alloc& dc) {
    const uint32_t offsets[] = {uint32_t(vc.off), uint32_t(dc.off)};
    // Dynamic offsets select immutable allocations within this segment.
    if (targetPassActive_ && activeSet_ == set &&
        activeVertexOffset_ == offsets[0] && activeDrawOffset_ == offsets[1]) return;
    activeSet_ = targetPassActive_ ? set : VK_NULL_HANDLE;
    activeVertexOffset_ = offsets[0];
    activeDrawOffset_ = offsets[1];
    vkCmdBindDescriptorSets(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 1, &set, 2, offsets);
}
VkDescriptorSet VulkanBackend::AllocDrawSet(VkBuffer vcBuf, VkBuffer dcBuf,
                                            const DrawTextures& stages, const std::array<VkSampler, 4>& samplers,
                                            VkDeviceSize sharedConstantSize) {
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    EnsureRecording(); CheckAllocGeneration("descriptor set");  // as UploadAlloc: the set must come from the open segment's pool
    ai.descriptorPool = Cur().pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &setLayout_;
    const DrawSetKey key{{vcBuf, dcBuf},
                         {sharedConstantSize ? sharedConstantSize : sizeof(float) * 4 * 192,
                          sharedConstantSize ? sharedConstantSize : sizeof(DrawConstants)},
                         {stages.view[0], stages.view[1], stages.view[2], stages.view[3]}, samplers};
    auto& sets = Cur().drawSets;
    auto& recent = Cur().recentSet;
    if (recent && recent->first == key) return recent->second;
    if (const auto it = sets.find(key); it != sets.end()) {
        recent = &*it;
        return it->second;
    }
    VkResult ar = vkAllocateDescriptorSets(device_, &ai, &set);
    if (ar != VK_SUCCESS) { LOG_FIRST(16, "vulkan: vkAllocateDescriptorSets failed: VkResult %d (%u sets in this segment)", int(ar), Cur().sets); return VK_NULL_HANDLE; }
    Cur().sets++;
    VkDescriptorBufferInfo bi[2] = {
        {vcBuf, 0, key.ranges[0]},
        {dcBuf, 0, key.ranges[1]},
    };
    VkDescriptorImageInfo ii[8]{}; VkWriteDescriptorSet w[10]{};
    for (int i = 0; i < 10; i++) { w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet = set; w[i].dstBinding = uint32_t(i); w[i].descriptorCount = 1; }
    w[0].descriptorType = w[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; w[0].pBufferInfo = &bi[0]; w[1].pBufferInfo = &bi[1];
    for (int i = 0; i < 4; i++) {
        ii[i].sampler = samplers[i] ? samplers[i] : nullSampler_; ii[i].imageView = stages.view[i] ? stages.view[i] : nullImage_.SampleView(); ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        w[2 + i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[2 + i].pImageInfo = &ii[i];
        ii[4 + i].sampler = ii[i].sampler; w[6 + i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; w[6 + i].pImageInfo = &ii[4 + i];
    }
    vkUpdateDescriptorSets(device_, 10, w, 0, nullptr);
    recent = &*sets.emplace(key, set).first;
    return set;
}
bool VulkanBackend::BeginTargetPass(Target* rt, Target* ds) {
    const VkImageView color = rt ? rt->res.view : VK_NULL_HANDLE;
    const VkImageView depth = ds ? ds->res.view : VK_NULL_HANDLE;
    if (targetPassActive_ && activeColor_ == color && activeDepth_ == depth) return true;
    EndPass();
    VkRenderPass rp = RenderPassFor(rt ? kBgra : VK_FORMAT_UNDEFINED, ds ? ds->res.format : VK_FORMAT_UNDEFINED,
                                    rt != nullptr, ds != nullptr);
    if (rt) {
        Transition(rt->res, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        rt->resolveDirty = true;
    }
    if (ds) Transition(ds->res, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkImageView views[2]; uint32_t n = 0;
    if (rt) views[n++] = rt->res.view;
    if (ds) views[n++] = ds->res.view;
    const auto [w, h] = AttachmentExtent(rt, ds);
    static const bool cache = std::getenv("XBE_DISABLE_FRAMEBUFFER_CACHE") == nullptr;
    // A framebuffer is immutable. Reuse it only inside the segment that owns
    // these references; render passes and barriers still occur in draw order.
    EnsureRecording();
    auto& framebuffers = Cur().framebuffers;
    VkFramebuffer fbOut = VK_NULL_HANDLE;
    if (cache) {
        for (const auto& entry : framebuffers) {
            if (entry.pass == rp && entry.color == color && entry.depth == depth) {
                fbOut = entry.framebuffer;
                break;
            }
        }
    }
    if (!fbOut) {
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = rp; fi.attachmentCount = n; fi.pAttachments = views; fi.width = w; fi.height = h; fi.layers = 1;
        const VkResult result = vkCreateFramebuffer(device_, &fi, nullptr, &fbOut);
        if (result != VK_SUCCESS) {
            LOG_FIRST(16, "vulkan: target framebuffer creation failed: VkResult %d (%ux%u)", int(result), w, h);
            return false;
        }
        if (cache) framebuffers.push_back({rp, color, depth, fbOut});
        else Cur().garbage.push_back([this, fb = fbOut] { vkDestroyFramebuffer(device_, fb, nullptr); });
    }
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = rp; bi.framebuffer = fbOut; bi.renderArea = {{0, 0}, {w, h}};
    vkCmdBeginRenderPass(Cmd(), &bi, VK_SUBPASS_CONTENTS_INLINE);
    activeColor_ = color;
    activeDepth_ = depth;
    targetPassActive_ = true;
    return true;
}
void VulkanBackend::EndPass() {
    if (!targetPassActive_) return;
    targetPassActive_ = false;
    activeSet_ = VK_NULL_HANDLE;
    activeDrawPipeline_ = VK_NULL_HANDLE;
    activeVertexBuffer_ = VK_NULL_HANDLE;
    activeIndexBuffer_ = VK_NULL_HANDLE;
    drawStateSet_ = false;
    vkCmdEndRenderPass(Cmd());
}
void VulkanBackend::SetViewportScissor(const State& s, GuestExtent size, uint32_t targetW, uint32_t targetH) {
    float W = float(targetW), H = float(targetH);
    const float drawWidth = W * s.draw_horizontal_scale;
    const float drawLeft = (W - drawWidth) * 0.5f;
    VkViewport vp{drawLeft, H, drawWidth, -H, 0, 1};  // negative height: shaders emit D3D clip space
    if (!drawStateSet_ || std::memcmp(&activeViewport_, &vp, sizeof(vp)) != 0) {
        vkCmdSetViewport(Cmd(), 0, 1, &vp);
        activeViewport_ = vp;
    }
    float sc = W / size.w;
    const Target& rasterTarget = *(boundRt_ ? boundRt_ : boundDs_);
    // A guest overlay can use a narrower X extent on a wide attachment.
    const float sy = (rasterTarget.linearSS || s.draw_guest_screen) ? H / rasterTarget.gh : sc;
    int32_t x0 = int32_t((s.viewport.x + size.dx) * sc), y0 = int32_t(s.viewport.y * sy);
    int32_t x1 = int32_t((s.viewport.x + s.viewport.w + size.dx) * sc), y1 = int32_t((s.viewport.y + s.viewport.h) * sy);
    if (s.scissor_count) { x0 = std::max(x0, int32_t((s.scissors[0] + size.dx) * sc)); y0 = std::max(y0, int32_t(s.scissors[1] * sy)); x1 = std::min(x1, int32_t((s.scissors[2] + size.dx) * sc)); y1 = std::min(y1, int32_t(s.scissors[3] * sy)); }
    if (size.dx != 0) { if (x0 <= int32_t(size.dx * sc)) x0 = 0; if (x1 >= int32_t((float(size.w) - size.dx) * sc)) x1 = int32_t(W); }
    if (s.draw_horizontal_scale != 1.0f) {
        x0 = int32_t(std::floor(drawLeft + x0 * s.draw_horizontal_scale));
        x1 = int32_t(std::ceil(drawLeft + x1 * s.draw_horizontal_scale));
    }
    const auto area = AttachmentExtent(boundRt_, boundDs_);
    int32_t cx0 = std::clamp<int32_t>(x0, 0, int32_t(area.width)), cy0 = std::clamp<int32_t>(y0, 0, int32_t(area.height));
    int32_t cx1 = std::clamp<int32_t>(x1, 0, int32_t(area.width)), cy1 = std::clamp<int32_t>(y1, 0, int32_t(area.height));
    VkRect2D rect{{cx0, cy0}, {uint32_t(std::max(0, cx1 - cx0)), uint32_t(std::max(0, cy1 - cy0))}};
    if (!drawStateSet_ || std::memcmp(&activeScissor_, &rect, sizeof(rect)) != 0) {
        vkCmdSetScissor(Cmd(), 0, 1, &rect);
        activeScissor_ = rect;
    }
}
bool VulkanBackend::DrawGeometry(const Assembled& a) {
    // Generated list indices are local to vertex_count. Keep the guest
    // index type whenever every local index fits, without changing topology.
    const bool narrow = !a.index16 && a.index_count && a.vertex_count <= UINT16_MAX &&
                        a.index_src == a.indices.data();
    const bool index16 = a.index16 || narrow;
    VkBuffer bufs[16];
    VkDeviceSize offs[16];
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < a.buffer_count; ++i) {
        offs[i] = bytes;
        bytes = (bytes + a.buffers[i].bytes + 15) & ~uint64_t(15);
    }
    const uint64_t ibytes = a.topology == Topology::Points ? 0 : uint64_t(a.index_count) * (index16 ? 2 : 4);
    // Keep binding zero at the start of the ring. Round the next offset
    // to both a whole vertex and the existing 16-byte upload alignment.
    // Points use instance-rate input and need the actual byte offset.
    const auto stride = a.buffers[0].stride;
    const bool stream = a.buffer_count == 1 && a.regs && a.topology != Topology::Points &&
                        stride && stride <= 256 && !(stride & 3);
    uint32_t firstVertex = 0;
    if (stream) {
        auto& frame = Cur();
        // The lowest set bit gives the power-of-two alignment of the stride.
        const uint32_t group = std::max(1u, 16u / (stride & -stride));
        const uint32_t step = stride * group;
        const uint64_t next = (frame.used + step - 1) / step;
        if (next * step + bytes + ibytes <= kUploadSize) {
            frame.used = next * step;
            firstVertex = uint32_t(next * group);
        }
    }
    Alloc upload = UploadAlloc(bytes + ibytes, 16);
    if (!upload.cpu) return false;
    for (uint32_t i = 0; i < a.buffer_count; ++i) {
        std::memcpy(upload.cpu + offs[i], a.buffers[i].src, a.buffers[i].bytes);
        bufs[i] = upload.buffer;
        offs[i] += upload.off;
    }
    // If padding would overflow the ring, retain the actual binding offset.
    if (firstVertex) offs[0] = 0;
    if (a.buffer_count && (!stream || upload.buffer != activeVertexBuffer_ || offs[0] != activeStreamOffset_)) {
        vkCmdBindVertexBuffers(Cmd(), 0, a.buffer_count, bufs, offs);
        activeVertexBuffer_ = bufs[0];
        activeStreamOffset_ = offs[0];
    }
    if (a.topology == Topology::Points) {
        vkCmdDraw(Cmd(), 4, a.draw_count, 0, 0);
    } else if (a.index_count) {
        if (narrow) {
            auto* dst = reinterpret_cast<uint16_t*>(upload.cpu + bytes);
            for (uint32_t i = 0; i < a.index_count; ++i) dst[i] = uint16_t(a.indices[i]);
        } else {
            std::memcpy(upload.cpu + bytes, a.index_src, ibytes);
        }
        // The aligned upload offset is an integral number of indices. Keep
        // the binding for consecutive draws in this pass, including overflow
        // allocations only while the same buffer is still bound.
        const VkIndexType type = index16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        if (upload.buffer != activeIndexBuffer_ || type != activeIndexType_) {
            vkCmdBindIndexBuffer(Cmd(), upload.buffer, 0, type);
            activeIndexBuffer_ = upload.buffer;
            activeIndexType_ = type;
        }
        const uint32_t firstIndex = uint32_t((upload.off + bytes) / (index16 ? 2 : 4));
        vkCmdDrawIndexed(Cmd(), a.index_count, 1, firstIndex, a.base_vertex + int32_t(firstVertex), 0);
    } else vkCmdDraw(Cmd(), a.draw_count, 1, firstVertex, 0);
    return true;
}
DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count) {
    DrawShaders sh; sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // A pretransformed pass with no depth surface cannot depth-test. A
    // leftover Z enable must not toggle the far-edge UV correction between
    // passes, particularly when each pass samples the preceding result.
    const bool screenSpace = !s.rs[kRsZEnable] || (a.pretransformed && !s.zs.header);
    sh.quad = a.topology != Topology::Points && count <= 6 && screenSpace;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    if (a.topology == Topology::Points) {
        sh.pointState = PointRaster(s, sh.prog);
        sh.point = sh.pointState.sprite ? PointShader::Sprite : PointShader::Plain;
        if (!sh.pointState.supported)
            LOG_FIRST(4, "vulkan: unverified fixed-function point attenuation; drawing with the unattenuated size");
    }
    if (!sh.prog) sh.fk = MakeFixedKey(s); return sh;
}
uint64_t VertexKeyOf(const State& s, const Assembled& a, const DrawShaders& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | 0x10000ull);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= 0x5A5Aull;
    if (sh.quad) vkey ^= 0xC3C30000ull;
    if (sh.point != PointShader::None) {
        const auto point = uint32_t(sh.point);
        vkey = Hash(&point, sizeof(point), vkey);
    }
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    if (sh.clipFixedDepth) vkey ^= 0x7A9B4EF893121D61ull;
    if (sh.wbuffer) vkey ^= 0x9CCAC056DC823211ull;
    if (sh.clampFarDepth) vkey ^= 0xC36AB7317E812D95ull;
    if (!sh.vertexEpilogue.empty())
        vkey = Hash(sh.vertexEpilogue.data(), sh.vertexEpilogue.size(), vkey);
    return vkey;
}
void BuildPsoKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, Target* rt, Target* ds, bool logicSupported, PsoKey& k) {
    std::memset(&k, 0, sizeof(k)); k.vs = vh; k.ps = ph; k.input = PipelineVertexInput(a);
    k.topo = uint32_t(a.topology); k.strip = a.strip; k.rtfmt = rt ? uint32_t(kBgra) : 0;
    k.sref = SimpleState(s, kMStencilRef) & 0xFF;
    const uint32_t rawEnable = SimpleState(s, kMLogicOpEnable);
    const uint32_t logic = rawEnable & kLogicOpOverride
        ? ((rawEnable & 1u) ? SimpleState(s, kMLogicOp) : 0u) : s.rs[kRsLogicOp];
    if (rt && logic) {
        const uint32_t format = rt->storage.format;
        if (logicSupported && (format == 0x06 || format == 0x12) && logic >= 0x1500 && logic <= 0x150F)
            k.logic = logic;
        else
            LOG_FIRST(4, "vulkan: LogicOp %04X unavailable for guest format %02X on this device", logic, format);
    }
    k.blend = !k.logic && SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) { k.src = SimpleState(s, kMSrcBlend); k.dst = SimpleState(s, kMDestBlend); k.op = SimpleState(s, kMBlendOp); }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
    if (ds) {
        k.dsfmt = ds->res.format;
        k.zen = s.rs[kRsZEnable] != 0;
        if (k.zen) { k.zwrite = SimpleState(s, kMZWriteEnable) != 0; k.zfunc = SimpleState(s, kMZFunc); }
        k.sten = s.rs[kRsStencilEnable] != 0 && HasStencil(ds->res.format);
        if (k.sten) { k.sfunc = SimpleState(s, kMStencilFunc); k.smask = SimpleState(s, kMStencilMask) & 0xFF; k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF; k.sfail = s.rs[kRsStencilFail]; k.szfail = SimpleState(s, kMStencilZFail); k.spass = SimpleState(s, kMStencilPass); }
        if (a.topology == Topology::Triangles && SimpleState(s, kMSolidOffsetEnable)) {
            k.zbias = int32_t(std::lround(BitsF(SimpleState(s, kMDepthOffset)) * 16777215.0f / s.zscale));
            const Target& raster = rt ? *rt : *ds;
            const float width = raster.gw + 2.0f * raster.dx;
            const float scaleX = raster.w * s.draw_horizontal_scale / width;
            const float scaleY = float(raster.h) / raster.gh;
            // Vulkan exposes one scalar for max(abs(dz/dx), abs(dz/dy)).
            // Use the geometric mean to balance both directions when anisotropic.
            k.zslope = BitsF(SimpleState(s, kMSlopeScale)) * std::sqrt(scaleX * scaleY);
        }
    }
    const auto cull = s.rs[kRsCullMode], front = s.rs[kRsFrontFace];
    k.ccw = front ? front == 0x901 : cull == 0x900;
    if (cull && a.topology == Topology::Triangles)
        k.cull = cull == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK :
            cull == front ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
    k.fill = s.rs[kRsFillMode];
}
// ---- XBE_VK_DEBUG_DRAW: one draw in full, every 60th present ----
// The vertex stage worked on the CPU the way the generated HLSL does it (VertexProgramHlsl's microcode
// fields, FixedVertexHlsl's pretransformed path, kVsEpilogue's pixel to clip step), so the log states
// where a draw lands and what it samples instead of leaving it to be guessed from a picture.
uint32_t VsField(const uint32_t* t, int sub, int bit, int len) { return (t[sub] >> bit) & ((1u << len) - 1); }
void VsWrite(float* dst, const float* src, uint32_t mask) { for (int i = 0; i < 4; i++) if ((mask >> (3 - i)) & 1) dst[i] = src[i]; }
float VsMagClamp(float v) { float m = std::clamp(std::fabs(v), 5.42101e-20f, 1.84467e+19f); return v < 0 ? -m : m; }
// out: by output register, 0 oPos, 3 oD0, 4 oD1, 5 oFog, 6 oPts, 7 oB0, 8 oB1, 9 to 12 oT0 to oT3
void EvalVertexProgram(const std::vector<uint32_t>& prog, uint16_t regs, const float (&v)[16][4], const std::array<std::array<float, 4>, 192>& c,
                       float (&out)[16][4], std::vector<int>& reads) {
    float R[13][4] = {};  // R0 to R11, R12 is oPos
    std::memset(out, 0, sizeof(out));
    for (int o : {3, 7, 9, 10, 11, 12}) out[o][3] = 1;
    out[6][0] = out[6][1] = out[6][2] = out[6][3] = 1;
    int a0 = 0;
    auto operand = [&](const uint32_t* t, int which, float (&o)[4]) {
        uint32_t neg, sw[4], reg, mux;
        if (which == 0) { neg = VsField(t, 1, 8, 1); sw[0] = VsField(t, 1, 6, 2); sw[1] = VsField(t, 1, 4, 2); sw[2] = VsField(t, 1, 2, 2); sw[3] = VsField(t, 1, 0, 2); reg = VsField(t, 2, 28, 4); mux = VsField(t, 2, 26, 2); }
        else if (which == 1) { neg = VsField(t, 2, 25, 1); sw[0] = VsField(t, 2, 23, 2); sw[1] = VsField(t, 2, 21, 2); sw[2] = VsField(t, 2, 19, 2); sw[3] = VsField(t, 2, 17, 2); reg = VsField(t, 2, 13, 4); mux = VsField(t, 2, 11, 2); }
        else {
            neg = VsField(t, 2, 10, 1); sw[0] = VsField(t, 2, 8, 2); sw[1] = VsField(t, 2, 6, 2); sw[2] = VsField(t, 2, 4, 2); sw[3] = VsField(t, 2, 2, 2);
            reg = VsField(t, 2, 0, 2) << 2 | VsField(t, 3, 30, 2); mux = VsField(t, 3, 28, 2);
        }
        const float one[4] = {1, 1, 1, 1}, unit[4] = {0, 0, 0, 1}; const float* base;
        if (mux == 1) base = R[std::min<uint32_t>(reg, 12)];
        else if (mux == 2) { uint32_t vi = VsField(t, 1, 9, 4); base = (regs >> vi) & 1 ? v[vi] : vi == 3 ? one : unit; }
        else { uint32_t cr = VsField(t, 1, 13, 8); int idx = VsField(t, 3, 1, 1) ? std::clamp(a0 + int(cr), 0, 191) : int(cr); base = c[size_t(idx)].data(); reads.push_back(idx); }
        for (int i = 0; i < 4; i++) o[i] = neg ? -base[sw[i]] : base[sw[i]];
    };
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        const uint32_t* t = &prog[n];
        uint32_t mac = VsField(t, 1, 21, 4), ilu = VsField(t, 1, 25, 3);
        if (mac || ilu) {
            float A[4], B[4], C[4], mr[4] = {}, ir[4] = {};
            operand(t, 0, A); operand(t, 1, B); operand(t, 2, C);
            const auto mul = [](float x, float y) {
                return !(std::bit_cast<uint32_t>(x) & 0x7F800000u) ||
                       !(std::bit_cast<uint32_t>(y) & 0x7F800000u) ? 0.0f : x * y;
            };
            const auto order = [](float x) {
                const uint32_t bits = std::bit_cast<uint32_t>(x);
                return bits ^ ((bits >> 31) ? 0xFFFFFFFFu : 0x80000000u);
            };
            switch (mac) {
                case 1: case 13: std::memcpy(mr, A, sizeof(mr)); break;
                case 2: for (int i = 0; i < 4; i++) mr[i] = mul(A[i], B[i]); break;
                case 3: for (int i = 0; i < 4; i++) mr[i] = A[i] + C[i]; break;
                case 4: for (int i = 0; i < 4; i++) mr[i] = mul(A[i], B[i]) + C[i]; break;
                case 5: mr[0] = mr[1] = mr[2] = mr[3] = mul(A[0], B[0]) + mul(A[1], B[1]) + mul(A[2], B[2]); break;
                case 6: mr[0] = mr[1] = mr[2] = mr[3] = mul(A[0], B[0]) + mul(A[1], B[1]) + mul(A[2], B[2]) + B[3]; break;
                case 7: mr[0] = mr[1] = mr[2] = mr[3] = mul(A[0], B[0]) + mul(A[1], B[1]) + mul(A[2], B[2]) + mul(A[3], B[3]); break;
                case 8: mr[0] = 1; mr[1] = mul(A[1], B[1]); mr[2] = A[2]; mr[3] = B[3]; break;
                case 9: for (int i = 0; i < 4; i++) mr[i] = std::min(A[i], B[i]); break;
                case 10: for (int i = 0; i < 4; i++) mr[i] = std::max(A[i], B[i]); break;
                case 11: for (int i = 0; i < 4; i++) mr[i] = order(A[i]) < order(B[i]) ? 1.0f : 0.0f; break;
                case 12: for (int i = 0; i < 4; i++) mr[i] = order(A[i]) >= order(B[i]) ? 1.0f : 0.0f; break;
                default: break;
            }
            float x = C[0], whole = std::floor(x), mag = std::fabs(x), l2 = std::log2(mag), ex = std::floor(l2);
            switch (ilu) {
                case 1: std::memcpy(ir, C, sizeof(ir)); break;
                case 2: ir[0] = ir[1] = ir[2] = ir[3] = 1.0f / x; break;
                case 3: ir[0] = ir[1] = ir[2] = ir[3] = VsMagClamp(1.0f / x); break;
                case 4: ir[0] = ir[1] = ir[2] = ir[3] = x == 0 ? INFINITY : 1.0f / std::sqrt(mag); break;
                case 5: ir[0] = std::exp2(whole); ir[1] = x - whole; ir[2] = std::exp2(x); ir[3] = 1; break;
                case 6: if (mag == 0) { ir[0] = ir[2] = -INFINITY; ir[1] = ir[3] = 1; } else { ir[0] = ex; ir[1] = mag / std::exp2(ex); ir[2] = l2; ir[3] = 1; } break;
                case 7: { const float cap = 127.99609375f; float d = std::max(C[0], 0.0f);
                          ir[0] = 1; ir[1] = d; ir[2] = d > 0 ? (C[3] == 0 ? 1.0f : std::exp2(std::clamp(C[3], -cap, cap) * std::log2(std::max(C[1], 0.0f)))) : 0; ir[3] = 1; break; }
                default: break;
            }
            uint32_t r = VsField(t, 3, 20, 4), omask = VsField(t, 3, 12, 4);
            if (mac == 13) a0 = int(std::floor(mr[0] + 1e-3f));
            else if (mac) { uint32_t m = VsField(t, 3, 24, 4); if (ilu && r == 1) m = 0; if (m && r <= 12) VsWrite(R[r], mr, m); }
            if (ilu) { uint32_t m = VsField(t, 3, 16, 4), d = mac ? 1 : r; if (m && d <= 12) VsWrite(R[d], ir, m); }
            bool useIlu = VsField(t, 3, 2, 1) == 1;
            if (omask && VsField(t, 3, 11, 1) && ((useIlu && ilu) || (!useIlu && mac && mac != 13))) {
                uint32_t o = VsField(t, 3, 3, 8) & 0xF;
                VsWrite(o == 0 ? R[12] : out[o], useIlu ? ir : mr, omask);
            }
        }
        if (VsField(t, 3, 0, 1)) break;
    }
    std::memcpy(out[0], R[12], sizeof(out[0]));
}
// one register of one vertex as the shader reads it: the element's components, (0, 0, 0, 1) behind them, then
// the decode the vertex shader finishes a raw element with
void ReadVertexRegister(const Assembled& a, int r, uint32_t vtx, float (&o)[4]) {
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    const VertexElement& e = a.elements[size_t(r)]; const VertexBuffer& vb = a.buffers[e.buffer];
    if (!vb.src || !vb.stride || uint64_t(vtx + 1) * vb.stride > vb.bytes) return;
    const uint8_t* p = vb.src + size_t(vtx) * vb.stride + e.offset;
    auto f32 = [&](int n) { std::memcpy(o, p, size_t(n) * 4); };
    auto i16 = [&](int n, float div) { for (int i = 0; i < n; i++) { int16_t x; std::memcpy(&x, p + i * 2, 2); o[i] = div ? std::max(x / div, -1.0f) : float(x); } };
    auto u8 = [&](int n) { for (int i = 0; i < n; i++) o[i] = p[i] / 255.0f; };
    switch (e.format) {
        case kDxgiRgba32f: f32(4); break; case kDxgiRgb32f: f32(3); break; case kDxgiRg32f: f32(2); break; case kDxgiR32f: f32(1); break;
        case kDxgiR32u: { uint32_t u; std::memcpy(&u, p, 4); o[0] = float(u); break; }
        case kDxgiRgba16Snorm: i16(4, 32767); break; case kDxgiRg16Snorm: i16(2, 32767); break; case kDxgiR16Snorm: i16(1, 32767); break;
        case kDxgiRgba16Sint: i16(4, 0); break; case kDxgiRg16Sint: i16(2, 0); break; case kDxgiR16Sint: i16(1, 0); break;
        case kDxgiRgba8: u8(4); break; case kDxgiRg8: u8(2); break; case kDxgiR8: u8(1); break;
        case kDxgiBgra8: o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; o[3] = p[3] / 255.0f; break;
        default: break;
    }
    switch (uint32_t(a.decode >> (r * 4)) & 15) {
        case kDecodeW1: case kDecodeIntW1: o[3] = 1; break;
        case kDecodePacked: { uint32_t u; std::memcpy(&u, p, 4);
            o[0] = std::max(float(int32_t(u << 21) >> 21) / 1023.0f, -1.0f); o[1] = std::max(float(int32_t(u << 10) >> 21) / 1023.0f, -1.0f);
            o[2] = std::max(float(int32_t(u) >> 22) / 511.0f, -1.0f); o[3] = 1; break; }
        case kDecodeFloat2H: o[3] = o[2]; o[2] = 0; break;
        default: break;
    }
}
void VulkanBackend::LogDraw(const State& s, uint32_t prim, uint32_t count, const Assembled& a, const DrawShaders& sh, const DrawTextures& stages,
                            const DrawConstants& c, GuestExtent size) {
    const Target* rt = boundRt_ ? boundRt_ : boundDs_;
    const uint32_t W = rt ? rt->w : 0, H = rt ? rt->h : 0;
    LOGR("vk-draw: present %llu rt %08X prim %u count %u | %u vertices, %u indices, draw count %u, topology %u strip %d",
         (unsigned long long)presents_, s.rt.data, prim, count, a.vertex_count, a.index_count, a.draw_count, uint32_t(a.topology), int(a.strip));
    LOGR("vk-draw:  vertex shader %08X: %s, pretransformed %d, quad %d, registers %04X, decode %llX | pixel shader %08X: %s",
         s.vs_handle, sh.prog ? "program" : "fixed function (FVF)", int(a.pretransformed), int(sh.quad), a.regs, (unsigned long long)a.decode,
         s.ps ? s.ps->handle : 0, s.ps ? "programmable" : "fixed function");
    if (s.vs && (s.vs_handle & 1)) {
        std::string decl; char tok[16];
        for (uint32_t d : s.vs->decl) { std::snprintf(tok, sizeof(tok), " %08X", d); decl += tok; }
        LOGR("vk-draw:  declaration%s | program %zu instructions", decl.c_str(), s.vs->program.size() / 4);
    }
    const auto& v = s.viewport;
    std::string sc; char buf[96];
    for (uint32_t i = 0; i < s.scissor_count; i++) { std::snprintf(buf, sizeof(buf), " (%u,%u)-(%u,%u)", s.scissors[i * 4], s.scissors[i * 4 + 1], s.scissors[i * 4 + 2], s.scissors[i * 4 + 3]); sc += buf; }
    LOGR("vk-draw:  viewport (%u,%u %ux%u z %.3f..%.3f) scissors %u%s | screen space offset (%.5f,%.5f) zscale %.0f | multisample antialias %u mask %08X mode %u rendertarget mode %u shadowfunc %u",
         v.x, v.y, v.w, v.h, double(v.min_z), double(v.max_z), s.scissor_count, sc.c_str(), double(s.ss_offset_x), double(s.ss_offset_y), double(s.zscale),
         s.rs[kRsMultiSampleAntiAlias], s.rs[kRsMultiSampleMask], s.rs[kRsMultiSampleMode], s.rs[kRsMultiSampleRenderTargetMode], CmpIndex(s.rs[kRsShadowFunc]));
    LOGR("vk-draw:  target guest %ux%u host %ux%u (render scale %.3f) | guest extent %ux%u dx %.1f supersample %.0fx%.0f | surf (%.1f, %.1f, %.3g)",
         rt ? rt->gw : 0, rt ? rt->gh : 0, W, H, double(scale_), size.w, size.h, double(size.dx), double(s.super_x), double(s.super_y),
         double(c.surf[0]), double(c.surf[1]), double(c.surf[2]));
    for (int i = 0; i < 4; i++) {
        if (!stages.hasDesc[i]) continue;
        const TextureDesc& d = stages.desc[i];
        LOGR("vk-draw:  stage %d texture %08X format %02X %s %ux%u depth %u levels %u pitch %u linear %d cube %d, %u bytes | target %d kind %u rect %u shadow %u addr (%u,%u) filter (%u,%u) border %08X | texsize (%.0f, %.0f, %.6f, %.6f) uvrect (%.5f,%.5f)-(%.5f,%.5f)",
             i, d.data, d.format, Format(d.format).name, d.width, d.height, d.depth, d.levels, d.pitch, int(d.linear), int(d.cube), TotalSize(d),
             int(stages.rt[i]), stages.info[i].kind, stages.info[i].rect, stages.info[i].shadow, s.tss[size_t(i)][kTssAddressU], s.tss[size_t(i)][kTssAddressV],
             s.tss[size_t(i)][kTssMinFilter], s.tss[size_t(i)][kTssMagFilter], s.tss[size_t(i)][kTssBorderColor],
             double(c.texsize[i][0]), double(c.texsize[i][1]), double(c.texsize[i][2]), double(c.texsize[i][3]),
             double(c.uvrect[i][0]), double(c.uvrect[i][1]), double(c.uvrect[i][2]), double(c.uvrect[i][3]));
    }
    for (int r = 0; r < 16; r++) if ((a.regs >> r) & 1) {
        const VertexElement& e = a.elements[size_t(r)];
        LOGR("vk-draw:  register %d: format %u, buffer %u offset %u stride %u", r, e.format, e.buffer, e.offset, a.buffers[e.buffer].stride);
    }
    std::vector<int> reads;
    for (uint32_t vtx = 0; vtx < std::min(a.vertex_count, 4u); vtx++) {
        float in[16][4] = {}, out[16][4] = {};
        std::string regs;
        for (int r = 0; r < 16; r++) if ((a.regs >> r) & 1) {
            ReadVertexRegister(a, r, vtx, in[r]);
            std::snprintf(buf, sizeof(buf), " v%d (%.4f, %.4f, %.4f, %.4f)", r, double(in[r][0]), double(in[r][1]), double(in[r][2]), double(in[r][3])); regs += buf;
        }
        LOGR("vk-draw:  vertex %u:%s", vtx, regs.c_str());
        float p[4];
        if (sh.prog) { EvalVertexProgram(s.vs->program, a.regs, in, s.vsc, out, reads); std::memcpy(p, out[0], sizeof(p)); }
        else if (a.pretransformed) { p[0] = in[0][0]; p[1] = in[0][1]; p[2] = in[0][2] / c.surf[2]; p[3] = in[0][3] == 0 ? 1 : 1 / in[0][3]; std::memcpy(out[9], in[9], sizeof(out[9])); }
        else {
            // FillConstants' wvp already holds the viewport: clip space straight out, shown here as the pixel that is
            float cp[4]; for (int i = 0; i < 4; i++) cp[i] = in[0][0] * c.wvp[i * 4] + in[0][1] * c.wvp[i * 4 + 1] + in[0][2] * c.wvp[i * 4 + 2] + c.wvp[i * 4 + 3];
            p[0] = (cp[0] / cp[3] + 1) * 0.5f * c.surf[0]; p[1] = (1 - cp[1] / cp[3]) * 0.5f * c.surf[1]; p[2] = cp[2] / cp[3] / c.surf[2]; p[3] = cp[3];
            std::memcpy(out[9], in[9], sizeof(out[9]));
        }
        // kVsEpilogue: a pass ending half a pixel short of the far edges is pulled out to them, then pixels to clip
        float px = std::fabs(p[0] - (c.surf[0] - 0.5f)) < 1e-3f ? c.surf[0] : p[0], py = std::fabs(p[1] - (c.surf[1] - 0.5f)) < 1e-3f ? c.surf[1] : p[1];
        float nx = px * 2 / c.surf[0] - 1, ny = 1 - py * 2 / c.surf[1], nz = p[2] * c.surf[2];
        float hx = (nx + 1) * 0.5f * float(W), hy = (1 - ny) * 0.5f * float(H);
        const float* tc = out[9]; float uv[2] = {tc[0], tc[1]};
        if (sh.prog && tc[3] != 0) { uv[0] /= tc[3]; uv[1] /= tc[3]; }
        if (stages.hasDesc[0] && stages.info[0].rect) { uv[0] /= c.texsize[0][0]; uv[1] /= c.texsize[0][1]; }
        uv[0] += c.texsize[0][2]; uv[1] += c.texsize[0][3];
        LOGR("vk-draw:  vertex %u: oPos (%.4f, %.4f, %.4f, %.4f) -> clip (%.5f, %.5f, %.5f) -> host pixel (%.2f, %.2f) = guest pixel (%.3f, %.3f) | oD0 (%.4f, %.4f, %.4f, %.4f) | oT0 (%.4f, %.4f, %.4f, %.4f) -> uv (%.5f, %.5f) | oT1 (%.4f, %.4f, %.4f, %.4f)",
             vtx, double(p[0]), double(p[1]), double(p[2]), double(p[3]), double(nx), double(ny), double(nz), double(hx), double(hy),
             double(W ? hx * float(size.w) / float(W) : 0), double(H ? hy * float(size.h) / float(H) : 0),
             double(out[3][0]), double(out[3][1]), double(out[3][2]), double(out[3][3]),
             double(tc[0]), double(tc[1]), double(tc[2]), double(tc[3]), double(uv[0]), double(uv[1]),
             double(out[10][0]), double(out[10][1]), double(out[10][2]), double(out[10][3]));
    }
    std::sort(reads.begin(), reads.end()); reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
    for (int r : reads) LOGR("vk-draw:  c[%d] (D3D c%d) = (%.4f, %.4f, %.4f, %.4f)", r, r - 96, double(s.vsc[size_t(r)][0]), double(s.vsc[size_t(r)][1]), double(s.vsc[size_t(r)][2]), double(s.vsc[size_t(r)][3]));
}
uint32_t CoverageState(const State& s, const Target& target) {
    const uint32_t control = SimpleState(s, kMSmoothingControl);
    const bool alpha = (control & 0xF0) == 0x10;
    uint32_t flags = (control & 0xF00) == 0x100 ? kCoverageOpaque : 0;
    const bool square = s.raster_domain == RasterDomain::SquareOffset4;
    const uint32_t active = square ? 0xFFFF : 0x1111;
    const bool masked = ((control >> 16) & active) != active;
    if (!masked && !alpha) return flags;
    // The existing SquareOffset4 domain exposes the 2x2 backing grid. For the
    // presentation's MS/SS modes we do not yet have separate physical samples.
    if ((s.backbuffer_multisample & 0x3000) || s.super_x != 1 || s.super_y != 1 ||
        (square && ((target.gw | target.gh) & 1u))) {
        LOG_FIRST(4, "vulkan: sample masks and alpha coverage need a known guest sample layout");
        return flags;
    }
    if (masked) flags |= kCoverageMask;
    if (alpha) flags |= kCoverageAlpha;
    return square ? flags | kCoverageSquare : flags;
}
void VulkanBackend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (!FrameReady()) return;
    struct CountedDraw {
        VisibilityTimeline* timeline;
        ~CountedDraw() { if (timeline) timeline->Unavailable(); }
    } counted{count && SimpleState(s, kMCountEnable) ? &visibility_ : nullptr};
    VkPerfScope perfDraw{g_vkPerf.draw};
    g_vkPerf.draws++;
    if (cap_) CapStep(s.rt);
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    if (prim != 1 && DepthCopyDraw(s)) return;
    static const bool traceDetail = video_trace::RenderEnabled() && std::getenv("XBE_RENDER_DETAIL");
    uint64_t stamp = traceDetail ? video_trace::Now() : 0;
    auto stage = [&](size_t index) {
        if (!traceDetail) return;
        const auto now = video_trace::Now();
        drawStageNs_[index] += now - stamp;
        stamp = now;
    };
    auto restart = [&] { if (traceDetail) stamp = video_trace::Now(); };
    Assembled& a = asm_;
    if (!Assemble(s, prim, start, count, indices, a)) { g_vkPerf.skipped++; if (count) LOG_FIRST(16, "vulkan: draw skipped, nothing to assemble: rt %08X prim %u count %u", s.rt.data, prim, count); return; }
    stage(0);
    g_vkPerf.verts += a.vertex_count; g_vkPerf.raw += a.vertices.empty() ? 1 : 0;
    // Cur().used is only meaningful in the open segment.
    if (recording_ && Cur().used > kUploadSize - kUploadReserve && !Submit(true)) return;
    if (!BindTargets(s)) { g_vkPerf.skipped++; return; }
    restart();
    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog && !s.vs->hash) s.vs->hash = Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1;
    sh.wbuffer = boundDs_ && s.rs[kRsZEnable] == 2;
    sh.clampFarDepth = !sh.wbuffer && sh.prog && sh.point == PointShader::None && boundRt_ && boundDs_ &&
        g_shader_hooks && g_shader_hooks->ClampFarDepth(s);
    // The guest depth range remaps window Z without moving the projection's
    // near and far planes. Keep the existing mapped position and add the two
    // signed distances in the original homogeneous domain.
    sh.clipFixedDepth = shaderClipDistance_ && sh.fixed_transform &&
        (s.viewport.min_z != 0.0f || s.viewport.max_z != 1.0f);
    stage(1);
    DrawTextures stages; if (!BindStageTextures(s, stages)) { g_vkPerf.skipped++; return; }
    stage(2);
    float overlayParams[4]{};
    const Target& rasterTarget = *(boundRt_ ? boundRt_ : boundDs_);
    if (stages.scaledOverlay[0] && g_shader_hooks && rasterTarget.h) {
        const float aspect = float(rasterTarget.w) / float(rasterTarget.h);
        stages.info[0].flags |= g_shader_hooks->OverlayFlags(s, stages.desc[0], aspect, overlayParams)
                                & ~(kTexWide | 0xF0u);
    }
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.wbuffer = sh.wbuffer;
    pk.quad = sh.quad;
    if (sh.prog && !sh.quad && sh.point == PointShader::None && g_shader_hooks)
        sh.vertexEpilogue = g_shader_hooks->VertexEpilogue(s, pk);
    sh.vkey = VertexKeyOf(s, a, sh); EnsureVertexShader(s, a, sh);
    pk.smoothing = CoverageState(s, rasterTarget);
    if (s.rs[kRsDxt1NoiseEnable] && std::any_of(std::begin(stages.desc), std::end(stages.desc),
                                               [](const TextureDesc& d) { return d.format == 0x0C; }))
        LOG_FIRST(2, "vulkan: DXT1 noise requested, decode perturbation is unverified");
    if (sh.point != PointShader::None) pk.two_sided = 0;
    if (lastPixel_ && std::memcmp(&pk, &lastPixelKey_, sizeof(pk)) == 0) {
        sh.ps = lastPixel_;
        sh.ph = lastPixelHash_;
    } else {
        sh.pkey = Hash(&pk, sizeof(pk));
        EnsurePixelShader(pk, sh);
        lastPixelKey_ = pk;
        lastPixel_ = sh.ps;
        lastPixelHash_ = sh.ph;
    }
    if (!sh.vs || !sh.ps) { g_vkPerf.skipped++; g_vkPerf.nopipeline++; g_vkPerf.nopipeShader++; LOG_FIRST(16, "vulkan: draw skipped, no shader: rt %08X", s.rt.data); return; }
    PsoKey k; BuildPsoKey(s, a, sh.vh, sh.ph, boundRt_, boundDs_, logicOp_, k);
    const float constant = k.zbias / 16777215.f, slope = k.zslope;
    if (sh.wbuffer) { k.zbias = 0; k.zslope = 0; } // SV_Depth replaces raster depth.
    VkPipeline pso = EnsurePipeline(k, sh.vs, sh.ps); if (!pso) { g_vkPerf.skipped++; g_vkPerf.nopipeline++; g_vkPerf.nopipePso++; LOG_FIRST(16, "vulkan: draw skipped, no pipeline: rt %08X vs %llx ps %llx", s.rt.data, (unsigned long long)sh.vh, (unsigned long long)sh.ph); return; }
    stage(3);
    GuestExtent size = BoundExtent(boundRt_ ? s.rt : s.zs);
    // A title can map the guest screen into a centred viewport itself. Keep
    // vertex positions, fixed-function subviewports and scissor in the same
    // guest coordinate system. The physical attachment stays wide.
    if (s.draw_guest_screen && size.dx != 0.0f) {
        size.w = rasterTarget.gw;
        size.dx = 0.0f;
    }
    DrawConstants c{}; FillUvRect(s, prim, count, a, sh, stages, c); FillConstants(s, sh, stages, size, c);
    if (stages.scaledOverlay[0]) std::copy_n(overlayParams, 4, c.ext);
    if (sh.wbuffer) {
        c.wParams[0] = 1.f / s.zscale;
        if (sh.fixed_transform) {
            // Standard perspective projection, solve clip Z = clip W at the far plane.
            const auto& m = s.transforms[3];
            const double denom = double(m[10]) - m[11];
            if (denom != 0) {
                const double farW = m[11] * (double(m[15]) - m[14]) / denom + m[15];
                if (farW > 0 && std::isfinite(farW)) {
                    c.wParams[0] = float((s.viewport.max_z - s.viewport.min_z) / farW);
                    c.wParams[1] = s.viewport.min_z;
                }
            }
        }
        c.wParams[2] = constant;
        c.wParams[3] = slope;
        if (boundDs_ && k.zwrite && c.wParams[0] > 0) boundDs_->wscale = c.wParams[0];
    }
    if (pk.smoothing & (kCoverageMask | kCoverageAlpha)) {
        c.coverage[0] = (float(rasterTarget.gw) + 2 * rasterTarget.dx) / rasterTarget.w;
        c.coverage[1] = float(rasterTarget.gh) / rasterTarget.h;
        c.coverage[2] = rasterTarget.dx;
        c.coverage[3] = float(SimpleState(s, kMSmoothingControl) >> 16);
    }
    stage(4);
    static const bool debugDraw = std::getenv("XBE_VK_DEBUG_DRAW") != nullptr;
    static const bool auditDraw = std::getenv("XBE_VK_AUDIT_DIR") != nullptr;
    static const uint64_t logFrame = [] {
        const char* value = std::getenv("XBE_VK_LOG_FRAME");
        if (!value || !*value || *value == '-') return UINT64_MAX;
        char* end = nullptr;
        const uint64_t frame = std::strtoull(value, &end, 10);
        return *end ? UINT64_MAX : frame;
    }();
    if ((debugDraw && presents_ % 60 == 0) || (auditDraw && presents_ < 3) || presents_ == logFrame) {
        LogDraw(s, prim, count, a, sh, stages, c, size);
        LOGR("vk-audit: pipeline vs %llx ps %llx cull %u ccw %u mask %X blend %u src %X dst %X op %X depth %u/%u/%X",
            (unsigned long long)k.vs, (unsigned long long)k.ps, k.cull, k.ccw, k.wmask,
            k.blend, k.src, k.dst, k.op, k.zen, k.zwrite, k.zfunc);
        if (presents_ == logFrame && (stages.info[1].shadow || !s.rt.data) && sh.prog) {
            static std::unordered_set<uint64_t> loggedShadowVs;
            if (loggedShadowVs.insert(sh.vh).second) {
                std::string vhlsl = VertexProgramHlsl(s.vs->program, a.regs, a.decode, sh.point, sh.vertexEpilogue);
                LOGR("vk-shadow-vs %08X (%llx):\n%s", s.vs_handle, (unsigned long long)sh.vh, vhlsl.c_str());
            }
        }
        if (presents_ == logFrame && stages.info[1].shadow) {
            static std::unordered_set<uint64_t> loggedShadowPs;
            if (loggedShadowPs.insert(sh.ph).second) {
                std::string phlsl = PixelHlsl(pk);
                LOGR("vk-shadow-ps %llx:\n%s", (unsigned long long)sh.ph, phlsl.c_str());
            }
        }
    }
    restart();
    if (!EnsureSetRoom()) return;  // A segment restart must precede allocation of the constants.
    float horScale = 1.0f;
    const int row = app::kGame.hor_plus_vsc_row;
    if (row >= 0 && row <= 188 && size.dx != 0.0f && size.w > 0 && sh.prog && !sh.quad) {
        const auto& r0 = s.vsc[size_t(row)];
        const auto& r1 = s.vsc[size_t(row + 1)];
        const auto& r3 = s.vsc[size_t(row + 3)];
        auto dot3 = [](const auto& a, const auto& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        const float l0 = std::sqrt(dot3(r0, r0)), l1 = std::sqrt(dot3(r1, r1)), l3 = std::sqrt(dot3(r3, r3));
        if (l1 > 1.05f && std::fabs(l0 / l1 - 0.75f) < 0.05f && std::fabs(l3 - 1.0f) < 0.06f &&
            std::fabs(dot3(r0, r1)) < 0.05f * l0 * l1 && std::fabs(dot3(r1, r3)) < 0.05f * l1 * l3) {
            horScale = float(rasterTarget.gw) / float(size.w);
        }
    }

    EnsureRecording();
    if (uniforms_.generation != Cur().gen) {
        uniforms_.generation = Cur().gen;
        uniforms_.vertexAlloc = {};
        uniforms_.drawAlloc[0] = uniforms_.drawAlloc[1] = {};
    }

    // Uniform allocations are immutable until this recording segment is retired.
    auto& vc = uniforms_.vertexAlloc;
    const uint64_t revision = s.dirty.vertexRevision;
    if (!vc.cpu || horScale != uniforms_.horScale || revision != uniforms_.vertexRevision ||
        (!revision && std::memcmp(&uniforms_.vertex, &s.vsc, sizeof(s.vsc)) != 0)) {
        vc = UploadAlloc(sizeof(s.vsc), uniformAlignment_);
        if (!vc.cpu) { g_vkPerf.skipped++; return; }
        uniforms_.vertexRevision = revision;
        if (!revision) uniforms_.vertex = s.vsc;
        uniforms_.horScale = horScale;
        std::memcpy(vc.cpu, s.vsc.data(), sizeof(s.vsc));
        if (horScale != 1.0f) {
            auto* dst = reinterpret_cast<float*>(vc.cpu) + row * 4;
            for (int k = 0; k < 4; ++k) dst[k] = s.vsc[size_t(row)][size_t(k)] * horScale;
        }
    }
    auto matches = [&](unsigned slot) {
        return uniforms_.drawAlloc[slot].cpu &&
            std::memcmp(&uniforms_.draw[slot], &c, sizeof(c)) == 0;
    };
    auto& slot = uniforms_.current;
    if (!matches(slot)) {
        slot ^= 1;
        if (!matches(slot)) {
            auto& alloc = uniforms_.drawAlloc[slot];
            alloc = UploadAlloc(sizeof(c), uniformAlignment_);
            if (!alloc.cpu) { g_vkPerf.skipped++; return; }
            std::memcpy(&uniforms_.draw[slot], &c, sizeof(c));
            std::memcpy(alloc.cpu, &c, sizeof(c));
        }
    }
    const auto& dc = uniforms_.drawAlloc[slot];
    float bf[4]; ColorF(SimpleState(s, kMBlendColor), bf);
    std::array<VkSampler, 4> samplers;
    const bool wraps = std::any_of(s.tss.begin(), s.tss.end(), [](const auto& t) {
        return t[kTssAddressU] == 1 || t[kTssAddressV] == 1;
    });
    const bool clampCoords = wraps && !ProgramMovesTexcoords(s) && UnitTexcoordsOf(a);
    for (int i = 0; i < 4; i++) samplers[i] = StageSamplerFor(s, i, stages, clampCoords);
    VkDescriptorSet set = AllocDrawSet(vc.buffer, dc.buffer, stages, samplers);
    if (!set) { g_vkPerf.skipped++; g_vkPerf.nopipeline++; g_vkPerf.nopipeSet++; LOG_FIRST(16, "vulkan: draw skipped, no descriptor set: rt %08X present %llu", s.rt.data, (unsigned long long)presents_); return; }
    stage(5);
    const bool query = counted.timeline && (sh.point == PointShader::None || sh.pointState.supported) && PrepareVisibility(s);
    if (!BeginTargetPass(boundRt_, boundDs_)) { g_vkPerf.skipped++; return; }
    if (activeDrawPipeline_ != pso) {
        vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
        activeDrawPipeline_ = pso;
    }
    BindDrawSet(set, vc, dc);
    if (!drawStateSet_ || std::memcmp(activeBlend_.data(), bf, sizeof(bf)) != 0) {
        vkCmdSetBlendConstants(Cmd(), bf);
        std::copy_n(bf, 4, activeBlend_.begin());
    }
    SetViewportScissor(s, size, boundRt_ ? boundRt_->w : boundDs_->w, boundRt_ ? boundRt_->h : boundDs_->h);
    drawStateSet_ = true;
    if (query) {
        const uint32_t index = visibility_.AddQuery();
        vkCmdBeginQuery(Cmd(), Cur().visibilityPool, index, VK_QUERY_CONTROL_PRECISE_BIT);
        if (DrawGeometry(a)) counted.timeline = nullptr;
        vkCmdEndQuery(Cmd(), Cur().visibilityPool, index);
    } else {
        DrawGeometry(a);
    }
    if (boundRt_ && SimpleState(s, kMColorWriteEnable)) Written(*boundRt_);
    if (boundDs_ && (SimpleState(s, kMZWriteEnable) ||
        (s.rs[kRsStencilEnable] && SimpleState(s, kMStencilWriteMask)))) Written(*boundDs_);
    // Keep consecutive draws to the same attachments in one render pass.
    // Transfers, barriers, clears and submission close it before recording.
    stage(6);
    AuditDraw(s, pk, stages, c);
    if (cap_) std::fprintf(cap_, "%04u draw rt %08X ds %08X prim %u count %u vs %08X\n", capI_++, s.rt.data, boundDs_ ? s.zs.data : 0, prim, count, s.vs_handle);
}
// ---- Clear ----
struct ScaledRectI { int32_t x0, y0, x1, y1; };
ScaledRectI ScaledRectOf(const Target& t, int x0, int y0, int x1, int y1) {
    double gw = double(t.gw) + double(t.dx) * 2.0, sc = double(t.w) / gw;
    double fx0 = (double(x0) + double(t.dx)) * sc, fx1 = (double(x1) + double(t.dx)) * sc;
    const double sy = t.linearSS ? double(t.h) / t.gh : sc;
    double fy0 = double(y0) * sy, fy1 = double(y1) * sy;
    if (t.dx != 0) { if (x0 <= 0) fx0 = 0.0; if (x1 >= int(t.gw)) fx1 = double(t.w); }
    return {int32_t(std::clamp(fx0, 0.0, double(t.w))), int32_t(std::clamp(fy0, 0.0, double(t.h))),
            int32_t(std::clamp(fx1, 0.0, double(t.w))), int32_t(std::clamp(fy1, 0.0, double(t.h)))};
}
void VulkanBackend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    EndPass();
    if (!FrameReady()) return;
    VkPerfScope perfClear{g_vkPerf.clear}; g_vkPerf.clears++;
    static const uint64_t logFrame = [] {
        const char* value = std::getenv("XBE_VK_LOG_FRAME");
        if (!value || !*value || *value == '-') return UINT64_MAX;
        char* end = nullptr;
        const uint64_t frame = std::strtoull(value, &end, 10);
        return *end ? UINT64_MAX : frame;
    }();
    if (presents_ == logFrame)
        LOGR("vk-clear: rt %08X ds %08X flags %X count %u vp (%u,%u %ux%u) z %.3f stencil %u", s.rt.data, s.zs.data, flags, count, s.viewport.x, s.viewport.y, s.viewport.w, s.viewport.h, double(z), stencil);
    if (cap_) { CapStep(s.rt); std::fprintf(cap_, "%04u clear rt %08X ds %08X flags %X color %08X z %.3f\n", capI_++, s.rt.data, s.zs.data, flags, color, z); }
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    for (Target* t : {rt, ds}) {
        if (!t) continue;
        std::vector<ScaledRectI> rs;
        if (count && rects) for (uint32_t i = 0; i < count; i++) { int32_t r[4]; std::memcpy(r, rects + size_t(i) * sizeof(r), sizeof(r)); rs.push_back(ScaledRectOf(*t, r[0], r[1], r[2], r[3])); }
        else { const auto& v = s.viewport; rs.push_back(ScaledRectOf(*t, int(v.x), int(v.y), int(v.x + v.w), int(v.y + v.h))); }
        if (!PatchLinear(*t)) continue;
        if (!t->depth && LatchCpuWrite(*t)) UploadTarget(*t, s.rt);
        if (syncFailed_.load(std::memory_order_relaxed)) return;
        std::vector<VkClearRect> vrs;
        for (auto& r : rs) if (r.x1 > r.x0 && r.y1 > r.y0) { VkClearRect cr{}; cr.rect.offset = {r.x0, r.y0}; cr.rect.extent = {uint32_t(r.x1 - r.x0), uint32_t(r.y1 - r.y0)}; cr.baseArrayLayer = 0; cr.layerCount = 1; vrs.push_back(cr); }
        if (vrs.empty() || (t->depth && !(flags & kClearZ) && !HasStencil(t->res.format))) continue;
        const uint32_t mask = (flags & kClearTarget) >> 4;
        if (!t->depth && mask != 0xF) {
            VkPipeline pipe = EnsureBlitPipeline(t->res.format, false, false, false, mask);
            if (!pipe || !EnsureSetRoom()) continue;
            Alloc cb = UploadAlloc(256, uniformAlignment_);
            if (!cb.cpu) continue;
            float col[4]; ColorF(color, col);
            std::memcpy(cb.cpu, col, sizeof(col));
            const DrawTextures stages{};
            const std::array<VkSampler, 4> samplers{nullSampler_, nullSampler_, nullSampler_, nullSampler_};
            VkDescriptorSet set = AllocDrawSet(cb.buffer, cb.buffer, stages, samplers, sizeof(col));
            if (!set || !BeginTargetPass(t, nullptr)) continue;
            vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            BindDrawSet(set, cb, cb);
            const VkViewport vp{0, float(t->h), float(t->w), -float(t->h), 0, 1};
            vkCmdSetViewport(Cmd(), 0, 1, &vp);
            for (const auto& r : vrs) {
                vkCmdSetScissor(Cmd(), 0, 1, &r.rect);
                vkCmdDraw(Cmd(), 3, 1, 0, 0);
            }
            EndPass();
            Written(*t);
            video_trace::Event("gpu_write", presents_, t->data);
            continue;
        }
        if (!BeginTargetPass(t->depth ? nullptr : t, t->depth ? t : nullptr)) continue;
        if (!vrs.empty()) {
            VkClearAttachment a{};
            if (t->depth) {
                if (flags & kClearZ) a.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if ((flags & kClearStencil) && HasStencil(t->res.format)) a.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
                a.clearValue.depthStencil = {std::clamp(z, 0.0f, 1.0f), stencil & 0xFF};
                // A complete replacement of both aspects supersedes even a
                // newer guest write to a previously materialized address.
                if (CanPackDepth(*t) && a.aspectMask == DepthAspects(t->res.format) &&
                    vrs.size() == 1 && vrs[0].rect.extent.width == t->w && vrs[0].rect.extent.height == t->h)
                    t->epoch = DirtyEpoch(t->data, t->bytes);
            } else {
                float col[4]; ColorF(color, col);
                a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; std::memcpy(a.clearValue.color.float32, col, sizeof(col));
            }
            if (a.aspectMask) vkCmdClearAttachments(Cmd(), 1, &a, uint32_t(vrs.size()), vrs.data());
        }
        EndPass(); Written(*t); video_trace::Event("gpu_write", presents_, t->data);
    }
}
// ---- pixel images, blits, shrink, read-back ----
ImageRes VulkanBackend::CreatePixelImage(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h, Host host) {
    ImageRes tex = CreateImage(w, h, HostFormatVk(host), VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!tex.Valid()) return tex;
    Transition(tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    Alloc a = UploadAlloc(uint64_t(pitch) * h, 16);
    if (a.cpu) {
        std::memcpy(a.cpu, px.data(), std::min<uint64_t>(px.size(), uint64_t(pitch) * h));
        VkBufferImageCopy region{}; region.bufferOffset = a.off; region.bufferRowLength = pitch / (host == Host::R16Unorm ? 2u : 4u);
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; region.imageSubresource.layerCount = 1; region.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(Cmd(), a.buffer, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    Transition(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); return tex;
}
void VulkanBackend::UploadTarget(Target& t, const Surface& s) {
    EndPass();
    if (video_trace::Enabled()) video_trace::Event("target_upload_begin", presents_, t.data, t.epoch, MemSig(t.data, t.bytes));
    TextureDesc d; if (!Describe(s.header, d) || Format(d.format).depth) return;
    std::vector<uint8_t> px; uint32_t pitch;
    const bool y16 = Format(d.format).host == Host::R16Unorm;
    bool over = !y16 && t.readPitch && !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        pitch = t.gw * 4; px.assign(t.read.size(), 0);
        uint32_t guestPitch = t.readPitch; const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
        for (uint32_t y = 0; y < t.gh; y++) for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* cc = guest + size_t(y) * guestPitch + x * 4; size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(cc, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], cc, 4); std::memcpy(&px[i], cc, 3); px[i + 3] = 255;
        }
    } else DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    if (px.empty()) return;
    ImageRes tex = CreatePixelImage(px, pitch, d.width, d.height, y16 ? Host::R16Unorm : Host::BGRA8);
    if (!tex.Valid()) return;
    float uv[4] = {0, 0, 1, 1};
    if (t.dx != 0) {
        // Guest pixels are the console's width: they land in the widened
        // target's central columns, not stretched across the whole target.
        float sc = float(t.w) / (float(t.gw) + t.dx * 2);
        std::array<float, 4> vp{t.dx * sc, 0, float(t.gw) * sc, float(t.h)};
        if (!PrepareBlitSource(tex, false) || !BeginTargetPass(&t, nullptr)) { DeferDestroyImage(tex); return; }
        BlitToImage(kBgra, t.w, t.h, tex, uv, false, true, 1, 1.0f, over, &vp);
        EndPass(); t.drawn = true; boundRt_ = boundDs_ = nullptr;
    } else BlitInto(t, tex, uv, false, true, 1, 1.0f, over);
    DeferDestroyImage(tex);
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    t.epoch = DirtyEpoch(t.data, t.bytes); t.sig = MemSig(t.data, t.bytes);
    video_trace::Event("target_upload_end", presents_, t.data, t.epoch, t.sig);
}
bool VulkanBackend::PrepareBlitSource(ImageRes& src, bool gamma) {
    EndPass();
    // Layout transitions are image barriers: they MUST be recorded outside any render
    // pass. BlitToImage is called from inside the destination pass (its caller has
    // already begun it), so the source transition happens here, before that pass
    // begins. Recording it inside the pass is a validation error and, on RADV, leaves
    // the source in COLOR_ATTACHMENT_OPTIMAL while the shader reads it as
    // SHADER_READ_ONLY - the read then returns stale/DCC-garbage colours. The same
    // holds for the descriptor set BlitToImage allocates inside that pass: its room
    // is made here, where submitting a full segment is still possible.
    if (!EnsureSetRoom()) return false;
    Transition(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (gamma) Transition(lut_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}
void VulkanBackend::BlitToImage(VkFormat rtvFormat, uint32_t w, uint32_t h, ImageRes& src, const float uv[4], bool gamma, bool alpha, uint32_t taps, float mul, bool over, const std::array<float, 4>* viewportRect, bool swap, const float* colour) {
    // Caller has begun the destination render pass and called PrepareBlitSource.
    VkPipeline pipe = EnsureBlitPipeline(rtvFormat, over, false, swap, 0, false, colour != nullptr); if (!pipe) return;
    // The gamma branch is dynamic in this shader, so its descriptor must be
    // valid even for non-gamma blits (startup uses these before UploadLut).
    DrawTextures stages; stages.view[0] = src.SampleView(); stages.view[1] = gamma ? lut_.SampleView() : nullImage_.SampleView();
    std::array<VkSampler, 4> samplers{nullSampler_, nullSampler_, nullSampler_, nullSampler_};
    { VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; si.maxLod = VK_LOD_CLAMP_NONE; samplers[0] = GetSampler(si);
      si.magFilter = si.minFilter = VK_FILTER_NEAREST; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; samplers[1] = GetSampler(si); }
    Alloc cb = UploadAlloc(256, uniformAlignment_); if (!cb.cpu) return;
    float cc[20] = {uv[0], uv[1], uv[2], uv[3], gamma ? 1.0f : 0, alpha ? 1.0f : 0, float(taps), mul};
    if (colour) std::memcpy(cc + 8, colour, 12 * sizeof(float));
    const VkDeviceSize ccSize = colour ? sizeof(cc) : 8 * sizeof(float);
    std::memcpy(cb.cpu, cc, ccSize);
    VkDescriptorSet set = AllocDrawSet(cb.buffer, cb.buffer, stages, samplers, ccSize); if (!set) { LOG_FIRST(16, "vulkan: blit dropped, no descriptor set (rtv %d %ux%u present %llu)", int(rtvFormat), w, h, (unsigned long long)presents_); return; }
    vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    BindDrawSet(set, cb, cb);
    if (viewportRect) {
        VkViewport vp{(*viewportRect)[0], (*viewportRect)[1] + (*viewportRect)[3], (*viewportRect)[2], -(*viewportRect)[3], 0, 1};
        vkCmdSetViewport(Cmd(), 0, 1, &vp); VkRect2D sc{{0, 0}, {w, h}}; vkCmdSetScissor(Cmd(), 0, 1, &sc);
    } else { VkViewport vp{0, float(h), float(w), -float(h), 0, 1}; vkCmdSetViewport(Cmd(), 0, 1, &vp); VkRect2D sc{{0, 0}, {w, h}}; vkCmdSetScissor(Cmd(), 0, 1, &sc); }
    vkCmdDraw(Cmd(), 3, 1, 0, 0);
}
VkPipeline VulkanBackend::CreatePostProcessPipeline(const std::string& vertex, const char* vertexEntry,
                                                     const std::string& pixel, const char* pixelEntry, VkFormat rtv) {
    uint64_t hash;
    VkShaderModule vs = CompileModule(vertex, vertexEntry, false, hash);
    VkShaderModule ps = CompileModule(pixel, pixelEntry, true, hash);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vs && ps) {
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState cb{}; cb.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = 1; cbs.pAttachments = &cb;
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyns{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dyns.dynamicStateCount = 2; dyns.pDynamicStates = dyn;
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = vertexEntry;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = ps; stages[1].pName = pixelEntry;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 2; ci.pStages = stages; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp; ci.pRasterizationState = &rs; ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &dss; ci.pColorBlendState = &cbs; ci.pDynamicState = &dyns;
        ci.layout = pipelineLayout_;
        ci.renderPass = RenderPassFor(rtv, VK_FORMAT_UNDEFINED, true, false);
        const VkResult result = vkCreateGraphicsPipelines(device_, pipelineCache_, 1, &ci, nullptr, &pipe);
        if (result != VK_SUCCESS) LOG_FIRST(4, "vulkan: post-process pipeline %s failed (%d)", pixelEntry, int(result));
    }
    if (pipe) {
        ++g_vkPerf.psos;
        pipelineCacheDirty_ = true;
    }
    return pipe;
}

VkPipeline VulkanBackend::EnsureSmaaPipeline(int pass, VkFormat rtv) {
    auto& pipeline = smaaPipelines_[pass];
    if (!pipeline)
        pipeline = CreatePostProcessPipeline(SmaaShaderSource(false), kSmaaVertexEntries[pass],
                                             SmaaShaderSource(true), kSmaaPixelEntries[pass], rtv);
    return pipeline;
}

bool VulkanBackend::EnsureSmaaResources(uint32_t w, uint32_t h) {
    auto uploadLut = [&](ImageRes& img, uint32_t lw, uint32_t lh, VkFormat fmt, const void* bytes, size_t size) -> bool {
        if (img.Valid()) return true;
        auto pending = CreateImage(lw, lh, fmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT);
        if (!pending.Valid()) return false;
        Alloc a = UploadAlloc(size, 16);
        if (!a.cpu) {
            DestroyImage(pending);
            return false;
        }
        std::memcpy(a.cpu, bytes, size);
        Transition(pending, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy region{};
        region.bufferOffset = a.off;
        region.bufferRowLength = lw;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {lw, lh, 1};
        vkCmdCopyBufferToImage(Cmd(), a.buffer, pending.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        Transition(pending, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        img = pending;
        return true;
    };
    if (!uploadLut(smaaAreaTex_, AREATEX_WIDTH, AREATEX_HEIGHT, VK_FORMAT_R8G8_UNORM, areaTexBytes, AREATEX_SIZE)) return false;
    if (!uploadLut(smaaSearchTex_, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, VK_FORMAT_R8_UNORM, searchTexBytes, SEARCHTEX_SIZE)) return false;

    if (!smaaEdges_.Valid() || !smaaBlend_.Valid() || smaaEdges_.w != w || smaaEdges_.h != h) {
        DeferDestroyImage(smaaEdges_); smaaEdges_ = {};
        DeferDestroyImage(smaaBlend_); smaaBlend_ = {};
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        auto edges = CreateImage(w, h, kBgra, usage, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!edges.Valid()) return false;
        auto blend = CreateImage(w, h, kBgra, usage, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!blend.Valid()) {
            DestroyImage(edges);
            return false;
        }
        smaaEdges_ = edges;
        smaaBlend_ = blend;
    }
    return true;
}

void VulkanBackend::RunSmaa(Target& target) {
    if (!EnsureSmaaResources(target.w, target.h)) return;
    for (int p = 0; p < 3; ++p) if (!EnsureSmaaPipeline(p, kBgra)) return;

    auto source = Feedback(target);
    if (!source.Valid()) return;

    EnsureRecording();
    const VkClearColorValue zero{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    Transition(smaaEdges_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(Cmd(), smaaEdges_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    Transition(smaaBlend_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(Cmd(), smaaBlend_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);

    const float rtMetrics[4] = {1.0f / float(target.w), 1.0f / float(target.h), float(target.w), float(target.h)};
    // All three passes share one upload. Reserve the descriptor slots before
    // allocating it so no pool reset can retire that upload between passes.
    if (!EnsureSetRoom(3)) return;
    Alloc cb = UploadAlloc(sizeof(rtMetrics), uniformAlignment_);
    if (!cb.cpu) return;
    std::memcpy(cb.cpu, rtMetrics, sizeof(rtMetrics));

    std::array<VkSampler, 4> samplers{nullSampler_, nullSampler_, nullSampler_, nullSampler_};
    {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = VK_LOD_CLAMP_NONE;
        samplers[0] = GetSampler(si);
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        samplers[1] = GetSampler(si);
    }

    auto runPass = [&](int pass, Target& dst, const DrawTextures& stages) {
        VkDescriptorSet set = AllocDrawSet(cb.buffer, cb.buffer, stages, samplers, sizeof(rtMetrics));
        if (!set || !BeginTargetPass(&dst, nullptr)) return false;
        vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, smaaPipelines_[pass]);
        BindDrawSet(set, cb, cb);
        VkViewport vp{0, float(dst.h), float(dst.w), -float(dst.h), 0, 1};
        vkCmdSetViewport(Cmd(), 0, 1, &vp);
        VkRect2D sc{{0, 0}, {dst.w, dst.h}};
        vkCmdSetScissor(Cmd(), 0, 1, &sc);
        vkCmdDraw(Cmd(), 3, 1, 0, 0);
        EndPass();
        return true;
    };

    Target edgesTarget; edgesTarget.res = smaaEdges_; edgesTarget.w = smaaEdges_.w; edgesTarget.h = smaaEdges_.h;
    Target blendTarget; blendTarget.res = smaaBlend_; blendTarget.w = smaaBlend_.w; blendTarget.h = smaaBlend_.h;

    Transition(source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    DrawTextures edgeStages;
    edgeStages.view[0] = source.SampleView();
    const bool edgesDrawn = runPass(0, edgesTarget, edgeStages);
    smaaEdges_ = edgesTarget.res;
    if (!edgesDrawn) return;

    Transition(smaaEdges_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    DrawTextures blendStages;
    blendStages.view[0] = smaaEdges_.SampleView();
    blendStages.view[1] = smaaAreaTex_.SampleView();
    blendStages.view[2] = smaaSearchTex_.SampleView();
    const bool blendDrawn = runPass(1, blendTarget, blendStages);
    smaaBlend_ = blendTarget.res;
    if (!blendDrawn) return;

    Transition(smaaBlend_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    { DrawTextures st; st.view[0] = source.SampleView(); st.view[1] = smaaBlend_.SampleView(); runPass(2, target, st); }

    boundRt_ = boundDs_ = nullptr;
}

void VulkanBackend::RunCas(Target& target, float sharpness) {
    if (!casPipeline_)
        casPipeline_ = CreatePostProcessPipeline(kCasVertexSource, kCasVertexEntry,
                                                 CasPixelSource(), kCasPixelEntry, target.res.format);
    if (!casPipeline_) return;
    // Sample a snapshot so CAS never reads its own color attachment.
    auto source = Feedback(target);
    if (!source.Valid()) return;
    if (!PrepareBlitSource(source, false)) return;  // Reserve the descriptor before allocating constants.

    struct CasConsts {
        uint32_t const0[4];
        uint32_t const1[4];
        int32_t bounds[4];
    } cc{};
    CasSetup(cc.const0, cc.const1, sharpness,
             float(target.w), float(target.h),
             float(target.w), float(target.h));
    cc.bounds[0] = int32_t(target.w) - 1;
    cc.bounds[1] = int32_t(target.h) - 1;

    Alloc cb = UploadAlloc(sizeof(cc), uniformAlignment_);
    if (!cb.cpu) return;
    std::memcpy(cb.cpu, &cc, sizeof(cc));

    DrawTextures stages;
    stages.view[0] = source.SampleView();
    std::array<VkSampler, 4> samplers{nullSampler_, nullSampler_, nullSampler_, nullSampler_};
    VkDescriptorSet set = AllocDrawSet(cb.buffer, cb.buffer, stages, samplers, sizeof(cc));
    if (!set || !BeginTargetPass(&target, nullptr)) return;
    vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, casPipeline_);
    BindDrawSet(set, cb, cb);
    VkViewport vp{0, float(target.h), float(target.w), -float(target.h), 0, 1};
    vkCmdSetViewport(Cmd(), 0, 1, &vp);
    VkRect2D sc{{0, 0}, {target.w, target.h}};
    vkCmdSetScissor(Cmd(), 0, 1, &sc);
    vkCmdDraw(Cmd(), 3, 1, 0, 0);
    EndPass();
}

void VulkanBackend::Sharpen(const Surface& scene, uint32_t percent, bool smaa) {
    EndPass();
    if ((!percent && !smaa) || !FrameReady()) return;
    auto* target = FindTarget(scene, false);
    if (!target || !target->drawn || target->depth) return;

    if (smaa) RunSmaa(*target);
    if (percent && !syncFailed_.load(std::memory_order_relaxed)) RunCas(*target, std::min(percent, 100u) / 100.0f);
    boundRt_ = boundDs_ = nullptr;
}

void VulkanBackend::BlitInto(Target& dst, ImageRes& src, const float uv[4], bool gamma, bool alpha, uint32_t taps, float mul, bool over) {
    EndPass();
    if (!PrepareBlitSource(src, gamma) || !BeginTargetPass(&dst, nullptr)) return;
    BlitToImage(kBgra, dst.w, dst.h, src, uv, gamma, alpha, taps, mul, over, nullptr);
    EndPass(); Written(dst); boundRt_ = boundDs_ = nullptr;
}
ImageRes VulkanBackend::ShrinkImage(ImageRes& src, uint32_t w, uint32_t h, uint32_t taps, float mul, ImageRes* reuse) {
    ImageRes down;
    if (reuse && reuse->Valid() && reuse->w == w && reuse->h == h) down = *reuse;
    else { down = CreateImage(w, h, kBgra, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT); if (!down.Valid()) return down; }
    Target tmp; tmp.res = down; tmp.w = down.w; tmp.h = down.h; tmp.gw = w; tmp.gh = h;
    float uv[4] = {0, 0, 1, 1}; BlitInto(tmp, src, uv, false, true, taps, mul, false);
    down = tmp.res; if (reuse) *reuse = down; return down;
}
bool VulkanBackend::ReadBackImage(ImageRes& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    EndPass();
    if (syncFailed_.load(std::memory_order_relaxed)) return false;
    Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; ci.size = uint64_t(w) * h * 4; ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    // D6: every step is checked; a failure returns false with nothing mapped, instead
    // of memcpy'ing from a null map of memory bound through a guessed type 0.
    if (vkCreateBuffer(device_, &ci, nullptr, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(device_, buf, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = mr.size;
    bool coherent = true;
    ai.memoryTypeIndex = FindHostMemory(mr.memoryTypeBits, coherent);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device_, &ai, nullptr, &mem) != VK_SUCCESS) { vkDestroyBuffer(device_, buf, nullptr); return false; }
    if (vkBindBufferMemory(device_, buf, mem, 0) != VK_SUCCESS) { vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); return false; }
    VkBufferImageCopy region{}; region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; region.imageSubresource.layerCount = 1; region.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
    if (!Submit(true)) {
        if (Cur().fencePending) {
            Cur().garbage.push_back([this, buf, mem] { vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); });
        } else {
            vkDestroyBuffer(device_, buf, nullptr);
            vkFreeMemory(device_, mem, nullptr);
        }
        return false;
    }
    void* p = nullptr;
    if (vkMapMemory(device_, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) { vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); return false; }
    if (!coherent) {  // D6: HOST_VISIBLE-only memory needs an invalidate before the CPU read
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = mem; range.offset = 0; range.size = VK_WHOLE_SIZE;
        if (vkInvalidateMappedMemoryRanges(device_, 1, &range) != VK_SUCCESS) { vkUnmapMemory(device_, mem); vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); return false; }
    }
    out.resize(size_t(w) * h * 4); std::memcpy(out.data(), p, out.size());
    vkUnmapMemory(device_, mem); vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); return true;
}
void VulkanBackend::ReleaseReadBackImage(ImageRes& image) {
    if (syncFailed_.load(std::memory_order_relaxed)) DeferDestroyImage(image);
    else DestroyImage(image);
}
// Opt-in diagnostics: separate transfer/readback correctness from guest rendering.
void VulkanBackend::AuditTransfers() {
    ImageRes image = CreateImage(8, 8, kBgra, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!image.Valid()) { LOGR("vk-audit: transfer probe image allocation failed"); return; }
    Transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkClearColorValue clear{{17.f/255, 34.f/255, 51.f/255, 1}};
    vkCmdClearColorImage(Cmd(), image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    std::vector<uint8_t> bytes;
    bool ok = ReadBackImage(image, 8, 8, bytes);
    for (size_t i = 0; ok && i < bytes.size(); i += 4)
        ok = bytes[i] == 51 && bytes[i+1] == 34 && bytes[i+2] == 17 && bytes[i+3] == 255;
    LOGR("vk-audit: clear/copy/readback %s, first BGRA %02X %02X %02X %02X", ok ? "PASS" : "FAIL",
        bytes.size() >= 4 ? bytes[0] : 0, bytes.size() >= 4 ? bytes[1] : 0,
        bytes.size() >= 4 ? bytes[2] : 0, bytes.size() >= 4 ? bytes[3] : 0);
    ReleaseReadBackImage(image);
}
void VulkanBackend::AuditDraw(const State& s, const PixelKey& pk, const DrawTextures& stages, const DrawConstants& c) {
    const char* path = std::getenv("XBE_VK_AUDIT_DIR");
    static unsigned sequence = 0;
    if (!path || sequence >= 9) return;
    unsigned step = sequence++;
    std::filesystem::path dir(path); std::filesystem::create_directories(dir);
    auto write = [&](const std::string& name, const void* data, size_t size) {
        std::ofstream f(dir / (std::to_string(step) + "_" + name), std::ios::binary);
        f.write(static_cast<const char*>(data), size);
    };
    std::string hlsl = PixelHlsl(pk); write("pixel.hlsl", hlsl.data(), hlsl.size());
    write("pixel-key.bin", &pk, sizeof(pk)); write("draw-constants.bin", &c, sizeof(c));
    write("render-state.bin", s.rs.data(), sizeof(s.rs)); write("texture-states.bin", s.tss.data(), sizeof(s.tss));
    if (s.ps) write("pixel-definition.bin", s.ps->def, sizeof(s.ps->def));
    if (s.vs) write("vertex-program.bin", s.vs->program.data(), s.vs->program.size() * 4);
    std::ofstream meta(dir / (std::to_string(step) + "_state.txt"));
    meta << "present " << presents_ << " rt " << std::hex << s.rt.data << std::dec << "\n";
    auto dump = [&](ImageRes& image, const std::string& name) {
        if (image.format != kBgra) return;
        const auto old = image.layout;
        std::vector<uint8_t> bytes;
        if (ReadBackImage(image, image.w, image.h, bytes)) {
            write(name + ".bgra", bytes.data(), bytes.size());
            meta << name << " " << image.w << " " << image.h << "\n";
        }
        if (!syncFailed_.load(std::memory_order_relaxed)) Transition(image, old);
    };
    // Capture the destination and the precise stage-0 image view, including a
    // feedback copy when it is what the draw actually sampled.
    if (boundRt_) dump(boundRt_->res, "target");
    if (stages.hasDesc[0]) {
        const auto& d = stages.desc[0];
        meta << "texture0 header " << std::hex << s.textures[0] << " data " << d.data << " format " << d.format
             << std::dec << " size " << d.width << "x" << d.height << " pitch " << d.pitch << " target " << stages.rt[0] << "\n";
        if (!stages.rt[0]) {
            uint32_t pitch = 0; std::vector<uint8_t> decoded;
            const StagePalette palette = ReadStagePalette(s, 0, d);
            uint32_t colours[256]{};
            if (palette.entries) std::memcpy(colours, palette.Data(), palette.Bytes());
            DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)),
                        palette.va ? colours : nullptr, decoded, pitch);
            write("texture0-decoded.bin", decoded.data(), decoded.size());
            meta << "decoded-pitch " << pitch << "\n";
        }
    }
    for (auto& [key, t] : targets_) {
        if (t.res.SampleView() == stages.view[0]) dump(t.res, "stage0-target");
        if (t.fb.Valid() && t.fb.SampleView() == stages.view[0]) dump(t.fb, "stage0-feedback");
    }
    for (auto& [key, t] : textures_)
        if (t.res.SampleView() == stages.view[0]) dump(t.res, "stage0-upload");
    LOGR("vk-audit: draw %u captured", step);
}
ImageRes* VulkanBackend::ResolveLinear(Target& t) {
    if (!t.linearSS) return &t.res;
    if (!t.resolved.Valid()) {
        const uint32_t w = t.w / ((t.linearSS >> 4) & 15u), h = t.h / (t.linearSS & 15u);
        t.resolved = CreateImage(w, h, kBgra, VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!t.resolved.Valid()) return nullptr;
    }
    if (t.resolveDirty) {
        Transition(t.res, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(t.resolved, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(t.w), int32_t(t.h), 1};
        blit.dstOffsets[1] = {int32_t(t.resolved.w), int32_t(t.resolved.h), 1};
        vkCmdBlitImage(Cmd(), t.res.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.resolved.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        t.resolveDirty = false;
    }
    return &t.resolved;
}

ImageRes VulkanBackend::PrepareCopySource(Target& t, ImageRes* reuseDown) {
    ImageRes* source = ResolveLinear(t);
    if (!source) return {};
    if (t.dx != 0) {
        // A widened frame target holds more world at the sides; guest memory is
        // still the console's width, so a read-back (Sync, captures) delivers the
        // central guest columns, never the squeezed widened picture.
        ImageRes down;
        if (reuseDown && reuseDown->Valid() && reuseDown->w == t.gw && reuseDown->h == t.gh) down = *reuseDown;
        else {
            down = CreateImage(t.gw, t.gh, kBgra, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            if (!down.Valid()) return down;
        }
        Target tmp; tmp.res = down; tmp.w = down.w; tmp.h = down.h; tmp.gw = t.gw; tmp.gh = t.gh;
        float wide = float(t.gw) + t.dx * 2;
        float uv[4] = {t.dx / wide, 0, float(t.gw) / wide, 1};
        BlitInto(tmp, *source, uv, false, true, 1, 1.0f, false);
        down = tmp.res; if (reuseDown) *reuseDown = down; return down;
    }
    if (source->w != t.gw || source->h != t.gh) return ShrinkImage(*source, t.gw, t.gh, 1, 1.0f, reuseDown);
    return *source;
}
// ---- Copy ----
struct GuestRectI { int32_t left, top, right, bottom; };
GuestRectI ReadGuestRect(uint32_t rects, uint32_t i) { uint32_t r = rects + i * 16; return {int32_t(kernel::R32(r)), int32_t(kernel::R32(r + 4)), int32_t(kernel::R32(r + 8)), int32_t(kernel::R32(r + 12))}; }
struct GuestPointI { int32_t x, y; };
GuestPointI ReadGuestPoint(uint32_t points, uint32_t i) { uint32_t p = points + i * 8; return {int32_t(kernel::R32(p)), int32_t(kernel::R32(p + 4))}; }
void VulkanBackend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t srcRects, uint32_t dstPoints) {
    EndPass();
    if (!FrameReady()) return;
    VkPerfScope perfCopy{g_vkPerf.copy}; g_vkPerf.copies++;
    Target* srcT = FindTarget(src, false);
    if (!srcT || !srcT->drawn) {
        if (!CopySurfaceMemory(src, dst, count, srcRects, dstPoints)) LOG_FIRST(8, "vulkan: CopyRects %08X to %08X skipped", src.data, dst.data);
        else if (Target* dstT = FindTarget(dst, false)) UploadTarget(*dstT, dst);
        return;
    }
    Target* dstT = EnsureTarget(dst, false);
    if (!dstT || srcT == dstT || !PatchLinear(*srcT) || !PatchLinear(*dstT)) return;
    // pixels the CPU wrote before this copy go in first, a later upload would paint over the copy
    if (!dstT->depth && LatchCpuWrite(*dstT)) UploadTarget(*dstT, dst);
    ImageRes* source = srcT->linearSS && srcT->linearSS != dstT->linearSS ? ResolveLinear(*srcT) : &srcT->res;
    if (!source) return;
    if (cap_) std::fprintf(cap_, "%04u copy %08X to %08X\n", capI_++, src.data, dst.data);
    bool listed = count && srcRects; uint32_t n = listed ? count : 1;
    const float srcWide = float(srcT->gw) + srcT->dx * 2;
    const float dstWide = float(dstT->gw) + dstT->dx * 2;
    const float sx = source->w / srcWide, sy = float(source->h) / srcT->gh;
    const float dx = dstT->w / dstWide, dy = float(dstT->h) / dstT->gh;
    bool copied = false;
    for (uint32_t i = 0; i < n; ++i) {
        const GuestRectI r = listed ? ReadGuestRect(srcRects, i) :
            GuestRectI{0, 0, int32_t(srcT->gw), int32_t(srcT->gh)};
        const GuestPointI p = listed && dstPoints ? ReadGuestPoint(dstPoints, i) : GuestPointI{r.left, r.top};
        const int64_t left = std::max({int64_t(0), -int64_t(r.left), -int64_t(p.x)});
        const int64_t top = std::max({int64_t(0), -int64_t(r.top), -int64_t(p.y)});
        const int64_t right = std::min({int64_t(r.right) - r.left, int64_t(srcT->gw) - r.left, int64_t(dstT->gw) - p.x});
        const int64_t bottom = std::min({int64_t(r.bottom) - r.top, int64_t(srcT->gh) - r.top, int64_t(dstT->gh) - p.y});
        if (right <= left || bottom <= top) continue;
        const float width = float(right - left), height = float(bottom - top);
        const float x0 = float(r.left + left) + srcT->dx, y0 = float(r.top + top);
        const float x1 = float(p.x + left) + dstT->dx, y1 = float(p.y + top);
        auto pixel = [](float x, float scale) { return int32_t(std::lround(x * scale)); };
        VkOffset3D ss{pixel(x0, sx), pixel(y0, sy), 0};
        VkOffset3D dd{pixel(x1, dx), pixel(y1, dy), 0};
        int32_t sw = pixel(x0 + width, sx) - ss.x, sh = pixel(y0 + height, sy) - ss.y;
        int32_t dw = pixel(x1 + width, dx) - dd.x, dh = pixel(y1 + height, dy) - dd.y;
        // A whole-surface copy between identical targets also carries the Hor+ margins.
        if (!listed && srcT->gw == dstT->gw && srcT->gh == dstT->gh &&
            source->w == dstT->w && source->h == dstT->h) {
            ss = dd = {};
            sw = dw = int32_t(source->w);
            sh = dh = int32_t(source->h);
        }
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) continue;
        if (sw == dw && sh == dh) {
            Transition(*source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            Transition(dstT->res, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy region{};
            region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffset = ss; region.dstOffset = dd;
            region.extent = {uint32_t(sw), uint32_t(sh), 1};
            vkCmdCopyImage(Cmd(), source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dstT->res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        } else {
            const float uv[4] = {x0 / srcWide, y0 / srcT->gh, width / srcWide, height / srcT->gh};
            const std::array<float, 4> vp{float(dd.x), float(dd.y), float(dw), float(dh)};
            if (!PrepareBlitSource(*source, false) || !BeginTargetPass(dstT, nullptr)) return;
            const float shrink = std::max({sx / dx, sy / dy, 1.0f});
            BlitToImage(kBgra, dstT->w, dstT->h, *source, uv, false, true,
                        uint32_t(std::ceil(shrink - 1e-3f)), 1.0f, false, &vp);
            EndPass();
        }
        copied = true;
    }
    if (copied) {
        dstT->resolveDirty = true;
        Written(*dstT);
        video_trace::Event("gpu_write", presents_, dstT->data);
        boundRt_ = boundDs_ = nullptr;
    }
}
bool VulkanBackend::DepthCopyDraw(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube || d.depth != 1) return false;
    uint32_t gw, gh; SurfaceSize(s.rt, gw, gh);
    const auto dstKey = SizedTargetKey(TextureAddress(s.rt.data), true, gw, gh);
    const auto srcKey = SizedTargetKey(d.data, true, d.width, d.height);
    // This compatibility draw aliases color as depth. An ambiguous layout
    // needs a byte-level reinterpretation rather than an arbitrary image.
    if (targets_.count(srcKey) != 1) return false;
    auto si = targets_.find(srcKey);
    if (si == targets_.end()) return false;
    Target& src = si->second;
    // titles shrink a shadow map this way for their light shafts: kept as depth and drawn as colour
    const bool plain = !SimpleState(s, kMBlendEnable) && !SimpleState(s, kMAlphaTestEnable) && !s.rs[kRsZEnable];
    const bool shrunk = plain && (gw != guestW_ || gh != guestH_);
    Target* made = shrunk ? EnsureTarget(s.rt, true) : (targets_.count(dstKey) == 1 ? FindTarget(s.rt, true) : nullptr);
    if (!made || made == &src) return false;
    Target& dst = *made;
    VkPipeline pipe = EnsureBlitPipeline(dst.res.format, false, true); if (!pipe) return false;
    if (!EnsureSetRoom()) return true;  // Outside the pass and before the set's constants.
    Transition(src.res, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    DrawTextures stages; stages.view[0] = src.res.SampleView();
    std::array<VkSampler, 4> samplers{nullSampler_, nullSampler_, nullSampler_, nullSampler_};
    Alloc cb = UploadAlloc(256, uniformAlignment_);
    VkDescriptorSet set = cb.cpu ? AllocDrawSet(cb.buffer, cb.buffer, stages, samplers, 256) : VK_NULL_HANDLE;
    if (!set) { g_vkPerf.skipped++; LOG_FIRST(16, "vulkan: depth copy skipped, no descriptor set: rt %08X present %llu", s.rt.data, (unsigned long long)presents_); return true; }
    if (!BeginTargetPass(nullptr, &dst)) { g_vkPerf.skipped++; return true; }
    vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    BindDrawSet(set, cb, cb);
    VkViewport vp{0, float(dst.h), float(dst.w), -float(dst.h), 0, 1}; vkCmdSetViewport(Cmd(), 0, 1, &vp);
    VkRect2D sc{{0, 0}, {dst.w, dst.h}}; vkCmdSetScissor(Cmd(), 0, 1, &sc);
    vkCmdDraw(Cmd(), 3, 1, 0, 0); EndPass();
    Written(dst); boundRt_ = boundDs_ = nullptr; return !shrunk;
}
// ---- Present ----
void VulkanBackend::UploadGammaRamp() {
    rampDirty_ = false;
    Alloc a = UploadAlloc(256 * 4, 16); if (!a.cpu) return;
    bool identity = true;
    for (int i = 0; i < 256; i++) { uint8_t* p = a.cpu + i * 4; p[0] = ramp_[512 + i]; p[1] = ramp_[256 + i]; p[2] = ramp_[i]; p[3] = 255; identity &= ramp_[i] == i && ramp_[256 + i] == i && ramp_[512 + i] == i; }
    gamma_ = !identity;
    Transition(lut_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{}; region.bufferOffset = a.off; region.bufferRowLength = 256;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; region.imageSubresource.layerCount = 1; region.imageExtent = {256, 1, 1};
    vkCmdCopyBufferToImage(Cmd(), a.buffer, lut_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    Transition(lut_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}
// The aspect an unwidened title picture is shown at.
//
// "auto" is the output's own aspect, not 4:3. The title is already projecting
// widescreen whenever the host answers ExQueryNonVolatileSetting index 8 with
// the widescreen bit (kernel/xboxkrnl.cpp, VideoFlags() when app::Widescreen()),
// which is any output 3:2 or wider - so a 640x448 buffer on a 16:9 window holds
// a 16:9 picture and presenting it at 4:3 was pillarboxing a picture that
// already filled the frame. app::TargetAspect() is the same signal the widescreen
// flag is derived from, so present and projection read one source and cannot
// drift: 16:9 on a 1920x1080 window, the display's aspect on an ultrawide, 4:3
// on an output narrower than 3:2, where the title projects 4:3 too.
//
// An explicit aspect_ratio still wins, so 4:3 remains available for anyone who
// wants the pillarboxed console shape.
//
// auto presents the aspect the guest is ACTUALLY projecting, which is not the
// same as the window's shape whenever host widening is off. The title projects
// 16:9 on any output 3:2 or wider (the widescreen bit the host answers), and
// only the Hor+ path makes it project wider than that. Presenting a 16:9-
// projected frame at a 21:9 window would stretch it 1.34x - the artifact the
// Hor+ gate exists to avoid - so with widening off a wider display gets 16:9
// pillarboxed, and once widening is on it gets the widened aspect and fills.
float PresentSrcAspect() { return app::PresentationAspect(); }
void VulkanBackend::BlitFrame(Target& t, ImageRes& source, uint32_t w, uint32_t h) {
    // Fit the picture inside the window at its own aspect, centred: black
    // bars wherever the window is a different shape, never a crop and never
    // a stretch to the window's aspect. A widened frame target (dx != 0) is
    // presented whole at its own widened aspect; anything else at the chosen
    // aspect the title authored (PresentSrcAspect).
    float srcAspect = t.dx != 0 ? (float(t.gw) + t.dx * 2) / float(t.gh) : PresentSrcAspect(); float fw = float(w), fh = float(h);
    float vh = std::min(fh, fw / srcAspect), vw = vh * srcAspect;
    float v0 = 0, dv = 1;
    if (app::kGame.picture_height && guestH_) { v0 = float(app::kGame.picture_top) / float(guestH_); dv = float(app::kGame.picture_height) / float(guestH_); }
    float uv[4] = {0, v0, 1, dv};
    std::array<float, 4> vp{(fw - vw) / 2, (fh - vh) / 2, vw, vh};
    float cm[9]{}, rows[12]{};
    bool hasColour = app::kGame.frame_colour
        ? app::kGame.frame_colour(cm)
        : ColourBlindMatrix(app::Get().colour_blind, cm);
    if (hasColour) PackColourRows(cm, rows);
    BlitToImage(swapFormat_, w, h, source, uv, gamma_, false, 1, 1.0f, false, &vp, true, hasColour ? rows : nullptr);
}
void VulkanBackend::RenderUi(VkCommandBuffer cmd, std::span<const app::ButtonPrompt> prompts) {
#ifdef XBE_VK_IMGUI
    if (!ImGui::GetCurrentContext()) return;
    if (!ImGui::GetIO().BackendRendererUserData) return;  // ImGui_ImplVulkan_Init has not run yet
    ImGui_ImplVulkan_NewFrame();
#ifdef XBE_VK_IMGUI_SDL3
    ImGui_ImplSDL3_NewFrame();
#endif
    ImGui::NewFrame();
    if (app::kGame.draw_button_prompts) app::kGame.draw_button_prompts(prompts);
    if (app::kGame.ui) app::kGame.ui(fps_);
    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);
#else
    (void)cmd;
#endif
}
void VulkanBackend::LogPerf() {
    perfFrames_++;
    double el = VkPerfMs(perfT_);
    if (el < 1000.0) return;
    VkPerf& p = g_vkPerf;
    double n = double(perfFrames_);
    double host = p.draw + p.present + p.clear + p.copy;
    LOGR("perf: %.1f fps %.2f ms/frame | host %.2f (draw %.2f clear %.2f copy %.2f present %.2f) other %.2f",
         n * 1000.0 / el, el / n, host / n, p.draw / n, p.clear / n, p.copy / n, p.present / n, (el - host) / n);
    LOGR("perf: title thread per frame: recording %.2f ms, waiting %.2f ms (%.1f waits: read-back %.2f "
         "resource %.2f fence %.2f flush %.2f copy %.2f, next frame %.2f) | in XDK draws %.2f (of it sendstate %.2f) | read-backs waited for: %.1f lock, "
         "%.1f NOOVERWRITE",
         g_perf_capture_ns.exchange(0) / n / 1e6, g_perf_wait_ns.exchange(0) / n / 1e6,
         g_perf_waits.exchange(0) / n, g_perf_wait_kind_ns[0].exchange(0) / n / 1e6,
         g_perf_wait_kind_ns[1].exchange(0) / n / 1e6, g_perf_wait_kind_ns[2].exchange(0) / n / 1e6,
         g_perf_wait_kind_ns[3].exchange(0) / n / 1e6, g_perf_wait_kind_ns[4].exchange(0) / n / 1e6,
         g_perf_wait_kind_ns[5].exchange(0) / n / 1e6, g_perf_hle_ns.exchange(0) / n / 1e6,
         g_perf_sendstate_ns.exchange(0) / n / 1e6, g_perf_sync_block.exchange(0) / n,
         g_perf_sync_late.exchange(0) / n);
    LOGR("perf: per frame %.0f draws (%.0f raw) %.0f skipped %.0f nopipeline (shader %.0f pso %.0f set %.0f) stalealloc %llu %.0fk verts %.1f MB upload %.1f overflow | "
         "%.1f tex uploads %.2f MB, %.1f new tex, %.1f new targets, %.1f target uploads, %.1f read-backs | %llu shaders %llu psos this second | %.0f clears %.0f copies per frame",
         p.draws / n, p.raw / n, p.skipped / n, p.nopipeline / n, p.nopipeShader / n, p.nopipePso / n, p.nopipeSet / n, (unsigned long long)p.staleAlloc, p.verts / n / 1000.0, p.upload / n / 1048576.0, p.overflow / n,
         p.texups / n, p.texupBytes / n / 1048576.0, p.newtex / n, p.targets / n, p.rtups / n, p.syncs / n,
         (unsigned long long)p.shaders, (unsigned long long)p.psos, p.clears / n, p.copies / n);
    g_vkPerf = VkPerf{};
    perfT_ = VkPerfClock::now();
    perfFrames_ = 0;
}
void VulkanBackend::PeriodicCapture(Target* front) {
    static const uint32_t every = [] { const char* v = std::getenv("XBE_VK_CAPTURE_EVERY"); return v ? uint32_t(std::strtoul(v, nullptr, 10)) : 0u; }();
    if (!every || diag::CaptureDir().empty() || !front) return;
    if (presents_ % every != 0) return;
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::weakly_canonical(app::ExeDir() / diag::CaptureDir(), ec);
    std::filesystem::create_directories(dir, ec);
    char name[64]; std::snprintf(name, sizeof(name), "front_%05llu.bmp", (unsigned long long)presents_);
    CapSaveColorAs(*front, dir / name);
    {   // the host-resolution target as well: the guest dump above shrinks the
        // (possibly widened) target to guest size and hides the widening geometry
        std::vector<uint8_t> px;
        if (ReadBackImage(front->res, front->w, front->h, px)) {
            char hname[64]; std::snprintf(hname, sizeof(hname), "front_%05llu_host.bmp", (unsigned long long)presents_);
            FILE* f = std::fopen((dir / hname).string().c_str(), "wb");
            if (f) {
                uint8_t hd[54] = {'B', 'M'}; auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
                put(2, 54 + uint32_t(px.size())); put(10, 54); put(14, 40); put(18, front->w); put(22, uint32_t(-int32_t(front->h))); hd[26] = 1; hd[28] = 32; put(34, uint32_t(px.size()));
                std::fwrite(hd, 1, 54, f); std::fwrite(px.data(), 1, px.size(), f); std::fclose(f);
            }
        }
    }
    LOGI("vulkan: periodic front capture %s (present %llu, guest %ux%u host %ux%u drawn=%d)", (dir / name).string().c_str(), (unsigned long long)presents_, front->gw, front->gh, front->w, front->h, int(front->drawn));
}
void VulkanBackend::Present(const Surface& front, std::vector<app::ButtonPrompt> prompts) {
    EndPass();
    if (!FrameReady()) return;
    video_trace::PresentEvent("present_begin", presents_, front.data);
    static const bool traceDetail = video_trace::RenderEnabled() && std::getenv("XBE_RENDER_DETAIL");
    if (traceDetail) {
        video_trace::RenderEvent("draw_geometry_shader_texture", presents_, drawStageNs_[0], drawStageNs_[1], drawStageNs_[2]);
        video_trace::RenderEvent("draw_pipeline_constants_descriptor", presents_, drawStageNs_[3], drawStageNs_[4], drawStageNs_[5]);
        video_trace::RenderEvent("draw_record_and_signature", presents_, drawStageNs_[6], textureSignatureNs_);
        drawStageNs_.fill(0);
        textureSignatureNs_ = 0;
    }
    VkPerfScope perfPresent{g_vkPerf.present};
    if (cap_) {
        CapStep(Surface{});
        if (Target* f = FindTarget(front, false)) CapSaveColor(*f, "final");
        std::fclose(cap_); cap_ = nullptr;
        if (syncFailed_.load(std::memory_order_relaxed)) return;
        LOGI("vulkan: frame captured to %s", capDir_.string().c_str());
    } else if (g_capture.exchange(false) && !diag::CaptureDir().empty()) {
        std::error_code ec; auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        char stamp[32]; std::strftime(stamp, sizeof(stamp), "%H%M%S", std::localtime(&t));
        capDir_ = std::filesystem::weakly_canonical(app::ExeDir() / diag::CaptureDir() / stamp, ec);
        std::filesystem::create_directories(capDir_, ec);
        cap_ = std::fopen((capDir_ / "frame.txt").string().c_str(), "w"); capI_ = capRt_ = 0;
    }
    const bool drawableReady = !presentationFailed_ && ResizeSwapIfNeeded();
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    if (!drawableReady) {
        if (recording_) Submit(false);
        presents_++; presentsSeen_.store(presents_); frame_++; AdvanceSlot();
        return;
    }
    Target* t = EnsureTarget(front, false);
    if (t && !PatchLinear(*t)) return;
    if (t && LatchCpuWrite(*t)) { UploadTarget(*t, front); g_vkPerf.rtups++; }
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    PeriodicCapture(t);
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    if (rampDirty_) UploadGammaRamp();
    ImageRes* presentSource = t ? ResolveLinear(*t) : nullptr;
    if (t && (!presentSource || !PrepareBlitSource(*presentSource, gamma_))) return;
    uint32_t imageIndex = 0; VkSemaphore waitSem = VK_NULL_HANDLE; bool haveSwap = swapchain_ != VK_NULL_HANDLE;
    if (haveSwap) {
        video_trace::Event("acquire_begin", presents_);
        // A window can lose forward progress during a minimize or resize.
        // Leave the render thread able to process the next drawable state.
        constexpr uint64_t acquireTimeoutNs = 50'000'000;
        VkResult r = vkAcquireNextImageKHR(device_, swapchain_, acquireTimeoutNs, Cur().imageAvailable, VK_NULL_HANDLE, &imageIndex);
        video_trace::Event("acquire_end", presents_, uint32_t(r), imageIndex);
        if (r == VK_ERROR_DEVICE_LOST) {
            CheckSyncResult("vkAcquireNextImageKHR", r);
            return;
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) swapStale_ = true;
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (r != VK_ERROR_OUT_OF_DATE_KHR && r != VK_TIMEOUT && r != VK_NOT_READY) {
                LOGE("vulkan: vkAcquireNextImageKHR failed (%d)", int(r));
                presentationFailed_ = true;
                app::RequestQuit("vulkan: acquire failed");
            }
            // D1: the frame's draws/uploads are already recorded into this slot's open
            // segment. Submit it while frameSlot_ still names that slot, so the
            // segment is closed, its garbage retires, and its fence state stays
            // coherent, instead of advancing frame_ and leaving the next frame to
            // record into a never-begun command buffer and reset a pending fence.
            // This is also the routine VK_ERROR_OUT_OF_DATE_KHR-after-resize path;
            // the acquire failed, so its semaphore was not signalled and this submit
            // must not wait on it.
            if (recording_) Submit(false);
            presents_++; presentsSeen_.store(presents_); frame_++; AdvanceSlot();
            if (diag::Perf()) LogPerf();
            return;
        }
        if (imageIndex >= swapFbs_.size()) {
            LOGE("vulkan: acquire returned image %u of %zu", imageIndex, swapFbs_.size());
            // D1: same desync as above, except this acquire did signal
            // Cur().imageAvailable: the closing submit must wait on (consume) it, or
            // the next acquire of this slot re-signals a binary semaphore whose
            // signal is still pending. EnsureRecording opens an (empty) segment
            // when none is open so there is a submission to consume it with.
            if (!recording_) EnsureRecording();
            if (!Submit(false, Cur().imageAvailable)) {
                presentationFailed_ = true;
                app::RequestQuit("vulkan: acquire submit failed");
            }
            swapStale_ = true;
            presents_++; presentsSeen_.store(presents_); frame_++; AdvanceSlot();
            return;
        }
        waitSem = Cur().imageAvailable;
    }
    EnsureRecording();
    // The headless pass loads a regular colour attachment. There is no
    // swapchain acquire or discard transition to establish its first layout.
    if (!haveSwap) Transition(offscreen_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkFramebuffer fb = haveSwap ? swapFbs_[imageIndex] : offscreenFb_;
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = swapPass_; bi.framebuffer = fb; bi.renderArea = {{0, 0}, {bbW_, bbH_}};
    VkClearValue clear{}; clear.color.float32[3] = 1; bi.clearValueCount = 1; bi.pClearValues = &clear;
    vkCmdBeginRenderPass(Cmd(), &bi, VK_SUBPASS_CONTENTS_INLINE);
    if (t) BlitFrame(*t, *presentSource, bbW_, bbH_);
    else LOG_FIRST(8, "vulkan: present with no guest front target, clearing swap image %u only", imageIndex);
#ifdef XBE_VK_IMGUI
    // Teardown must see the UI commands submitted before it waits for GPU idle.
    std::unique_lock ui(app::UiLock());
#endif
    RenderUi(Cmd(), prompts);
    vkCmdEndRenderPass(Cmd());
    // Waiting on this image's acquire guarantees its previous present consumed the semaphore.
    VkSemaphore presentReady = haveSwap ? swapPresentReady_[imageIndex] : VK_NULL_HANDLE;
    const bool submitted = Submit(false, waitSem, presentReady);
#ifdef XBE_VK_IMGUI
    ui.unlock();
#endif
    if (!submitted && haveSwap) {
        LOGE("vulkan: Submit failed during Present (image %u)", imageIndex);
        presentationFailed_ = true;
        app::RequestQuit("vulkan: present submit failed");
    }
    if (haveSwap && submitted) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &presentReady; pi.swapchainCount = 1; pi.pSwapchains = &swapchain_; pi.pImageIndices = &imageIndex;
        VkResult r = QueueCall(vkQueuePresentKHR, queue_, &pi);
        video_trace::PresentEvent("queue_present", presents_, uint32_t(r), imageIndex);
        if (r == VK_ERROR_DEVICE_LOST) {
            CheckSyncResult("vkQueuePresentKHR", r);
            return;
        }
        if (r != VK_SUCCESS) {
            swapStale_ = true;
            if (r == VK_ERROR_SURFACE_LOST_KHR) {
                LOGE("vulkan: vkQueuePresentKHR fatal %d (image %u)", int(r), imageIndex);
                presentationFailed_ = true;
                app::RequestQuit("vulkan: present surface lost");
            }
            if (r != VK_ERROR_OUT_OF_DATE_KHR && r != VK_SUBOPTIMAL_KHR)
                LOGW("vulkan: vkQueuePresentKHR failed %d (image %u)", int(r), imageIndex);
        }
    }
    if (diag::Perf() && t && presents_ % 60 == 0) {
        float aspect = t->dx != 0 ? (float(t->gw) + t->dx * 2) / float(t->gh) : PresentSrcAspect(); float vh = std::min(float(bbH_), float(bbW_) / aspect), vw = vh * aspect;
        float v0 = app::kGame.picture_height && guestH_ ? float(app::kGame.picture_top) / float(guestH_) : 0.0f;
        float dv = app::kGame.picture_height && guestH_ ? float(app::kGame.picture_height) / float(guestH_) : 1.0f;
        float sx = 0, sy = v0 * float(t->h), sw = float(t->w), sh = dv * float(t->h);
        LOGI("vulkan: present %llu image %u front %08X guest %ux%u target %ux%u scale %.3f widen %.3f targetAspect %.3f srcAspect %.3f window %ux%u srcPx (%.0f,%.0f %.0fx%.0f) srcUv (0,%.3f)-(1,%.3f) dst (%.0f,%.0f %.0fx%.0f) gamma=%d",
             (unsigned long long)presents_, imageIndex, t->data, t->gw, t->gh, t->w, t->h, scale_, widen_, app::TargetAspect(), aspect, bbW_, bbH_, sx, sy, sw, sh, v0, dv, (float(bbW_) - vw) / 2, (float(bbH_) - vh) / 2, vw, vh, int(gamma_));
    }
    presents_++; presentsSeen_.store(presents_); frame_++; AdvanceSlot();
    ReleaseOldTextures();
    if (!FrameReady()) return;
    CountFps(); ApplySettings();
    video_trace::PresentEvent("present_end", presents_ - 1);
    if (diag::Perf()) LogPerf();
    if (pipelineCache_ && pipelineCacheDirty_ && presents_ % 300 == 0) SavePipelineCache();
}
void VulkanBackend::SavePipelineCache() {
    if (!pipelineCacheDirty_ || syncFailed_.load(std::memory_order_relaxed)) return;
    size_t bytes = 0;
    if (vkGetPipelineCacheData(device_, pipelineCache_, &bytes, nullptr) != VK_SUCCESS ||
        !bytes || bytes > kMaxPipelineCacheBytes) return;
    std::vector<uint8_t> blob(bytes);
    if (vkGetPipelineCacheData(device_, pipelineCache_, &bytes, blob.data()) != VK_SUCCESS) return;
    if (WriteGraphicsCache(pipelineCacheFile_, std::span(blob).first(bytes))) pipelineCacheDirty_ = false;
}
void VulkanBackend::ReleaseOldTextures() {
    if (presents_ % 60 != 0 || textures_.size() <= 2048) return;
    recentTextures_.fill(nullptr);
    for (auto it = textures_.begin(); it != textures_.end();)
        if (it->second.frame + 600 < presents_) { DeferDestroyImage(it->second.res); it = textures_.erase(it); } else ++it;
}
void VulkanBackend::CountFps() {
    fpsN_++; auto now = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(now - fpsT_).count();
    if (el >= 0.5) { fps_ = fpsN_ / el; fpsN_ = 0; fpsT_ = now; }
}
void VulkanBackend::ApplySettings() {
    if (diag::NativeVisibility()) return; // Window and swapchain changes still use the normal presentation path.
    float want = app::RenderScale(guestH_); float wide = app::AspectWiden(); float aspect = app::HostAspect();
    if (std::fabs(want - scale_) > 1e-4f || std::fabs(wide - widen_) > 1e-4f || std::fabs(aspect - hostAspect_) > 1e-4f) {
        if (!Submit(true)) return;
        for (auto& [key, tg] : targets_) { DeferDestroyImage(tg.res); DeferDestroyImage(tg.fb); DeferDestroyImage(tg.resolved); }
        targets_.clear();
        for (auto& [addr, m] : targetMips_) DeferDestroyImage(m.img);
        targetMips_.clear();
        scale_ = want; widen_ = wide; hostAspect_ = aspect; boundRt_ = boundDs_ = nullptr;
    }
}
void VulkanBackend::CapSaveColorAs(Target& t, const std::filesystem::path& file) {
    if (syncFailed_.load(std::memory_order_relaxed)) return;
    ImageRes src = PrepareCopySource(t, nullptr);
    if (!src.Valid()) return;
    std::vector<uint8_t> px;
    const bool ok = ReadBackImage(src, t.gw, t.gh, px);
    if (src.image == t.res.image) t.res.layout = src.layout;
    else if (src.image == t.resolved.image) t.resolved.layout = src.layout;
    else ReleaseReadBackImage(src);
    if (!ok) return;
    FILE* f = std::fopen(file.string().c_str(), "wb"); if (!f) return;
    uint8_t hd[54] = {'B', 'M'}; auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(2, 54 + uint32_t(px.size())); put(10, 54); put(14, 40); put(18, t.gw); put(22, uint32_t(-int32_t(t.gh))); hd[26] = 1; hd[28] = 32; put(34, uint32_t(px.size()));
    std::fwrite(hd, 1, 54, f); std::fwrite(px.data(), 1, px.size(), f); std::fclose(f);
}
void VulkanBackend::CapSaveColor(Target& t, const char* name) { CapSaveColorAs(t, capDir_ / (std::string(name) + ".bmp")); }
void VulkanBackend::CapStep(const Surface& rt) {
    uint32_t d = rt.header ? TextureAddress(rt.data) : 0;
    if (d == capRt_) return;
    auto it = targets_.find(TargetMapKey(capRt_, false));
    if (capRt_ && it != targets_.end()) { char name[32]; std::snprintf(name, sizeof(name), "%04u_%08X", capI_, capRt_); CapSaveColor(it->second, name); }
    capRt_ = d;
}
// ---- Sync / late read-back ----
void VulkanBackend::Sync(uint32_t data, uint32_t size) {
    EndPass();
    if (!FrameReady()) return;
    g_vkPerf.syncs++;
    data = TextureAddress(data);
    if (LowPhysical(data)) { LOG_FIRST(8, "vulkan: read-back to low physical %08X refused", data); return; }
    auto it = targets_.find(TargetMapKey(data, false));
    if (TargetStale(data)) return;
    // Offscreen depth keys include dimensions. Sync has only an address
    // and a capacity, so select the most recent writer at that exact base.
    Target* z = nullptr;
    for (auto& [key, candidate] : targets_) {
        if (candidate.data == data && candidate.drawn && CanPackDepth(candidate) &&
            (!z || candidate.version > z->version)) z = &candidate;
    }
    if (z && (it == targets_.end() || z->version > it->second.version)) {
        const auto pitch = z->storage.pitch;
        if (!ReadBackFits(data, z->gw, z->gh, pitch, size) || DirtyEpoch(data, z->bytes) > z->epoch) return;
        ImageRes* packed = PackedDepth(*z);
        std::vector<uint8_t> bytes;
        if (!packed || !ReadBackImage(*packed, z->gw, z->gh, bytes)) return;
        auto* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
        for (uint32_t y = 0; y < z->gh; ++y)
            std::memcpy(guest + size_t(y) * pitch, bytes.data() + size_t(y) * z->gw * 4, z->gw * 4);
        MarkDirtyRange(data, pitch * (z->gh - 1) + z->gw * 4);
        z->epoch = DirtyEpoch(data, z->bytes);
        z->drawn = false;
        return;
    }
    if (it == targets_.end() || !it->second.drawn) return;
    if (!ReadBackFits(data, it->second.gw, it->second.gh, it->second.readPitch, size)) return;
    Target& t = it->second;
    if (!PatchLinear(t)) return;
    video_trace::Event("sync_readback", presents_, data);
    ImageRes src = PrepareCopySource(t, nullptr); if (!src.Valid()) return;
    std::vector<uint8_t> px; bool ok = ReadBackImage(src, t.gw, t.gh, px);
    if (src.image == t.res.image) t.res.layout = src.layout;
    else if (src.image == t.resolved.image) t.resolved.layout = src.layout;
    else ReleaseReadBackImage(src);
    if (!ok) return;
    uint32_t pitch = t.readPitch; uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * pitch, &px[size_t(y) * t.gw * 4], t.gw * 4);
    MarkDirtyRange(data, pitch * (t.gh - 1) + t.gw * 4);
    t.epoch = DirtyEpoch(t.data, t.bytes);
    t.read = std::move(px); t.drawn = false; t.sig = MemSig(t.data, t.bytes);
}
void VulkanBackend::SyncLate(uint32_t data, uint32_t size) { if (!DeliverLate(data, size)) Sync(data, size); RecordLate(data); }
bool VulkanBackend::DeliverLate(uint32_t data, uint32_t size) {
    data = TextureAddress(data);
    std::lock_guard lock(lateLock_);
    if (syncFailed_.load(std::memory_order_acquire) || LowPhysical(data)) return false;
    auto it = late_.find(data); if (it == late_.end()) return false;
    Late& l = it->second;
    if (!ReadBackFits(data, l.gw, l.gh, l.pitch, size)) return false;
    uint64_t now = presentsSeen_.load(); int best = -1;
    // D2: this runs on the title thread while Submit runs on the render thread. It
    // touches no shared container: l is under lateLock_, and "finished" is the atomic
    // submitCounter_ (published by Submit after vkQueueSubmit) plus the VkFence this
    // slot resolved at record time. The old submitFences_ unordered_map, find()ed
    // here while Submit inserted/erased it, is gone.
    uint64_t submitted = submitCounter_.load(std::memory_order_acquire);
    for (int i = 0; i < kFrames; i++) {
        if (!l.fence[i] || !l.submitFence[i]) continue;
        // D3: a stamp ahead of the submitted counter was recorded into a segment
        // that has not been submitted yet: it is not finished, however the buffer
        // looks, and it must not be marked delivered below.
        bool finished = l.fence[i] <= submitted && vkGetFenceStatus(device_, l.submitFence[i]) == VK_SUCCESS;
        bool recent = now - l.frame[i] <= uint64_t(kFrames) + 1;
        bool newest = best < 0 || l.fence[i] > l.fence[best];
        if (finished && recent && newest) best = i;
    }
    if (best < 0) return false;
    if (l.fence[best] > l.delivered && l.rb[best]) {
        void* p = nullptr; if (vkMapMemory(device_, l.rbm[best], 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) return false;
        if (!l.rbCoherent[best]) {  // D6: invalidate HOST_VISIBLE-only memory before reading it
            VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory = l.rbm[best]; range.offset = 0; range.size = VK_WHOLE_SIZE;
            if (vkInvalidateMappedMemoryRanges(device_, 1, &range) != VK_SUCCESS) { vkUnmapMemory(device_, l.rbm[best]); return false; }
        }
        uint32_t pitch = l.pitch; uint8_t* dst = static_cast<uint8_t*>(kernel::HostPtr(data)); const uint8_t* sp = static_cast<const uint8_t*>(p);
        for (uint32_t y = 0; y < l.gh; y++) std::memcpy(dst + size_t(y) * pitch, sp + size_t(y) * l.gw * 4, l.gw * 4);
        vkUnmapMemory(device_, l.rbm[best]); l.delivered = l.fence[best];
    }
    return true;
}
void VulkanBackend::RecordLate(uint32_t data) {
    EndPass();
    if (!FrameReady()) return;
    data = TextureAddress(data);
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || TargetStale(data)) return;
    Target& t = it->second;
    if (!t.readPitch || !PatchLinear(t)) return;
    t.sig = MemSig(t.data, t.bytes); t.read.clear();
    std::lock_guard lock(lateLock_);
    Late& l = late_[data];
    if (l.gw != t.gw || l.gh != t.gh || l.pitch != t.readPitch) {
        for (int i = 0; i < kFrames; i++) if (l.rb[i]) { VkBuffer rb = l.rb[i]; VkDeviceMemory rbm = l.rbm[i]; Cur().garbage.push_back([this, rb, rbm] { vkDestroyBuffer(device_, rb, nullptr); vkFreeMemory(device_, rbm, nullptr); }); }
        if (l.down.Valid()) DeferDestroyImage(l.down);
        l = Late{}; l.gw = t.gw; l.gh = t.gh; l.pitch = t.readPitch;
    }
    uint32_t slot = l.next;
    if (l.fence[slot]) {
        // D3: reuse only a slot whose copy is known finished: a stamp ahead of the
        // submitted counter is still sitting in an unsubmitted segment, and a
        // submitted stamp needs its resolved fence signalled. Missing state never
        // counts as finished.
        if (l.fence[slot] > submitCounter_.load(std::memory_order_acquire)) return;
        if (l.submitFence[slot] && vkGetFenceStatus(device_, l.submitFence[slot]) != VK_SUCCESS) return;
    }
    ImageRes src = PrepareCopySource(t, &l.down);
    if (!src.Valid() || syncFailed_.load(std::memory_order_relaxed)) return;
    if (!l.rb[slot]) {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; ci.size = uint64_t(l.gw) * l.gh * 4; ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(device_, &ci, nullptr, &l.rb[slot]) != VK_SUCCESS) return;
        VkMemoryRequirements mr; vkGetBufferMemoryRequirements(device_, l.rb[slot], &mr);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = mr.size;
        // D6: sentinel/allocate/bind failures destroy the partial buffer and record
        // nothing, instead of binding through a guessed type 0.
        ai.memoryTypeIndex = FindHostMemory(mr.memoryTypeBits, l.rbCoherent[slot]);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device_, &ai, nullptr, &l.rbm[slot]) != VK_SUCCESS) { vkDestroyBuffer(device_, l.rb[slot], nullptr); l.rb[slot] = VK_NULL_HANDLE; return; }
        if (vkBindBufferMemory(device_, l.rb[slot], l.rbm[slot], 0) != VK_SUCCESS) { vkDestroyBuffer(device_, l.rb[slot], nullptr); l.rb[slot] = VK_NULL_HANDLE; vkFreeMemory(device_, l.rbm[slot], nullptr); l.rbm[slot] = VK_NULL_HANDLE; return; }
    }
    Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (src.image == t.res.image) t.res.layout = src.layout;
    else if (src.image == t.resolved.image) t.resolved.layout = src.layout;
    else l.down.layout = src.layout;
    VkBufferImageCopy region{}; region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; region.imageSubresource.layerCount = 1; region.imageExtent = {l.gw, l.gh, 1};
    vkCmdCopyImageToBuffer(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l.rb[slot], 1, &region);
    // D2/D3: stamp the slot recorded-but-unsubmitted, with the fence the next Submit
    // of this segment will signal resolved now, on the render thread.
    l.fence[slot] = submitCounter_.load(std::memory_order_relaxed) + 1; l.submitFence[slot] = Cur().fence; l.frame[slot] = presents_; l.next = (slot + 1) % kFrames;
}
void VulkanBackend::SetGamma(const uint8_t* ramp) {
    std::memcpy(ramp_, ramp, sizeof(ramp_));
    bool black = true; for (uint8_t v : ramp_) if (v != 0) { black = false; break; }
    if (black) { LOG_FIRST(4, "vulkan: all black gamma ramp ignored, the title blanks it for the overlay"); for (int i = 0; i < 256; i++) ramp_[i] = ramp_[256 + i] = ramp_[512 + i] = uint8_t(i); }
    {
        static int lastMean = -1, lastMax = -1, logged = 0;
        long sum = 0; int mx = 0; for (uint8_t v : ramp_) { sum += v; mx = std::max(mx, int(v)); }
        int mean = int(sum / 768);
        if (mean != lastMean || mx != lastMax || logged < 4) {
            lastMean = mean; lastMax = mx; logged++;
            LOGI("vulkan: gamma ramp mean=%d max=%d R[0]=%u R[255]=%u G[0]=%u G[255]=%u B[0]=%u B[255]=%u (after all-black handling)", mean, mx, ramp_[0], ramp_[255], ramp_[256], ramp_[511], ramp_[512], ramp_[767]);
        }
    }
    rampDirty_ = true;
}
void VulkanBackend::DestroyInstance() {
    std::lock_guard lock(g_handover_lock);
    if (surface_) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = g_surface = VK_NULL_HANDLE;
    }
    if (instance_) {
        DestroyVkMessenger();
        vkDestroyInstance(instance_, nullptr);
        instance_ = g_instance = VK_NULL_HANDLE;
    }
    g_handles = {};
}
void VulkanBackend::Destroy() {
    if (destroyed_) return;
    destroyed_ = true;
    if (!device_) {
        if (instance_) DestroyInstance();
        return;
    }
    if (cap_) { std::fclose(cap_); cap_ = nullptr; }
    const VkResult idle = WaitForVulkanIdle(device_);
    // Vulkan allows object destruction after device loss. Other wait errors
    // cannot establish that the submitted work stopped using these objects.
    if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST) {
        LOGE("vulkan: vkDeviceWaitIdle failed during teardown (%d); retaining submitted resources until process exit", int(idle));
        return;
    }
    for (auto& f : frames_) RunGarbage(f);
    for (auto& [k, t] : targets_) { DestroyImage(t.res); DestroyImage(t.fb); DestroyImage(t.resolved); }
    targets_.clear();
    for (auto& [addr, m] : targetMips_) DestroyImage(m.img);
    targetMips_.clear();
    for (auto& [k, tx] : textures_) DestroyImage(tx.res);
    recentTextures_.fill(nullptr);
    textures_.clear();
    for (auto& [k, l] : late_) { DestroyImage(l.down); for (int i = 0; i < kFrames; i++) if (l.rb[i]) { vkDestroyBuffer(device_, l.rb[i], nullptr); vkFreeMemory(device_, l.rbm[i], nullptr); } }
    DestroyImage(lut_); DestroyImage(nullImage_);
    DestroyImage(smaaAreaTex_); DestroyImage(smaaSearchTex_); DestroyImage(smaaEdges_); DestroyImage(smaaBlend_);
    if (offscreenFb_) vkDestroyFramebuffer(device_, offscreenFb_, nullptr);
    DestroyImage(offscreen_); DestroySwapchain();
    if (swapPass_ && surface_) vkDestroyRenderPass(device_, swapPass_, nullptr);  // headless: swapPass_ is in passes_
    for (auto& [k, rp] : passes_) vkDestroyRenderPass(device_, rp, nullptr);
    for (auto& [k, p] : pipelines_) if (p) vkDestroyPipeline(device_, p, nullptr);
    for (auto& [k, p] : blitPipelines_) if (p) vkDestroyPipeline(device_, p, nullptr);
    for (auto p : smaaPipelines_) if (p) vkDestroyPipeline(device_, p, nullptr);
    if (casPipeline_) vkDestroyPipeline(device_, casPipeline_, nullptr);
    for (auto& [k, m] : modules_) if (m) vkDestroyShaderModule(device_, m, nullptr);
    for (auto& [k, s] : samplers_) if (s) vkDestroySampler(device_, s, nullptr);
    if (nullSampler_) vkDestroySampler(device_, nullSampler_, nullptr);
    if (pipelineCache_) { SavePipelineCache(); vkDestroyPipelineCache(device_, pipelineCache_, nullptr); }
    if (imguiPool_) vkDestroyDescriptorPool(device_, imguiPool_, nullptr);
    for (auto& f : frames_) {
        if (f.visibilityPool) vkDestroyQueryPool(device_, f.visibilityPool, nullptr);
        vkDestroyDescriptorPool(device_, f.pool, nullptr);
        if (f.map) vkUnmapMemory(device_, f.uploadMem);
        vkDestroyBuffer(device_, f.upload, nullptr); vkFreeMemory(device_, f.uploadMem, nullptr);
        vkDestroySemaphore(device_, f.imageAvailable, nullptr); vkDestroyFence(device_, f.fence, nullptr);
    }
    vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr); vkDestroyDescriptorSetLayout(device_, setLayout_, nullptr);
    if (timingQueries_) vkDestroyQueryPool(device_, timingQueries_, nullptr);
    vkDestroyCommandPool(device_, pool_, nullptr); vkDestroyDevice(device_, nullptr); device_ = VK_NULL_HANDLE;
    DestroyInstance();
}
}  // namespace
std::unique_ptr<Backend> CreateBackend() { return std::make_unique<VulkanBackend>(); }
}  // namespace gpu
#endif  // !defined(_WIN32) || defined(XBE_VK_TARGET)

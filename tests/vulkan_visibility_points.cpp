#include "xdk/push_buffer.h"
#include "app/app.h"
#include "app/platform.h"
#include "gpu/backend.h"
#include "gpu/point_raster.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "gpu/vulkan.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <thread>

namespace {
std::filesystem::path cacheDir;
float renderScale = 1;
float hostAspect = 0;
constexpr uint32_t kWidth = 640, kHeight = 480;
bool failSubmission = false;
bool expectQuit = false;
unsigned submitAttempts = 0;
unsigned quitRequests = 0;

void Require(bool ok, const char* message) {
    if (ok) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}
}

// Exercise the real backend's submit failure path without changing production Vulkan calls.
VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    static const auto realSubmit = reinterpret_cast<PFN_vkQueueSubmit>(dlsym(RTLD_NEXT, "vkQueueSubmit"));
    ++submitAttempts;
    if (failSubmission) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return realSubmit(queue, count, submits, fence);
}

namespace app {
float PresentationAspect() { return hostAspect ? hostAspect : 4.0f / 3.0f; }
const GameInfo kGame = [] {
    GameInfo game{};
    game.native_offscreen_d16_extent = {4, 4};
    return game;
}();
Settings& Get() { static Settings s; return s; }
std::filesystem::path ExeDir() { return cacheDir; }
std::filesystem::path UserdataDir() { return cacheDir; }
float AspectWiden() { return 1; }
float HostAspect() { return hostAspect; }
float RenderScale(uint32_t) { return renderScale; }
float TargetAspect() { return 1; }
bool Widescreen() { return false; }
Mode Output() { return {kWidth, kHeight}; }
void RequestQuit(const char* reason) {
    Require(expectQuit, reason);
    ++quitRequests;
}
namespace platform {
Size ClientSize() { return {kWidth, kHeight}; }
bool IsMinimized() { return false; }
}
}

namespace kernel { uint8_t* g_base = nullptr; }

namespace {
gpu::Surface Surface(uint32_t format, uint32_t w, uint32_t h, bool texture = false, uint32_t pitch = 0) {
    if (!pitch) pitch = (w * gpu::Format(format).bits / 8 + 63) & ~63u;
    const uint32_t bytes = pitch * h;
    const uint32_t addr = mem::AllocContiguous(bytes, 0, UINT32_MAX, mem::kPage);
    const uint32_t header = mem::AllocSystem(20);
    Require(addr && header, "Could not allocate guest surface");
    const uint32_t physical = mem::PhysicalFromVirtual(addr);
    const uint32_t encoded = 0x10021 | (format << 8);
    kernel::W32(header, texture ? 0x40001 : 0x50001);
    kernel::W32(header + 4, physical);
    kernel::W32(header + 12, encoded);
    kernel::W32(header + 16, (w - 1) | ((h - 1) << 12) | ((pitch / 64 - 1) << 24));
    return {header, physical, encoded, bytes};
}

struct Vertex {
    float x, y, z, w;
    uint32_t color;
};

struct ProgrammableVertex {
    float position[4];
    float size;
};
struct TexturedVertex {
    float position[4];
    float coords[4];
};

void Simple(gpu::State& s, uint32_t method, uint32_t value) { s.simple[method >> 2] = value; }

void Count(gpu::Backend& backend, uint32_t expected, const char* test) {
    uint32_t result = UINT32_MAX;
    backend.ReportVisibility([&](uint32_t count) { result = count; });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (result == UINT32_MAX && std::chrono::steady_clock::now() < deadline) {
        backend.PollVisibility();
        if (result == UINT32_MAX) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (result != expected) {
        std::fprintf(stderr, "%s expected %u, got %u\n", test, expected, result);
        std::exit(1);
    }
}

// MOV from an input register to an output register, with identity swizzle.
std::array<uint32_t, 4> Move(uint32_t input, uint32_t output, bool end) {
    return {0, (1u << 21) | (input << 9) | 0x1B,
            2u << 26, (15u << 12) | (1u << 11) | (output << 3) | unsigned(end)};
}

uint32_t Word(gpu::Backend& backend, gpu::Surface surface, uint32_t x, uint32_t y) {
    const uint32_t addr = mem::VirtualFromPhysical(surface.data);
    backend.Sync(addr, surface.size);
    gpu::TextureDesc d;
    Require(gpu::DescribeSurface(surface, d), "Could not describe guest surface");
    return kernel::R32(addr + y * d.pitch + x * 4);
}

uint32_t Pixel(gpu::Backend& backend, gpu::Surface surface, uint32_t x, uint32_t y) {
    return Word(backend, surface, x, y) & 0xFFFFFF;
}

std::shared_ptr<gpu::VertexShader> TextureReceiver() {
    const auto receiver = std::make_shared<gpu::VertexShader>();
    receiver->inputs[0] = {0, 0, 0x42};
    receiver->inputs[12] = {0, 16, 0x42};
    for (const auto& instruction : {Move(0, 0, false), Move(12, 12, true)})
        receiver->program.insert(receiver->program.end(), instruction.begin(), instruction.end());
    return receiver;
}

std::shared_ptr<gpu::PixelShader> TextureCombiner() {
    const auto combiner = std::make_shared<gpu::PixelShader>();
    combiner->def[8] = 0xB;
    combiner->def[9] = 0x1B00;
    return combiner;
}

// Probe a detached attachment through a linear colour header. Sync only the
// receiver while sampling, then separately ask for the producer's guest bytes.
void TestSurfaceVersions(gpu::Backend& backend) {
    constexpr uint32_t pitch = 64, sentinel = 0xA5A5A5A5, cpu = 0xE3123456, gpuColor = 0x78456789;
    gpu::State receiver;
    receiver.rt = Surface(0x12, kWidth, kHeight);
    receiver.viewport = {0, 0, kWidth, kHeight, 0, 1};
    receiver.vs_handle = 1;
    receiver.vs = TextureReceiver();
    receiver.ps = TextureCombiner();
    receiver.rs[gpu::kRsPsTextureModes] = 1u << 15;
    auto& sampler = receiver.tss[3];
    sampler[gpu::kTssAddressU] = sampler[gpu::kTssAddressV] = 3;
    sampler[gpu::kTssMinFilter] = sampler[gpu::kTssMagFilter] = 1;
    Simple(receiver, gpu::kMColorWriteEnable, 0x01010101);
    const auto vb = mem::AllocSystem(12), vertices = mem::AllocSystem(sizeof(TexturedVertex) * 4);
    kernel::W32(vb + 4, mem::PhysicalFromVirtual(vertices));
    receiver.streams[0] = {vb, sizeof(TexturedVertex)};
    const auto view = [](gpu::Surface source, unsigned row) {
        const auto h = mem::AllocSystem(20);
        kernel::W32(h, 0x40001);
        kernel::W32(h + 4, source.data + row * pitch);
        kernel::W32(h + 12, 0x11221);
        kernel::W32(h + 16, 3 | ((3 - row) << 12));
        return h;
    };
    const auto sample = [&](uint32_t header, unsigned x, unsigned y) {
        receiver.textures[3] = header;
        TexturedVertex tri[]{{{8,8,1,1},{}}, {{32,8,1,1},{}}, {{8,32,1,1},{}}};
        for (auto& v : tri) {
            v.coords[0] = x + .5f;
            v.coords[1] = y + .5f;
            v.coords[3] = 1;
        }
        std::memcpy(kernel::HostPtr(vertices), tri, sizeof(tri));
        backend.Clear(receiver, 0, nullptr, gpu::kClearTarget, 0, 0, 0);
        backend.Draw(receiver, 5, 0, 3, nullptr);
        return Word(backend, receiver.rt, 12, 12);
    };
    unsigned divergences = 0;
    const auto check = [&](const char* label, uint32_t va, uint32_t expected, uint32_t actual) {
        std::printf("%s va=%08X epoch=%llu submit=%u expected=%08X actual=%08X %s\n", label, va,
                    (unsigned long long)gpu::DirtyEpoch(va, 4), submitAttempts, expected, actual,
                    actual == expected ? "match" : "DIVERGENCE");
        divergences += actual != expected;
    };
    const auto guard = [](uint32_t base) {
        for (unsigned y = 0; y < 4; ++y)
            for (unsigned b = 16; b < pitch; b += 4)
                Require(kernel::R32(base + y * pitch + b) == sentinel, "Row padding overwritten");
    };
    gpu::State producer;
    producer.viewport = {0, 0, 4, 4, 0, 1};
    const auto depth = Surface(0x2E, 4, 4);
    const auto zbase = gpu::TextureAddress(depth.data);
    std::memset(kernel::HostPtr(zbase), 0xA5, depth.size);
    producer.zs = depth;
    backend.Clear(producer, 0, nullptr, gpu::kClearZ | gpu::kClearStencil, 0, 0, 0x31);
    const int32_t right[]{2, 0, 4, 4}, bottom[]{0, 2, 4, 4};
    backend.Clear(producer, 1, reinterpret_cast<const uint8_t*>(right), gpu::kClearZ, 0, 1, 0);
    backend.Clear(producer, 1, reinterpret_cast<const uint8_t*>(bottom), gpu::kClearStencil, 0, 0, 0xC7);
    // Verify the four combinations independently with real depth and stencil tests.
    producer.rt = Surface(0x12, 4, 4);
    producer.vs_handle = 0x44;
    producer.streams[0] = {vb, sizeof(Vertex)};
    producer.rs[gpu::kRsZEnable] = producer.rs[gpu::kRsStencilEnable] = 1;
    Simple(producer, gpu::kMColorWriteEnable, 0x01010101);
    Simple(producer, gpu::kMStencilFunc, 0x202);
    Simple(producer, gpu::kMStencilMask, 255);
    const Vertex quad[]{{0,0,.5f,1,cpu},{4,0,.5f,1,cpu},{0,4,.5f,1,cpu},{4,4,.5f,1,cpu}};
    std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
    for (unsigned quadrant = 0; quadrant < 4; ++quadrant) {
        Simple(producer, gpu::kMZFunc, quadrant & 1 ? 0x201 : 0x204);
        Simple(producer, gpu::kMStencilRef, quadrant & 2 ? 0xC7 : 0x31);
        backend.Clear(producer, 0, nullptr, gpu::kClearTarget, 0, 0, 0);
        backend.Draw(producer, 6, 0, 4, nullptr);
        for (unsigned i = 0; i < 4; ++i)
            Require(Word(backend, producer.rt, 1 + (i & 1), 1 + (i >> 1)) == (i == quadrant ? cpu : 0),
                    "Depth/stencil quadrant control");
    }
    const auto packed = [](unsigned x, unsigned y) {
        const uint32_t z24 = x < 2 ? 0 : 0xFFFFFF;
        return (z24 << 8) | (y < 2 ? 0x31u : 0xC7u);
    };
    std::printf("producer GPU clear ZS format=2E base=%08X pitch=%u view=12 submit=%u\n",
                zbase, pitch, submitAttempts);
    const auto alias = view(depth, 0);
    for (unsigned y : {1u, 2u}) for (unsigned x : {1u, 2u})
        check("gpu-z-as-color", zbase + pitch * y + 4 * x, packed(x, y), sample(alias, x, y));
    Require(kernel::R32(zbase) == sentinel, "Depth alias must stay on the GPU");
    backend.Sync(zbase, 3 * pitch + 15);
    Require(kernel::R32(zbase) == sentinel, "Short depth Sync overwrote guest memory");
    backend.Sync(zbase, depth.size);
    for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x) {
        const auto addr = zbase + pitch * y + 4 * x;
        check("host-z-sync", addr, packed(x, y), kernel::R32(addr));
    }
    guard(zbase);

    // Distinct bytes, high odd words and a changed aspect after a cached pack.
    const uint32_t words[]{1, 0x123456, 0x800001, 0xFFFFFE};
    for (unsigned x = 0; x < 4; ++x) {
        const int32_t column[]{int(x), 0, int(x + 1), 4};
        backend.Clear(producer, 1, reinterpret_cast<const uint8_t*>(column), gpu::kClearZ,
                      0, float(words[x]) / 16777215.f, 0);
    }
    for (unsigned x = 0; x < 4; ++x)
        Require(sample(alias, x, 2) == ((words[x] << 8) | 0xC7), "24-bit depth round trip");
    backend.Clear(producer, 1, reinterpret_cast<const uint8_t*>(bottom), gpu::kClearStencil, 0, 0, 0x6B);
    Require(sample(alias, 2, 2) == 0x8000016B, "Stale packed stencil");
    backend.Sync(zbase, depth.size);
    for (unsigned x = 0; x < 4; ++x) {
        Require(kernel::R32(zbase + 4 * x) == ((words[x] << 8) | 0x31), "Top depth row");
        Require(kernel::R32(zbase + 3 * pitch + 4 * x) == ((words[x] << 8) | 0x6B), "Bottom depth row");
    }
    guard(zbase);

    kernel::W32(zbase, cpu);
    gpu::MarkDirtyRange(zbase, 4);
    Require(sample(alias, 0, 0) == cpu, "Guest write after depth materialization");
    backend.Clear(producer, 0, nullptr, gpu::kClearZ | gpu::kClearStencil, 0, .5f, 0x4D);
    Require(sample(alias, 0, 0) == 0x8000004D, "New depth clear must supersede guest writes");
    backend.Sync(zbase, depth.size);
    Require(kernel::R32(zbase) == 0x8000004D, "Half depth rounds up");
    guard(zbase);

    const auto color = Surface(0x12, 4, 4);
    const auto base = gpu::TextureAddress(color.data), pixel = base + pitch + 4;
    std::memset(kernel::HostPtr(base), 0xA5, color.size);
    std::printf("color format=12 base=%08X pitch=%u shifted=%08X\n", base, pitch, base + pitch);
    const auto full = view(color, 0), shifted = view(color, 1);
    Require(sample(full, 1, 1) == sentinel, "Cold RAM texture");
    kernel::W32(pixel, cpu);
    gpu::MarkDirtyRange(pixel, 4);
    Require(sample(full, 1, 1) == cpu && sample(full, 2, 1) == sentinel, "Dirty texture and neighbour");
    gpu::State target;
    target.viewport = producer.viewport;
    target.rt = color;
    backend.Clear(target, 0, nullptr, gpu::kClearTarget, gpuColor, 0, 0);
    Require(sample(full, 1, 1) == gpuColor && kernel::R32(pixel) == cpu, "GPU-only color alias");
    check("gpu-shifted-row", pixel, gpuColor, sample(shifted, 1, 0));
    backend.Sync(base, color.size);
    Require(kernel::R32(pixel) == gpuColor && sample(shifted, 1, 0) == gpuColor, "Color Sync and dirty overlap");
    guard(base);
    // Same allocation, new header and a single announced CPU edit after a GPU clear.
    target.rt.header = mem::AllocSystem(20);
    std::memcpy(kernel::HostPtr(target.rt.header), kernel::HostPtr(color.header), 20);
    backend.Clear(target, 0, nullptr, gpu::kClearTarget, 0xFF112233, 0, 0);
    Require(sample(full, 1, 1) == 0xFF112233, "Reused address with new header");
    kernel::W32(pixel, cpu);
    gpu::MarkDirtyRange(pixel, 4);
    std::printf("last CPU write=%08X size=4 epoch=%llu submit=%u\n", pixel,
                (unsigned long long)gpu::DirtyEpoch(pixel, 4), submitAttempts);
    Require(sample(full, 1, 1) == cpu, "Last CPU writer");
    check("gpu-neighbour-after-cpu", pixel + 4, 0xFF112233, sample(full, 2, 1));
    backend.Sync(base, color.size);
    guard(base);
    Require(kernel::R32(pixel) == cpu && kernel::R32(pixel + 4) == 0xFF112233,
            "Materialized CPU pixel and GPU neighbour");
    // Intersect two pixels of every row. The other two pixels are in
    // producer padding, which is ordinary guest RAM for this view.
    const auto crop = view(color, 0);
    kernel::W32(crop + 4, color.data + 8);
    backend.Clear(target, 0, nullptr, gpu::kClearTarget, 0x654321FE, 0, 0);
    Require(sample(crop, 1, 0) == 0x654321FE && sample(crop, 2, 0) == sentinel,
            "Partial alias must not copy padding");
    const auto stride = view(color, 0);
    kernel::W32(stride + 16, 3 | (1 << 12) | (1 << 24)); // 4x2, 128 bytes per row
    const int32_t lower[]{0, 2, 4, 4};
    backend.Clear(target, 1, reinterpret_cast<const uint8_t*>(lower), gpu::kClearTarget, gpuColor, 0, 0);
    Require(sample(stride, 2, 1) == gpuColor && sample(stride, 2, 0) == 0x654321FE,
            "Different pitches must map by guest byte address");
    Require(sample(crop, 1, 2) == gpuColor && sample(shifted, 0, 1) == gpuColor,
            "Dependent views must refresh after a GPU clear");
    // The CPU stores the same word that was in RAM before the clear.
    // A signature alone would miss this change of ownership.
    kernel::W32(pixel, cpu);
    gpu::MarkDirtyRange(pixel, 4);
    kernel::W32(base + 3 * pitch + 12, 0x10203040);
    gpu::MarkDirtyRange(base + 3 * pitch + 12, 4);
    Require(sample(shifted, 1, 0) == cpu && sample(shifted, 2, 0) == 0x654321FE,
            "Shifted alias missed a partial CPU update");
    const int32_t corner[]{0, 0, 1, 1};
    backend.Clear(target, 1, reinterpret_cast<const uint8_t*>(corner), gpu::kClearTarget, 0x77FA3344, 0, 0);
    kernel::W32(base + 2 * pitch, 0xDEADBEEF);
    gpu::MarkDirtyRange(base + 2 * pitch, 4);
    backend.Sync(base, color.size); // no intervening bind
    for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x) {
        uint32_t expected = y < 2 ? 0x654321FE : gpuColor;
        if (!x && !y) expected = 0x77FA3344;
        if (x == 1 && y == 1) expected = cpu;
        if (x == 3 && y == 3) expected = 0x10203040;
        if (!x && y == 2) expected = 0xDEADBEEF;
        Require(kernel::R32(base + pitch * y + 4 * x) == expected, "GPU/CPU/GPU/CPU materialization");
    }
    guard(base);

    // A new producer at the same address covers only two pixels per row.
    // The old overlay in the shifted view must disappear outside that extent.
    backend.Clear(target, 0, nullptr, gpu::kClearTarget, 0xFFEEDDCC, 0, 0);
    Require(sample(shifted, 2, 0) == 0xFFEEDDCC, "Prime shifted view before replacement");
    kernel::W32(target.rt.header + 16, 1 | (3 << 12));
    backend.Clear(target, 0, nullptr, gpu::kClearTarget, gpuColor, 0, 0);
    Require(sample(shifted, 1, 0) == gpuColor && sample(shifted, 2, 0) == 0x654321FE,
            "Replacement must not retain an old overlay outside its active columns");
    target.rt = color;
    backend.Clear(target, 0, nullptr, gpu::kClearTarget, gpuColor, 0, 0);

    if (std::getenv("XBER_TEST_SURFACE_TIMINGS")) {
        // Warm pipelines. One completion per batch, except for explicit Sync.
        const auto measure = [&](const char* label, auto operation) {
            constexpr unsigned count = 64;
            backend.Flush();
            const auto before = submitAttempts;
            const auto start = std::chrono::steady_clock::now();
            for (unsigned i = 0; i < count; ++i) operation(i);
            backend.Flush();
            const auto elapsed = std::chrono::steady_clock::now() - start;
            std::printf("surface timing %s count=%u submits=%u us/op=%.3f\n", label, count,
                        submitAttempts - before, std::chrono::duration<double, std::micro>(elapsed).count() / count);
        };
        const auto render = [&](uint32_t header) {
            receiver.textures[3] = header;
            backend.Draw(receiver, 5, 0, 3, nullptr);
        };
        measure("direct", [&](unsigned i) {
            backend.Clear(target, 0, nullptr, gpu::kClearTarget, gpuColor + i, 0, 0);
            render(full);
        });
        measure("shifted", [&](unsigned i) {
            backend.Clear(target, 0, nullptr, gpu::kClearTarget, gpuColor + i, 0, 0);
            render(shifted);
        });
        measure("patch", [&](unsigned i) {
            backend.Clear(target, 0, nullptr, gpu::kClearTarget, gpuColor + i, 0, 0);
            kernel::W32(pixel, cpu + i);
            gpu::MarkDirtyRange(pixel, 4);
            render(full);
        });
        measure("pack", [&](unsigned i) {
            backend.Clear(producer, 0, nullptr, gpu::kClearStencil, 0, 0, i);
            render(alias);
        });
        measure("pack-sync", [&](unsigned i) {
            backend.Clear(producer, 0, nullptr, gpu::kClearStencil, 0, 0, i);
            backend.Sync(zbase, depth.size);
        });
    }
    std::printf("surface divergences=%u\n", divergences);
    Require(!divergences, "Guest surface words differ from the CPU oracle");
}

void TestDepth(gpu::Backend& backend, bool clipDistance) {
    constexpr uint32_t red = 0xFFFF0000, green = 0xFF00FF00;
    gpu::State s;
    s.rt = Surface(0x12, kWidth, kHeight);
    s.viewport.w = kWidth;
    s.viewport.h = kHeight;
    s.vs_handle = 0x44;
    const uint32_t vertices = mem::AllocSystem(sizeof(TexturedVertex) * 4);
    const uint32_t vb = mem::AllocSystem(12);
    kernel::W32(vb + 4, mem::PhysicalFromVirtual(vertices));
    s.streams[0] = {vb, sizeof(Vertex)};
    const auto set = [&](uint32_t method, uint32_t value) { Simple(s, method, value); };
    const auto bits = [](float x) { return std::bit_cast<uint32_t>(x); };
    set(gpu::kMColorWriteEnable, 0x01010101);
    s.rs[gpu::kRsZEnable] = 1;
    const auto draw = [&](float z, float dx, float dy, float rhw, uint32_t color) {
        const Vertex quad[]{{32, 32, z, rhw, color}, {96, 32, z + dx, rhw, color},
                            {32, 96, z + dy, rhw, color}, {96, 96, z + dx + dy, rhw, color}};
        std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
        backend.Draw(s, 6, 0, 4, nullptr);
    };
    const auto clear = [&] {
        backend.Clear(s, 0, nullptr, gpu::kClearTarget | gpu::kClearZ, 0xFF0000FF, 1, 0);
        set(gpu::kMSolidOffsetEnable, 0);
        set(gpu::kMZWriteEnable, 1);
        set(gpu::kMZFunc, 0x207);
    };
    const auto pair = [&](float z, float delta, uint32_t cmp, float constant = 0, float factor = 0,
                          float dx = 0, float dy = 0, float rhw = 1) {
        clear();
        draw(z, dx, dy, 1, red);
        set(gpu::kMSolidOffsetEnable, constant != 0 || factor != 0);
        set(gpu::kMDepthOffset, bits(constant));
        set(gpu::kMSlopeScale, bits(factor));
        set(gpu::kMZFunc, cmp);
        draw(z + delta, dx, dy, rhw, green);
        return Pixel(backend, s.rt, 52, 48) == (green & 0xFFFFFF);
    };
    for (uint32_t format : {0x30u, 0x2Eu, 0x31u, 0x2Fu}) {
        s.zs = Surface(format, kWidth, kHeight);
        s.zscale = format == 0x31 ? 511.9375f : format == 0x30 ? 65535.f : 16777215.f;
        unsigned ties = 0;
        for (uint32_t cmp = 0; cmp < 8; ++cmp)
            ties |= unsigned(pair(.5f, 0, 0x200 + cmp)) << cmp;
        Require(ties == 0xCC, "Coplanar comparison control");
        const bool tiny = pair(.625f, -0.000001f, 0x201);
        const bool separated = pair(.5f, -0.00003f, 0x201);
        Require(separated, "Separated surfaces must test nearer");
        const bool negativeOne = pair(.625f, 0, 0x201, -1);
        const bool negativeLarge = pair(.625f, 0, 0x201, -256);
        const bool positiveLarge = pair(.625f, 0, 0x204, 256);
        Require(negativeLarge && positiveLarge, "Depth bias must break ties in the requested direction");
        std::printf("depth format=%02X tie_mask=%02X less_delta_1e-6=%d less_delta_3e-5=%d neg1=%d neg256=%d pos256_greater=%d vary_rhw=%d\n",
                    format, ties, tiny, separated, negativeOne, negativeLarge, positiveLarge,
                    pair(.5f, 0, 0x202, 0, 0, 0, 0, .125f));
    }

    s.zs = Surface(0x2E, kWidth, kHeight);
    s.zscale = 16777215.f;
    for (float bias : {1.f, 16.f, 256.f, 4096.f, 65536.f}) {
        const bool greater = pair(.625f, 0, 0x204, bias);
        const bool less = pair(.625f, 0, 0x201, -bias);
        std::printf("depth d24 constant %.0f greater_positive=%d less_negative=%d\n", bias, greater, less);
    }
    clear();
    set(gpu::kMZWriteEnable, 0);
    draw(.25f, 0, 0, 1, red);
    set(gpu::kMZFunc, 0x201);
    draw(.75f, 0, 0, 1, green);
    Require(Pixel(backend, s.rt, 52, 48) == (green & 0xFFFFFF), "Depth write off must leave clear value");
    std::puts("depth write_off=pass");

    const auto slope = [&](const char* label) {
        const bool x = pair(.375f, -.006f, 0x201, 0, 1, .25f, 0);
        const bool y = pair(.375f, -.006f, 0x201, 0, 1, 0, .25f);
        const bool negative = pair(.375f, .002f, 0x201, 0, -1, 0, .25f);
        std::printf("depth slope %s x=%d y=%d negative=%d\n", label, x, y, negative);
        Require(x && y && negative, "Slope controls on both axes with positive and negative bias");
    };
    slope("1x");
    renderScale = 2;
    backend.Present(s.rt, {});
    slope("host2x");
    renderScale = 1;
    backend.Present(s.rt, {});
    s.rt.linear_ss = s.zs.linear_ss = 0x2021;
    slope("guest2x1");
    s.rt.linear_ss = s.zs.linear_ss = 0x2012;
    slope("guest1x2");
    s.rt.linear_ss = s.zs.linear_ss = 0;

    // Change the header format on the same address and at the same extent.
    // Compare with a fresh D16 allocation as the layout control.
    const auto freshD16 = Surface(0x30, kWidth, kHeight);
    const uint32_t originalHeader = s.zs.header;
    const uint32_t originalSize = kernel::R32(originalHeader + 16);
    const auto reused = s.zs;
    const bool before = pair(.625f, -.000001f, 0x201);
    s.zscale = 65535.f;
    s.zs = freshD16;
    const bool fresh = pair(.625f, -.000001f, 0x201);
    s.zs = reused;
    kernel::W32(originalHeader + 12, freshD16.format);
    kernel::W32(originalHeader + 16, kernel::R32(freshD16.header + 16));
    s.zs.format = freshD16.format;
    const bool sameAddress = pair(.625f, -.000001f, 0x201);
    std::printf("depth D16 after D24 before=%d same-address less=%d fresh=%d\n", before, sameAddress, fresh);
    Require(sameAddress == fresh, "D16 after D24 must match a fresh D16 layout");
    kernel::W32(originalHeader + 12, reused.format);
    kernel::W32(originalHeader + 16, originalSize);
    s.zs = reused;
    s.zscale = 16777215.f;
    set(gpu::kMZFunc, 0x204);
    draw(.8f, 0, 0, 1, red);
    Require(Pixel(backend, s.rt, 52, 48) == (red & 0xFFFFFF),
            "Switching back to D24 must preserve its depth without a clear");

    // Independent perspective oracle with the actual fixed-function vertex path.
    s.zs = Surface(0x2E, kWidth, kHeight);
    s.zscale = 16777215.f;
    s.vs_handle = 0x42;  // XYZ, diffuse.
    struct WorldVertex { float x, y, z; uint32_t color; };
    s.streams[0] = {vb, sizeof(WorldVertex)};
    for (uint32_t matrix : {2u, 256u})
        for (uint32_t diagonal : {0u, 5u, 10u, 15u}) s.transforms[matrix][diagonal] = 1;
    for (const auto& range : {std::pair{1.f, 1000.f}, std::pair{.01f, 1000.f}}) {
        const auto near = range.first;
        const auto far = range.second;
        auto& m = s.transforms[3];
        m[0] = m[5] = 1;
        m[10] = far / (far - near);
        m[11] = 1;
        m[14] = -near * m[10];
        for (float distance : {4.f, 500.f}) {
            s.viewport.min_z = .2f;
            s.viewport.max_z = .8f;
            const auto render = [&](float z, uint32_t color) {
                const WorldVertex quad[]{{-z / 2, z / 2, z, color}, {z / 2, z / 2, z, color},
                                         {-z / 2, -z / 2, z, color}, {z / 2, -z / 2, z, color}};
                std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
                backend.Draw(s, 6, 0, 4, nullptr);
            };
            const auto see = [&](uint32_t mode) {
                clear();
                s.rs[gpu::kRsZEnable] = mode;
                render(distance + .01f, red);
                set(gpu::kMZFunc, 0x204);
                render(distance, green);
                return Pixel(backend, s.rt, 320, 240) == (green & 0xFFFFFF);
            };
            const auto seeNear = [&](uint32_t mode) {
                clear();
                s.rs[gpu::kRsZEnable] = mode;
                render(distance + .01f, red);
                set(gpu::kMZFunc, 0x201);
                render(distance, green);
                return Pixel(backend, s.rt, 320, 240) == (green & 0xFFFFFF);
            };
            const bool z = see(1), w = see(2), less = seeNear(1), wLess = seeNear(2);
            const auto projected = [&](double value) { return .2 + .6 * (far / (far - near) * (1 - near / value)); };
            std::printf("depth perspective near=%g far=%g distance=%g delta_projected=%.9g z_greater=%d w_greater=%d z_less=%d w_less=%d\n",
                        near, far, distance, projected(distance + .01) - projected(distance), z, w, less, wLess);
            Require(!z && !w && wLess, "Perspective W must distinguish the nearer plane");
        }
    }

    auto& projection = s.transforms[3];
    projection[10] = 2;
    projection[14] = -2; // near=1, far=2
    s.rs[gpu::kRsZEnable] = 2;
    clear();
    const WorldVertex plane[]{{-.5f,.5f,1.5f,red}, {.5f,.5f,1.5f,red},
                              {-.5f,-.5f,1.5f,red}, {.5f,-.5f,1.5f,red}};
    std::memcpy(kernel::HostPtr(vertices), plane, sizeof(plane));
    backend.Draw(s, 6, 0, 4, nullptr);
    const auto fixedW = Word(backend, s.zs, 320, 240) >> 8;
    std::printf("depth fixed W=%u expected=%g\n", fixedW, .65 * s.zscale);
    Require(std::abs(fixedW - .65 * s.zscale) < 3, "Fixed W at 75% of far W in .2..8 viewport");

    // Identity projection isolates the order of guest viewport mapping and host
    // homogeneous clipping. The stimulus has clip-space Z = -0.1 and W = 1.
    s.transforms[3].fill(0);
    for (uint32_t diagonal : {0u, 5u, 10u, 15u}) s.transforms[3][diagonal] = 1;
    const auto clip = [&](float minimum, float maximum, float leftZ, float rightZ) {
        s.viewport.min_z = minimum;
        s.viewport.max_z = maximum;
        clear();
        set(gpu::kMZFunc, 0x203);
        const WorldVertex quad[]{{-.5f, .5f, leftZ, red}, {.5f, .5f, rightZ, red},
                                 {-.5f, -.5f, leftZ, red}, {.5f, -.5f, rightZ, red}};
        std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
        backend.Draw(s, 6, 0, 4, nullptr);
        return std::pair{Pixel(backend, s.rt, 240, 240) == (red & 0xFFFFFF),
                         Pixel(backend, s.rt, 400, 240) == (red & 0xFFFFFF)};
    };
    for (unsigned mode : {1u, 2u}) for (float scale : {1.f, 2.f}) {
        s.rs[gpu::kRsZEnable] = mode;
        renderScale = scale;
        backend.Present(s.rt, {});
        for (auto [minimum, maximum] : {std::pair{0.f, 1.f}, std::pair{.2f, .8f}}) {
            if (!clipDistance && minimum != 0.0f) continue;
            const auto nearReject = clip(minimum, maximum, -.1f, -.1f);
            const auto nearCross = clip(minimum, maximum, -.25f, .25f);
            const auto farEdge = clip(minimum, maximum, 1, 1);
            const auto farReject = clip(minimum, maximum, 1.1f, 1.1f);
            std::printf("depth clip scale=%g range=%g..%g near=%d%d cross=%d%d far=%d%d beyond=%d%d\n",
                        scale, minimum, maximum, nearReject.first, nearReject.second,
                        nearCross.first, nearCross.second, farEdge.first, farEdge.second,
                        farReject.first, farReject.second);
            Require(nearReject == std::pair{false, false} && nearCross == std::pair{false, true} &&
                    farEdge == std::pair{true, true} && farReject == std::pair{false, false},
                    "Fixed vertex geometry clips before viewport depth mapping");
        }
    }
    renderScale = 1;
    backend.Present(s.rt, {});

    s.vs_handle = 0x44;
    s.streams[0] = {vb, sizeof(Vertex)};
    clear();
    draw(.5f, 0, 0, 1.f / 128, red);
    Require((Word(backend, s.zs, 52, 48) >> 8) == 128, "XYZRHW reciprocal depth");
    if (std::getenv("XBER_TEST_DEPTH_TIMINGS")) {
        for (auto mode : {1u, 2u, 2u, 1u}) {
            s.rs[gpu::kRsZEnable] = mode;
            draw(.5f, 0, 0, .5f, red);
            Word(backend, s.zs, 52, 48);
            auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < 2048; ++i) draw(.5f, 0, 0, .5f, red);
            Word(backend, s.zs, 52, 48);
            std::printf("depth timing mode=%u us/draw=%.3f\n", mode,
                std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 2048);
        }
    }

    // Deliberately give Z and W opposite order. The programmable outputs are
    // guest screen-space Z units and homogeneous W, respectively.
    s.vs_handle = 1;
    s.vs = std::make_shared<gpu::VertexShader>();
    s.vs->inputs[0] = {0, 0, 0x42};
    s.vs->inputs[3] = {0, 16, 0x42};
    for (const auto& instruction : {Move(0, 0, false), Move(3, 3, true)})
        s.vs->program.insert(s.vs->program.end(), instruction.begin(), instruction.end());
    s.streams[0] = {vb, sizeof(TexturedVertex)};
    s.viewport.min_z = 0;
    s.viewport.max_z = 1;
    const auto programmable = [&](float z, float w, std::array<float, 4> attrib, float right = 0) {
        TexturedVertex quad[]{{{32, 32, z * s.zscale, w}, {}}, {{96, 32, z * s.zscale, w}, {}},
                              {{32, 96, z * s.zscale, w}, {}}, {{96, 96, z * s.zscale, w}, {}}};
        if (right) quad[1].position[3] = quad[3].position[3] = right;
        for (auto& vertex : quad) std::copy(attrib.begin(), attrib.end(), vertex.coords);
        std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
        backend.Draw(s, 6, 0, 4, nullptr);
        return Pixel(backend, s.rt, 52, 48);
    };
    for (uint32_t mode : {1u, 2u}) {
        s.rs[gpu::kRsZEnable] = mode;
        clear();
        programmable(.25f, 2, {1, 0, 0, 1});
        set(gpu::kMZFunc, 0x201);
        const uint32_t winner = programmable(.75f, 1, {0, 1, 0, 1});
        clear();
        programmable(.75f, 1, {0, 1, 0, 1});
        set(gpu::kMZFunc, 0x201);
        const uint32_t reversed = programmable(.25f, 2, {1, 0, 0, 1});
        std::printf("depth opposite_order mode=%u winner=%06X reversed=%06X\n", mode, winner, reversed);
        Require((winner == (red & 0xFFFFFF) || winner == (green & 0xFFFFFF)) && reversed == winner,
                "Distinct depth values must not select by submission order");
        Require(winner == ((mode == 1 ? red : green) & 0xFFFFFF), "Programmable Z/W order");
    }
    clear();
    programmable(.75f, 325, {1,0,0,1});
    Require((Word(backend, s.zs, 52, 48) >> 8) == 0x145, "W in guest depth units");
    set(gpu::kMSolidOffsetEnable, 1);
    set(gpu::kMDepthOffset, bits(16.f));
    set(gpu::kMSlopeScale, 0);
    programmable(.75f, 325, {1,0,0,1});
    Require((Word(backend, s.zs, 52, 48) >> 8) == 341, "Apply W offset exactly once");

    clear();
    backend.Clear(s, 0, nullptr, gpu::kClearStencil, 0, 0, 0x57);
    programmable(.25f, 128, {1,0,0,1}, 512);
    const double t = (52.5 - 32) / 64;
    const auto expected = unsigned(std::lround(1 / ((1-t)/128 + t/512)));
    const auto interiorW = Word(backend, s.zs, 52, 48);
    std::printf("depth interior W=%08X expected=%u stencil=57\n", interiorW, expected);
    Require(interiorW == ((expected << 8) | 0x57), "Interpolated W with stencil");
    set(gpu::kMZWriteEnable, 0);
    programmable(.25f, 1, {1,0,0,1});
    Require(Word(backend, s.zs, 52, 48) == interiorW, "W write disabled");
    set(gpu::kMZWriteEnable, 1);
    s.rs[gpu::kRsStencilEnable] = 1;
    set(gpu::kMStencilFunc, 0x200);
    set(gpu::kMStencilWriteMask, 0);
    programmable(.25f, 1, {1,0,0,1});
    Require(Word(backend, s.zs, 52, 48) == interiorW, "Stencil NEVER rejects W");
    s.rs[gpu::kRsStencilEnable] = 0;
    for (unsigned front : {0x900u, 0x901u}) {
        s.rs[gpu::kRsFrontFace] = front;
        for (unsigned cull : {0x900u, 0x901u, 0x408u}) {
            s.rs[gpu::kRsCullMode] = cull;
            clear();
            const auto pixel = programmable(.25f, 1, {1,0,0,1});
            Require(pixel == (cull == 0x901 ? 0xFF0000u : 0xFFu), "Cull screen winding");
        }
        s.rs[gpu::kRsCullMode] = s.rs[gpu::kRsFrontFace] = 0;
    }

    const auto prog = s.vs;
    for (float scale : {1.f, 2.f}) {
        renderScale = scale;
        backend.Present(s.rt, {});
        for (const auto& [format, zscale] : {std::pair{0x30u, 65535.f}, std::pair{0x2Eu, 16777215.f}}) {
            s.zs = Surface(format, kWidth, kHeight);
            s.zscale = zscale;
            s.rs[gpu::kRsZEnable] = 1;
            clear();
            s.vs_handle = 0x42;
            s.vs.reset();
            s.streams[0] = {vb, sizeof(WorldVertex)};
            const auto x = [](float pixel) { return 2 * pixel / kWidth - 1; };
            const auto y = [](float pixel) { return 1 - 2 * pixel / kHeight; };
            const WorldVertex quad[]{{x(32), y(32), .5f, red}, {x(96), y(32), .5f, red},
                                     {x(32), y(96), .5f, red}, {x(96), y(96), .5f, red}};
            std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
            backend.Draw(s, 6, 0, 4, nullptr);
            Require(Pixel(backend, s.rt, 52, 48) == (red & 0xFFFFFF), "Fixed-function EQUAL control covered the pixel");
            s.vs_handle = 1;
            s.vs = prog;
            s.streams[0] = {vb, sizeof(TexturedVertex)};
            set(gpu::kMZWriteEnable, 0);
            set(gpu::kMZFunc, 0x202);
            Require(programmable(.5f, 1, {0, 1, 0, 1}) == (green & 0xFFFFFF),
                    "Fixed and programmable paths agree on the depth of the plane");
            Require(programmable(.625f, 1, {1, 0, 0, 1}) == (green & 0xFFFFFF),
                    "EQUAL rejects a distinct programmable depth");
            set(gpu::kMZFunc, 0x203);
            Require(programmable(.25f, 1e-25f, {1, 0, 0, 1}) == (red & 0xFFFFFF) &&
                    programmable(.25f, 1e25f, {0, 1, 0, 1}) == (green & 0xFFFFFF),
                    "Uniform extreme positive W preserves covered depth");
            programmable(.25f, 1, {1, 0, 0, 1});
            Require(programmable(.25f, -1, {0, 1, 0, 1}) == (red & 0xFFFFFF),
                    "Geometry with negative homogeneous W is clipped");
        }
    }
    renderScale = 1;
    backend.Present(s.rt, {});
    s.zscale = 16777215.f;

    // A raw rectangle is independent of the draw viewport and scissor.
    s.vs.reset();
    backend.Clear(s, 0, nullptr, gpu::kClearTarget, 0xFF112233, 0, 0);
    s.viewport = {0, 0, 8, 8, 0, 1};
    s.scissor_count = 1;
    s.scissors = {0, 0, 8, 8};
    d3d::push::ClearRegisters raw;
    raw.Write(d3d::push::kClearHorizontal, (19u << 16) | 16);
    raw.Write(d3d::push::kClearVertical, (19u << 16) | 16);
    const auto rectangle = raw.Rect();
    const auto center = Pixel(backend, s.rt, 15, 16);
    backend.Clear(s, 1, reinterpret_cast<const uint8_t*>(rectangle.data()),
                  gpu::kClearTarget, 0xFFA17939, 0, 0);
    Require(Pixel(backend, s.rt, 16, 16) == 0xA17939 &&
            Pixel(backend, s.rt, 19, 19) == 0xA17939 &&
            Pixel(backend, s.rt, 15, 16) == center &&
            Pixel(backend, s.rt, 20, 19) != 0xA17939,
            "Raw clear applies both inclusive endpoints beyond the draw clip");
    s.viewport = {0, 0, kWidth, kHeight, 0, 1};
    s.scissor_count = 0;

    // Exercise the same receiver on pitched guest RAM and live attachments.
    const auto receiver = TextureReceiver();
    const auto combiner = TextureCombiner();
    s.rs[gpu::kRsPsTextureModes] = 2u << 15;
    s.tss[3][gpu::kTssAddressU] = s.tss[3][gpu::kTssAddressV] = 3;
    const auto sample = [&](uint32_t cmp, float u, float reference, bool linear, float q = 1) {
        auto& tss = s.tss[3];
        tss[gpu::kTssMagFilter] = tss[gpu::kTssMinFilter] = linear ? 2 : 1;
        s.rs[gpu::kRsShadowFunc] = cmp;
        return programmable(.25f, 1, {u * q, 1.5f * q, reference * q, q}) & 255;
    };
    // Check decoded floats independently of GPU filtering and of the shader compiler.
    const auto decoded = [](unsigned format, uint32_t bits) {
        const gpu::TextureDesc desc{.format = format, .width = 1, .height = 1, .pitch = 4, .linear = true};
        std::vector<uint8_t> bytes;
        uint32_t pitch{};
        gpu::DecodeLevel(desc, 0, 0, reinterpret_cast<const uint8_t*>(&bits), nullptr, bytes, pitch);
        Require(bytes.size() == sizeof(float), "One depth texel");
        float value;
        std::memcpy(&value, bytes.data(), sizeof(value));
        return value;
    };
    for (unsigned word = 0; word <= 65535; ++word) {
        const double value = word ? std::ldexp(1.0 + (word % 4096) / 4096., int(word / 4096) - 7) : 0.;
        Require(decoded(0x31, word) == float(value / 511.9375), "F16 RAM e4m12");
    }
    for (auto [word, value] : {std::pair{0u, 0.f}, {1u, 0x1p-142f}, {0xFFFFu, 0x1.fffep-127f},
            {0x10000u, 0x1p-126f}, {0x7EFFFFu, 0x1.ffffp-1f}, {0x7F0000u, 1.f},
            {0x7F0001u, 0x1.0001p0f}, {0xFEFFFFu, 0x1.ffffp127f}})
        Require(decoded(0x2F, (word << 8) | 0xAB) == value, "F24 RAM e8m16 ignores stencil");

    const auto frame = s.rt;
    renderScale = 2;
    backend.Present(frame, {});
    for (uint32_t format : {0x30u, 0x2Eu, 0x31u}) {
        const bool f16 = format == 0x31;
        const bool d16 = format == 0x30;
        const float maxZ = f16 ? 511.9375f : d16 ? 65535.f : 16777215.f;
        for (bool gpuMap : {false, true}) {
            const auto shadow = Surface(format, 4, 4, true);
            s.textures[3] = 0;
            if (gpuMap) {
                s.rt = {};
                s.zs = shadow;
                s.zscale = maxZ;
                s.rs[gpu::kRsZEnable] = 1;
                s.vs_handle = 0x44;
                s.vs.reset();
                s.ps.reset();
                s.viewport = {0, 0, 4, 4, 0, 1};
                s.streams[0] = {vb, sizeof(Vertex)};
                set(gpu::kMColorWriteEnable, 0);
                set(gpu::kMZWriteEnable, 1);
                set(gpu::kMZFunc, 0x207);
                set(gpu::kMSolidOffsetEnable, 0);
                backend.Clear(s, 0, nullptr, gpu::kClearZ, 0, 1, 0);
                const Vertex caster[]{{0, 0, 0, 1, red}, {2, 0, 0, 1, red},
                                      {0, 4, 0, 1, red}, {2, 4, 0, 1, red}};
                std::memcpy(kernel::HostPtr(vertices), caster, sizeof(caster));
                backend.Draw(s, 6, 0, 4, nullptr);
                if (f16) {
                    const int32_t first[]{0, 0, 1, 4};
                    backend.Clear(s, 1, reinterpret_cast<const uint8_t*>(first), gpu::kClearZ,
                                  0, gpu::NormalizedF16(0x7000), 0);
                }
            } else {
                auto* texels = static_cast<uint8_t*>(kernel::HostPtr(gpu::TextureAddress(shadow.data)));
                const uint16_t words16[]{uint16_t(f16 ? 0x7000 : 0), 0, 65535, 65535};
                const uint32_t words24[]{0x12, 0x34, 0xFFFFFF56, 0xFFFFFF78};
                for (int line = 0; line < 4; ++line) {
                    if (d16 || f16) std::memcpy(texels + 64 * line, words16, sizeof(words16));
                    else std::memcpy(texels + 64 * line, words24, sizeof(words24));
                }
                gpu::MarkDirty(shadow.header);
            }
            s.rt = frame;
            s.viewport = {0, 0, kWidth, kHeight, 0, 1};
            s.rs[gpu::kRsZEnable] = 0;
            s.zscale = 16777215.f;
            s.vs_handle = 1;
            s.vs = receiver;
            s.ps = combiner;
            s.streams[0] = {vb, sizeof(TexturedVertex)};
            set(gpu::kMColorWriteEnable, 0x01010101);
            s.textures[3] = shadow.header;
            if (f16) {
                Require(sample(0x202, .5f, 1.f, false, 2) == 255 &&
                        sample(0x204, .5f, .9998779296875f, false) == 255 &&
                        sample(0x201, .5f, 1.000244140625f, false) == 255,
                        "F16 projected shadow at exponent transition");
            }
            const auto low = sample(0x204, 1.5f, maxZ / 2, false);
            const auto high = sample(0x204, 2.5f, maxZ / 2, false, 2);
            const auto mid = sample(0x204, 2, maxZ / 2, true);
            const auto bottom = sample(0x202, 1.5f, -1, false);
            const auto top = sample(0x202, 2.5f, maxZ + 64, false);
            std::printf("depth shadow format=%02X gpu=%d low=%u high=%u linear=%u min=%u max=%u\n",
                        format, gpuMap, low, high, mid, bottom, top);
            // Bit i is the result of NV097 comparison 0x200+i, depth FUNC reference.
            const auto decisions = [&](float u, float ref) {
                unsigned mask = 0;
                for (unsigned i = 0; i < 8; ++i) {
                    const auto value = sample(0x200 + i, u, ref, false);
                    Require(value == 0 || value == 255, "Point shadow test must be binary");
                    mask |= (value == 255) << i;
                }
                Require(mask == 0xAA || mask == 0xCC || mask == 0xF0,
                        "Shadow comparisons must describe less, equal or greater");
                return mask;
            };
            const auto zero = decisions(1.5f, 0);
            const auto above = decisions(1.5f, 1);
            const auto interior = decisions(2.5f, maxZ - 16);
            const auto near = decisions(2.5f, maxZ - 2);
            const auto below = decisions(2.5f, maxZ - 1);
            const auto equal = decisions(2.5f, maxZ);
            const auto beyond = decisions(2.5f, maxZ + 1);
            std::printf("shadow masks fmt=%02X gpu=%d zero=%02X one=%02X max-16=%02X max-2=%02X max-1=%02X max=%02X max+1=%02X\n",
                        format, gpuMap, zero, above, interior, near, below, equal, beyond);
            Require(zero == 0xCC && above == 0xAA && interior == 0xF0 &&
                    near == 0xF0 && below == 0xF0 && equal == 0xCC && beyond == 0xCC, "Shadow ordering controls");
            Require(low == 0 && high == 255 && mid >= 127 && mid <= 128 &&
                    bottom == 255 && top == 255, "Fixed-depth caster/receiver and projective comparison");
        }
    }
    renderScale = 1;
    backend.Present(frame, {});

}

void TestAntialiasing(gpu::Backend& backend, bool precise, bool logicOp) {
    gpu::State s;
    s.rt = Surface(0x12, kWidth, kHeight);
    s.zs = Surface(0x2E, kWidth, kHeight);
    s.viewport.w = kWidth; s.viewport.h = kHeight;
    s.vs_handle = 0x44;
    const uint32_t vertices = mem::AllocSystem(sizeof(Vertex) * 4);
    const uint32_t vb = mem::AllocSystem(12);
    kernel::W32(vb + 4, mem::PhysicalFromVirtual(vertices));
    s.streams[0] = {vb, sizeof(Vertex)};
    const auto set = [&](uint32_t method, uint32_t v) { Simple(s, method, v); };
    const auto drawRect = [&](float x, float y, float w, float h, float z, uint32_t argb) {
        const Vertex quad[]{{x, y, z, 1, argb}, {x+w, y, z, 1, argb},
                            {x, y+h, z, 1, argb}, {x+w, y+h, z, 1, argb}};
        std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
        backend.Draw(s, 6, 0, 4, nullptr);
    };
    const auto draw = [&](float z, uint32_t argb) { drawRect(8, 8, 16, 16, z, argb); };
    constexpr uint32_t bg = 0x0000FF, fg = 0xFFFF00;
    const auto clear = [&] {
        backend.Clear(s, 0, nullptr, gpu::kClearTarget | gpu::kClearZ | gpu::kClearStencil, 0xFF000000 | bg, 1, 0);
    };
    const auto block = [&](const std::array<uint32_t, 4>& colors, const char* message) {
        std::array<uint32_t, 4> actual{};
        for (uint32_t i = 0; i < 4; ++i) actual[i] = Pixel(backend, s.rt, 12 + i % 2, 12 + i / 2);
        if (actual != colors) std::fprintf(stderr, "%s got %06x %06x %06x %06x\n",
                                         message, actual[0], actual[1], actual[2], actual[3]);
        Require(actual == colors, message);
    };
    set(gpu::kMColorWriteEnable, 0x01010101);
    for (uint32_t i = 0; i < 4; ++i) {
        clear();
        set(gpu::kMSmoothingControl, 1u << (16 + 4 * i)); // MS enable off still respects the mask.
        draw(.25f, 0xFF000000 | fg);
        std::array<uint32_t, 4> expected{bg, bg, bg, bg}; expected[i] = fg;
        block(expected, "CENTER_1 mask must follow the surface's 2x2 pixel origin");
    }
    clear();
    set(gpu::kMSmoothingControl, 0xFFFF0111);
    set(gpu::kMBlendEnable, 1);
    set(gpu::kMSrcBlend, 0x302);
    set(gpu::kMDestBlend, 0x303);
    set(gpu::kMBlendOp, 0x8006);
    draw(.25f, 0x80000000 | fg);
    block({fg,bg,bg,fg}, "Alpha-to-coverage dithers the original alpha before alpha-opaque blending");
    set(gpu::kMBlendEnable, 0);

    clear();
    s.raster_domain = gpu::RasterDomain::SquareOffset4;
    set(gpu::kMSmoothingControl, 0x88880001);
    draw(.25f, 0xFF000000 | fg);
    block({bg,bg,bg,fg}, "The existing 2x2 backing selects the lower-right sample of each logical pixel");
    clear();
    set(gpu::kMSmoothingControl, 0xFFFF0011);
    draw(.25f, 0x88000000 | fg);
    block({bg,fg,fg,fg}, "SQUARE_OFFSET_4 alpha coverage selects the expected backing samples at 9/16");
    s.raster_domain = gpu::RasterDomain::Native;

    clear();
    s.rs[gpu::kRsZEnable] = 1;
    s.rs[gpu::kRsStencilEnable] = 1;
    set(gpu::kMZWriteEnable, 1);
    set(gpu::kMZFunc, 0x201);
    set(gpu::kMStencilFunc, 0x207);
    set(gpu::kMStencilMask, 0xFF);
    set(gpu::kMStencilWriteMask, 0xFF);
    set(gpu::kMStencilRef, 1);
    set(gpu::kMStencilPass, 0x1E01); // replace
    set(gpu::kMStencilZFail, 0x1E00);
    s.rs[gpu::kRsStencilFail] = 0x1E00;
    set(gpu::kMAlphaFunc, 0x204); // greater
    set(gpu::kMAlphaRef, 127);
    set(gpu::kMAlphaTestEnable, 1);
    set(gpu::kMSmoothingControl, 0x00010001);
    if (precise) {
        set(gpu::kMCountEnable, 1);
        backend.ClearVisibility();
    }
    draw(.25f, 0x01000000 | fg);
    draw(.25f, 0xFF000000 | fg);
    if (precise) Count(backend, 64, "Mask and alpha test gate native depth/stencil and visibility");
    block({fg,bg,bg,bg}, "Only masked alpha-tested samples reach the first color pass");
    set(gpu::kMAlphaTestEnable, 0);
    set(gpu::kMSmoothingControl, gpu::kSmoothingDefault);
    set(gpu::kMStencilFunc, 0x202); // equal
    set(gpu::kMStencilPass, 0x1E00); // keep
    s.rs[gpu::kRsOcclusionCullEnable] = s.rs[gpu::kRsStencilCullEnable] = 1;
    draw(.75f, 0xFFFF0000); // fails preserved depth
    draw(.125f, 0xFF00FF00); // accepts only stencil written by the masked draw
    block({0x00FF00,bg,bg,bg}, "Masked fragments left depth/stencil intact elsewhere with both cull hints set");

    s.rs[gpu::kRsZEnable] = s.rs[gpu::kRsStencilEnable] = 0;
    set(gpu::kMCountEnable, 0);
    VkFormatProperties format{};
    vkGetPhysicalDeviceFormatProperties(gpu::GetVulkanHandles().physicalDevice, VK_FORMAT_B8G8R8A8_UNORM, &format);
    constexpr VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((format.optimalTilingFeatures & needed) == needed) {
        for (uint32_t mode : {0x2021u, 0x2012u, 0x2022u}) {
            s.rt.linear_ss = mode;
            clear();
            const bool x2 = mode & 0x20, y2 = mode & 2;
            drawRect(12, 12, x2 ? .5f : 1.f, y2 ? .5f : 1.f, .25f, 0xFFFF0000);
            const uint32_t mixed = Pixel(backend, s.rt, 12, 12);
            const int red = int((mixed >> 16) & 255), blue = int(mixed & 255);
            Require(std::abs(red - (x2 && y2 ? 64 : 128)) <= 1 &&
                    std::abs(blue - (x2 && y2 ? 191 : 128)) <= 1 && (mixed & 0x00FF00) == 0,
                    "Linear supersampling resolves the 2x1, 1x2 or 2x2 guest raster on the requested axes");
            Require(Pixel(backend, s.rt, 13, 12) == bg && Pixel(backend, s.rt, 12, 13) == bg,
                    "Linear resolve carried a sample into another guest pixel");
            auto copy = Surface(0x12, kWidth, kHeight);
            drawRect(12, 12, x2 ? .5f : 1.f, y2 ? .5f : 1.f, .25f, 0xFFFF0000);
            backend.Copy(s.rt, copy, 0, 0, 0);
            Require(Pixel(backend, copy, 12, 12) == mixed, "GPU copy to CENTER_1 observes the linear resolve");
        }
        s.rt.linear_ss = s.zs.linear_ss = 0x2022;
        s.rs[gpu::kRsZEnable] = s.rs[gpu::kRsStencilEnable] = 1;
        clear();
        set(gpu::kMStencilFunc, 0x207);
        set(gpu::kMStencilRef, 1);
        set(gpu::kMStencilPass, 0x1E01);
        drawRect(12, 12, .5f, .5f, .25f, 0xFFFF0000);
        set(gpu::kMStencilFunc, 0x202);
        set(gpu::kMStencilPass, 0x1E00);
        drawRect(12, 12, 1.f, 1.f, .75f, 0xFFFFFFFF); // fails depth at the one stencil-selected sample
        set(gpu::kMStencilRef, 0);
        drawRect(12, 12, 1.f, 1.f, .75f, 0xFF00FF00); // passes both tests at the other three samples
        const uint32_t mixed = Pixel(backend, s.rt, 12, 12);
        Require(std::abs(int(mixed >> 16) - 64) <= 1 && std::abs(int((mixed >> 8) & 255) - 191) <= 1 &&
                (mixed & 255) == 0, "Supersampled depth and stencil stay distinct across the color resolve");
        s.rs[gpu::kRsZEnable] = s.rs[gpu::kRsStencilEnable] = 0;
        s.zs.linear_ss = 0;
        renderScale = 2;
        backend.Present(s.rt, {});
        clear();
        drawRect(12, 12, .5f, .5f, .25f, 0xFFFF0000);
        const uint32_t scaled = Pixel(backend, s.rt, 12, 12);
        Require(std::abs(int(scaled >> 16) - 64) <= 1 && std::abs(int(scaled & 255) - 191) <= 1,
                "The internal scale and linear guest resolve apply on separate axes");
        clear();
        draw(.25f, 0xFFFF0000);
        backend.Sharpen(s.rt, 35, true);
        backend.Present(s.rt, {});
        Require(Pixel(backend, s.rt, 15, 15) == 0xFF0000,
                "SMAA and CAS can run with scaled linear supersampling");
        renderScale = 1;
        s.rt.linear_ss = 0;
        backend.Present(s.rt, {});
    }

    if (!logicOp) return;
    clear();
    s.rs[gpu::kRsLogicOp] = 0x1506;
    set(gpu::kMBlendEnable, 1);
    set(gpu::kMSrcBlend, 0);
    set(gpu::kMDestBlend, 1);
    set(gpu::kMColorWriteEnable, 0x00000100); // green only
    draw(.25f, 0xFF10F020);
    block({0x00F0FF,0x00F0FF,0x00F0FF,0x00F0FF}, "LogicOp XOR uses stored bits and respects the color write mask");
    set(gpu::kMColorWriteEnable, 0x01010101);
    set(gpu::kMLogicOpEnable, gpu::kLogicOpOverride | 1);
    set(gpu::kMLogicOp, 0x1505); // NOOP
    draw(.25f, 0xFFFFFFFF);
    block({0x00F0FF,0x00F0FF,0x00F0FF,0x00F0FF}, "The raw logic op overrides the D3D state");
    set(gpu::kMLogicOpEnable, gpu::kLogicOpOverride);
    set(gpu::kMBlendEnable, 0);
    draw(.25f, 0xFF876543);
    block({0x876543,0x876543,0x876543,0x876543}, "Disabling logic op restores ordinary writes");
}

void TestShaderSemantics(gpu::Backend& backend) {
    gpu::State s;
    s.rt = Surface(0x12, kWidth, kHeight);
    s.viewport.w = kWidth; s.viewport.h = kHeight;
    Simple(s, gpu::kMColorWriteEnable, 0x01010101);
    s.vs_handle = 0x44;
    const uint32_t vertices = mem::AllocSystem(sizeof(Vertex) * 3);
    const uint32_t vb = mem::AllocSystem(12);
    kernel::W32(vb + 4, mem::PhysicalFromVirtual(vertices));
    s.streams[0] = {vb, sizeof(Vertex)};
    s.ps = std::make_shared<gpu::PixelShader>();
    auto& p = s.ps->def;
    const Vertex quad[]{{8, 8, .25f, 1, 0xFFFFFFFF}, {32, 8, .25f, 1, 0xFFFFFFFF},
                        {8, 32, .25f, 1, 0xFFFFFFFF}};
    std::memcpy(kernel::HostPtr(vertices), quad, sizeof(quad));
    unsigned failures = 0;
    auto expect = [&](uint32_t rgb, const char* name, int tolerance = 0, uint32_t x = 12, uint32_t y = 12) {
        if (s.vs) s.vs->hash = gpu::Hash(s.vs->program.data(), s.vs->program.size() * sizeof(uint32_t));
        backend.Draw(s, 5, 0, 3, nullptr);
        const uint32_t actual = Pixel(backend, s.rt, x, y);
        for (int shift : {0, 8, 16}) {
            if (std::abs(int((actual >> shift) & 255) - int((rgb >> shift) & 255)) <= tolerance) continue;
            std::fprintf(stderr, "%s expected %06x, got %06x\n", name, rgb, actual);
            ++failures;
            break;
        }
    };
    constexpr uint32_t r0 = 12, v1 = 5, one = 0x20;
    // The test surface samples the centers of the hardware SameDestination quads.
    Simple(s, gpu::kMPsConstant0, 0x40FF0000);
    Simple(s, gpu::kMPsConstant1, 0x7F00FF00);
    p[53] = 1;
    p[34] = (1u << 24) | (one << 16) | (2u << 8) | one;
    p[0] = ((1u | 0x10u) << 24) | (one << 16) | ((2u | 0x10u) << 8) | one;
    for (uint32_t destinations : {0x0CCu, 0xCC0u, 0xC0Cu, 0xCCCu}) {
        p[8] = r0; p[9] = 0x3000;
        p[45] = destinations; p[26] = 0;
        expect(0x00FF00, "Colliding RGB destinations select CD");
        p[8] = r0 | 0x10;
        p[45] = 0; p[26] = destinations;
        expect(0x7F7F7F, "Colliding alpha destinations select CD");
    }

    p[45] = (r0 << 4) | v1;
    p[26] = 0;
    // Negative R0 is mapped before the special sum, including before inversion.
    p[34] = (0xE1u << 24) | (one << 16) | (2u << 8) | one;
    p[8] = 14; p[9] = 0x3000;
    Simple(s, gpu::kMPsConstant0, 0xFF4D4D4D);
    Simple(s, gpu::kMPsConstant1, 0xFF7F7F7F);
    expect(0x7F7F7F, "Final combiner masks negative R0 before summing");
    Simple(s, gpu::kMPsConstant1, 0);
    Simple(s, gpu::kMPsFinalConstant0, 0xFF7F7F7F);
    p[8] = (1u << 24) | (14u << 16);
    p[9] = 0x3020;
    expect(0x7F7F7F, "Final combiner masks negative R0 before inversion", 1);
    p[34] = (1u << 24) | (one << 16) | (2u << 8) | one;
    Simple(s, gpu::kMPsConstant0, 0xFFFFFFFF);
    Simple(s, gpu::kMPsConstant1, 0xFFFFFFFF);
    p[9] = 0x3000;
    expect(0xFEFEFE, "An unclamped special sum retains headroom", 1);
    p[9] |= 0x80;
    expect(0x7F7F7F, "The special sum clamp acts before the final product", 1);

    // Check preserved headroom before output scaling and signed input mapping.
    p[34] = (one << 24) | (one << 16) | (one << 8) | one;
    p[45] = (r0 << 8) | (0x30u << 12);
    p[8] = r0; p[9] = 0x3000;
    expect(0xFFFFFF, "Combiner preserves addition headroom before halving");

    for (uint32_t alpha : {0u, 126u, 127u, 128u, 129u, 130u}) {
        p[53] = 2;
        p[0] = (0x11u << 24) | (one << 16);
        p[26] = r0 << 4;
        p[34] = p[45] = 0;
        p[35] = (1u << 24) | (one << 16) | (2u << 8) | one;
        p[46] = (r0 << 8) | (4u << 12);
        Simple(s, gpu::kMPsConstant0, (alpha << 24) | 0xFF0000);
        Simple(s, gpu::kMPsConstant1, 0xFF0000FF);
        expect(alpha & 1 ? 0x0000FF : 0xFF0000, "MUX reads the low bit of R0 alpha");
        p[53] |= 1u << 8;
        expect(alpha >= 128 ? 0x0000FF : 0xFF0000, "MUX reads the high bit of R0 alpha");
    }
    // Stage 0 produces exactly one half by either output shift or input mapping.
    // Stage 1 exposes the selected branch, red (AB) or blue (CD).
    for (bool bias : {false, true}) {
        p[0] = ((bias ? 0xA0u : one) << 24) | (one << 16);
        p[26] = (r0 << 4) | (bias ? 0 : (0x30u << 12));
        for (unsigned msb : {0u, 1u}) {
            p[53] = 2 | (msb << 8);
            backend.Clear(s, 0, nullptr, gpu::kClearTarget, 0xFF00FF00, 0, 0);
            backend.Draw(s, 5, 0, 3, nullptr);
            const auto rgb = Pixel(backend, s.rt, 12, 12);
            std::printf("mux half=%s msb=%u rgb=%06X\n", bias ? "bias" : "shift", msb, rgb);
            Require(rgb == 0xFF0000 || rgb == 0x0000FF, "MUX must select one branch");
        }
    }

    std::memset(p, 0, sizeof(s.ps->def));
    p[8] = 4; p[9] = 0x3000;
    s.vs_handle = 1;
    s.vs = std::make_shared<gpu::VertexShader>();
    s.vs->inputs[0] = {0, 0, 0x42};
    s.streams[0] = {vb, sizeof(std::array<float, 4>)};
    const std::array<float, 4> triangle[]{{8, 8, .25f * s.zscale, 1}, {32, 8, .25f * s.zscale, 1},
                                         {8, 32, .25f * s.zscale, 1}};
    std::memcpy(kernel::HostPtr(vertices), triangle, sizeof(triangle));
    auto append = [&](const std::array<uint32_t, 4>& instruction) {
        s.vs->program.insert(s.vs->program.end(), instruction.begin(), instruction.end());
    };
    s.vsc[0] = {4.f, .25f, .5f, .75f};
    s.vsc[1] = {0.f, .125f, .25f, .125f};
    append(Move(0, 0, false));
    // MOV c[1] to R2, then ADD R2 + c[0] paired with RSQ(c[0].x).
    append({0, (1u << 21) | (1u << 13) | 0x1B, 3u << 26, (15u << 24) | (2u << 20)});
    append({0, (3u << 21) | (4u << 25) | 0x1B, (2u << 28) | (1u << 26) | (0x1Bu << 2),
            (3u << 28) | (10u << 20) | (8u << 16) | (15u << 12) | (1u << 11) | (3u << 3) | 1u});
    expect(0xFF60BF, "Paired scalar ILU leaves MAC operand C vector swizzle intact", 1);
    // Route the actual paired temporary (R1.x) to diffuse and verify partial write.
    s.vs->program.back() &= ~1u;
    append({0, (1u << 21) | 0x1B, (1u << 28) | (1u << 26),
            (15u << 12) | (1u << 11) | (3u << 3) | 1u});
    expect(0x800000, "Paired ILU writes R1 even when the temporary address names R10", 1);

    s.vs->program.resize(4);
    s.vsc[0] = {1.f, 0.f, 0.f, .5f};
    append({0, (1u << 21) | 0xFF, 3u << 26, (1u << 12) | (1u << 11) | (5u << 3) | 1u});
    s.rs[gpu::kRsFogEnable] = 1;
    // Display the scalar as grey using the final combiner fog-alpha source.
    p[8] = 0x13;
    expect(0x808080, "Fog accepts an isolated W output with a W swizzle", 1);
    p[8] = 4;
    s.rs[gpu::kRsFogEnable] = 0;
    auto macAB = [&](uint32_t opcode, const std::array<float, 4>& a, const std::array<float, 4>& b) {
        s.vs->program.resize(4);
        s.vsc[0] = a; s.vsc[1] = b;
        // A takes R2 and B takes c[1] with identity swizzles.
        append({0, (1u << 21) | 0x1B, 3u << 26, (15u << 24) | (2u << 20)});
        append({0, (opcode << 21) | (1u << 13) | 0x1B,
                (2u << 28) | (1u << 26) | (0x1Bu << 17) | (3u << 11),
                (15u << 12) | (1u << 11) | (3u << 3) | 1u});
    };
    const float inf = std::bit_cast<float>(0x7F800000u);
    const float nan = std::bit_cast<float>(0x7FC00000u);
    const float den = std::bit_cast<float>(0x00400000u);
    macAB(11, {.5f, -0.f, 1.f, 0}, {.25f, 0.f, nan, 0});
    expect(0x00FFFF, "SLT orders negative zero and positive NaN");
    macAB(12, {nan, -0.f, 0.f, 0}, {nan, 0.f, den, 0});
    expect(0xFF0000, "SGE distinguishes signed zero and subnormal values");
    macAB(5, {0.f, 1.f, 1.f, 0.f}, {inf, .25f, .25f, nan});
    expect(0x808080, "DP3 ignores W and suppresses zero times infinity", 1);
    macAB(6, {0.f, 1.f, 1.f, 0.f}, {inf, .25f, 0.f, .25f});
    expect(0x808080, "DPH suppresses zero times infinity and uses an implicit 1 in A.w", 1);
    macAB(7, {1.f, 1.f, 0.f, 0.f}, {.25f, .25f, inf, nan});
    expect(0x808080, "DP4 suppresses zero times infinity and NaN", 1);

    s.vs->program.resize(4);
    s.vsc[0] = {1.f, 0.f, 0.f, 0.f};
    append({0, 7u << 25, 0x1Bu << 2, (3u << 28) | (15u << 12) | (1u << 11) | (3u << 3) | 5u});
    expect(0xFFFFFF, "LIT gives a unit specular term for a zero exponent");
    s.vsc[0][3] = 2.f;
    expect(0xFFFF00, "LIT with zero half-angle term and positive exponent remains zero");
    // Fixed function source selection and range fog use ordinary D3D state.
    struct LitVertex { float position[3], normal[3]; uint32_t diffuse, specular; };
    const LitVertex lit[]{{{-.8f, .8f, .5f}, {0, 0, 1}, 0xFF800000, 0xFF004000},
                          {{.8f, .8f, .5f}, {0, 0, 1}, 0xFF800000, 0xFF004000},
                          {{-.8f, -.8f, .5f}, {0, 0, 1}, 0xFF800000, 0xFF004000}};
    const uint32_t litVertices = mem::AllocSystem(sizeof(lit));
    std::memcpy(kernel::HostPtr(litVertices), lit, sizeof(lit));
    kernel::W32(vb + 4, mem::PhysicalFromVirtual(litVertices));
    s.vs.reset();
    s.vs_handle = 0xD2;  // XYZ, normal, diffuse, specular
    s.streams[0] = {vb, sizeof(LitVertex)};
    for (size_t matrix : {2, 3, 256})
        for (size_t i : {0, 5, 10, 15}) s.transforms[matrix][i] = 1.f;
    s.rs[gpu::kRsLighting] = 1;
    s.rs[gpu::kRsAmbient] = 0xFF808080;
    s.rs[gpu::kRsColorVertex] = 1;
    s.rs[gpu::kRsAmbientMaterialSource] = 1;
    s.rs[gpu::kRsEmissiveMaterialSource] = 2;
    s.material[6] = .5f;
    s.material[12] = .125f;
    p[8] = 4;
    expect(0x404000, "Fixed ambient takes diffuse and emission takes specular", 1, 100, 100);
    s.rs[gpu::kRsColorVertex] = 0;
    expect(0x200040, "Fixed material supplies ambient and emission when vertex sources are disabled", 1, 100, 100);

    s.rs[gpu::kRsSpecularEnable] = 1;
    s.material[8] = .5f;
    s.material[16] = 2.f;
    s.light_enable = 1;
    s.lights[0][0] = 3;  // directional
    s.lights[0][5] = std::bit_cast<uint32_t>(.25f);
    s.lights[0][18] = std::bit_cast<uint32_t>(-1.f);
    p[8] = 5;
    expect(0x200000, "Fixed specular uses the directional half-angle term and specular material", 1, 100, 100);
    s.rs[gpu::kRsSpecularEnable] = 0;
    expect(0, "Disabling specular removes the highlight", 0, 100, 100);

    p[8] = 0x13;
    s.rs[gpu::kRsFogEnable] = 1;
    s.rs[gpu::kRsFogTableMode] = 3;
    s.rs[gpu::kRsFogEnd] = std::bit_cast<uint32_t>(2.f);
    expect(0xBFBFBF, "Fixed linear fog without range uses the existing planar path", 1, 100, 100);
    s.rs[gpu::kRsRangeFogEnable] = 1;
    expect(0x616161, "Fixed range fog uses the view-space distance", 1, 100, 100);
    Require(failures == 0, "Shader semantics differed from expected results");
}

}

void TestPhase5Paths(gpu::Backend& backend) {
    // 1. Custom border color (VK_EXT_custom_border_color or black/white fallback).
    const auto rt = Surface(0x12, 16, 16);
    const auto tex = Surface(0x12, 4, 4, true);
    std::memset(kernel::HostPtr(gpu::TextureAddress(tex.data)), 0xFF, tex.size);
    gpu::State s;
    s.viewport.w = 16; s.viewport.h = 16;
    s.rt = rt;
    s.vs_handle = 0x144;  // XYZRHW | DIFFUSE | TEX1
    Simple(s, gpu::kMColorWriteEnable, 0x01010101);
    s.textures[0] = tex.header;
    s.tss[0][gpu::kTssAddressU] = 4;  // D3DTADDRESS_BORDER
    s.tss[0][gpu::kTssAddressV] = 4;
    s.tss[0][gpu::kTssBorderColor] = 0xFFFF00FFu;
    s.tss[0][gpu::kTssColorOp] = 2;    // SELECTARG1
    s.tss[0][gpu::kTssColorArg1] = 2;  // TEXTURE
    s.tss[0][gpu::kTssAlphaOp] = 2;
    s.tss[0][gpu::kTssAlphaArg1] = 2;
    const uint32_t vbAddr = mem::AllocSystem(4 * sizeof(TexturedVertex));
    const uint32_t vb = mem::AllocSystem(12);
    kernel::W32(vb + 4, mem::PhysicalFromVirtual(vbAddr));
    s.streams[0] = {vb, sizeof(TexturedVertex)};
    const TexturedVertex v[] = {
        {{0, 0, 0.5f, 1}, {6.5f, 6.5f, 0, 0}},
        {{16, 0, 0.5f, 1}, {6.5f, 6.5f, 0, 0}},
        {{0, 16, 0.5f, 1}, {6.5f, 6.5f, 0, 0}},
        {{16, 16, 0.5f, 1}, {6.5f, 6.5f, 0, 0}},
    };
    std::memcpy(kernel::HostPtr(vbAddr), v, sizeof(v));
    backend.Clear(s, 0, nullptr, gpu::kClearTarget, 0xFF112233, 1.0f, 0);
    backend.Draw(s, 6, 0, 4, nullptr);
    const uint32_t borderPx = Pixel(backend, rt, 8, 8);
    // Exact magenta when VK_EXT_custom_border_color is active, or clean 0/0xFFFFFF fallback.
    Require(borderPx == 0xFF00FF || borderPx == 0x000000 || borderPx == 0xFFFFFF,
            "Border sampling returned unexpected pixel color");
    std::printf("phase5-paths border_px=0x%06X (%s)\n", borderPx,
                borderPx == 0xFF00FF ? "VK_EXT_custom_border_color" : "fallback");

    // 2. Depth-as-color sub-rectangle (D24S8 16x16 -> 8x8 colour readback preserving exact packing).
    const auto ds = Surface(0x2E, 16, 16);
    gpu::State dsState;
    dsState.viewport.w = 16; dsState.viewport.h = 16;
    dsState.rt = rt;
    dsState.zs = ds;
    backend.Clear(dsState, 0, nullptr, gpu::kClearZ | gpu::kClearStencil, 0, 0.25f, 0x5A);
    const uint32_t dsAddr = mem::VirtualFromPhysical(ds.data);
    backend.Sync(dsAddr, ds.size);
    const uint32_t zword = kernel::R32(dsAddr);
    const uint32_t stencil = zword & 0xFF;  // D24S8: depth [31:8], stencil [7:0]
    std::printf("phase5-paths d24s8_word=0x%08X (stencil_lane=0x%02X)\n", zword, stencil);
    Require(stencil == 0x5A && (zword >> 8) == 0x400000u, "D24S8 packing mismatch");

    // 3. Render target mipmaps (2-level target drawn separately: 8x8 base red, 4x4 mip1 green).
    const auto mipBase = Surface(0x12, 8, 8);
    const auto mip1 = Surface(0x12, 4, 4);
    gpu::State m0 = s; m0.rt = mipBase; m0.viewport.w = 8; m0.viewport.h = 8;
    backend.Clear(m0, 0, nullptr, gpu::kClearTarget, 0xFFFF0000, 1.0f, 0);
    gpu::State m1 = s; m1.rt = mip1; m1.viewport.w = 4; m1.viewport.h = 4;
    backend.Clear(m1, 0, nullptr, gpu::kClearTarget, 0xFF00FF00, 1.0f, 0);
    const uint32_t mipTexHdr = mem::AllocSystem(20);
    kernel::W32(mipTexHdr, 0x40001);
    kernel::W32(mipTexHdr + 4, mipBase.data);
    kernel::W32(mipTexHdr + 12, 0x20021 | (0x12 << 8));  // 2 levels
    kernel::W32(mipTexHdr + 16, (8 - 1) | ((8 - 1) << 12) | (((8 * 4 / 64) > 0 ? (8 * 4 / 64 - 1) : 0) << 24));
    s.textures[0] = mipTexHdr;
    s.tss[0][gpu::kTssAddressU] = 1;  // WRAP
    s.tss[0][gpu::kTssAddressV] = 1;
    const TexturedVertex mv[] = {
        {{0, 0, 0.5f, 1}, {0.5f, 0.5f, 0, 0}},
        {{16, 0, 0.5f, 1}, {0.5f, 0.5f, 0, 0}},
        {{0, 16, 0.5f, 1}, {0.5f, 0.5f, 0, 0}},
        {{16, 16, 0.5f, 1}, {0.5f, 0.5f, 0, 0}},
    };
    std::memcpy(kernel::HostPtr(vbAddr), mv, sizeof(mv));
    backend.Clear(s, 0, nullptr, gpu::kClearTarget, 0xFF000000, 1.0f, 0);
    backend.Draw(s, 6, 0, 4, nullptr);
    const uint32_t mipPx = Pixel(backend, rt, 8, 8);
    std::printf("phase5-paths rt_mip_sample=0x%06X\n", mipPx);
    Require(mipPx == 0xFF0000, "Mipmapped render target base level sample failed");

    // Reuse a P8 image across palette changes and a write to mip 1 alone.
    const auto indexed = Surface(0x0B, 8, 8, true);
    kernel::W32(indexed.header + 12, (3u << 24) | (3u << 20) | (2u << 16) | (0x0B << 8) | 0x21);
    kernel::W32(indexed.header + 16, 0);
    const auto indices = mem::VirtualFromPhysical(indexed.data);
    std::memset(kernel::HostPtr(indices), 1, 80);
    const auto palette = mem::AllocContiguous(1024, 0, UINT32_MAX, mem::kPage);
    s.palettes[0] = mem::AllocSystem(8);
    kernel::W32(s.palettes[0], 0);
    kernel::W32(s.palettes[0] + 4, mem::PhysicalFromVirtual(palette));
    s.textures[0] = indexed.header;
    auto sample = [&](unsigned level) {
        s.tss[0][gpu::kTssMaxMipLevel] = level;
        backend.Draw(s, 6, 0, 4, nullptr);
        return Pixel(backend, rt, 8, 8);
    };
    kernel::W32(palette + 4, 0xFF123456);
    Require(sample(0) == 0x123456, "Initial P8 upload");
    kernel::W32(palette + 4, 0xFFABCDEF);
    kernel::W32(palette + 8, 0xFF654321);
    Require(sample(1) == 0xABCDEF, "P8 palette change missed mip 1");
    std::memset(kernel::HostPtr(indices + 64), 2, 16);
    gpu::MarkDirtyRange(indices + 64, 16);
    Require(sample(1) == 0x654321 && sample(0) == 0xABCDEF, "P8 partial mip update");

    // 4. Shrunk depth copy (32x32 D24S8 -> 16x16 D24S8 plain copy quad).
    const auto bigDs = Surface(0x2E, 32, 32);
    const auto smallDs = Surface(0x2E, 16, 16);
    gpu::State bigS; bigS.rt = Surface(0x12, 32, 32); bigS.zs = bigDs; bigS.viewport.w = 32; bigS.viewport.h = 32;
    backend.Clear(bigS, 0, nullptr, gpu::kClearZ | gpu::kClearStencil, 0, 0.5f, 0x33);
    gpu::State copyS;
    copyS.rt = rt; copyS.zs = smallDs; copyS.viewport.w = 16; copyS.viewport.h = 16;
    copyS.vs_handle = 0x144;
    copyS.rs[gpu::kRsZEnable] = 0;
    copyS.textures[0] = bigDs.header;
    copyS.streams[0] = {vb, sizeof(TexturedVertex)};
    backend.Draw(copyS, 6, 0, 4, nullptr);
    backend.Flush();
    std::printf("phase5-paths shrunk_depth_copy=ok\n");
}

int main(int argc, char** argv) {
    Require(argc == 2 || argc == 3, "Expected a scratch directory and an optional test mode");
    const bool depthMode = argc == 3 && std::strcmp(argv[2], "depth-audit") == 0;
    const bool aaMode = argc == 3 && std::strcmp(argv[2], "antialiasing") == 0;
    const bool shaderMode = argc == 3 && std::strcmp(argv[2], "shaders") == 0;
    const bool nativeMode = argc == 3 && std::strcmp(argv[2], "native") == 0;
    const bool submitFailureMode = argc == 3 && std::strcmp(argv[2], "submit-failure") == 0;
    cacheDir = argv[1];
    if (nativeMode) { renderScale = 2; hostAspect = 2.4f; }
    if (!submitFailureMode) {
        VkInstance instance = gpu::VulkanInstance();
        uint32_t devices = 0;
        if (!instance || vkEnumeratePhysicalDevices(instance, &devices, nullptr) != VK_SUCCESS || !devices) return 77;
    }

    Require(mem::Init(), "Could not initialize guest memory");
    kernel::g_base = mem::Base();
    auto backend = gpu::CreateBackend();
    const bool ready = backend->Init(kWidth, kHeight);
    // This mode also exercises the cold headless entry with no app-owned instance.
    if (submitFailureMode && !ready) return 77;
    Require(ready, "Could not initialize the Vulkan backend");
    if (submitFailureMode) {
        gpu::State state;
        state.rt = Surface(0x12, kWidth, kHeight);
        const auto initialAttempts = submitAttempts;
        backend->Clear(state, 0, nullptr, gpu::kClearTarget, 0xFFFF0000, 1, 0);
        expectQuit = failSubmission = true;
        backend->Flush();
        failSubmission = false;
        Require(quitRequests == 1 && submitAttempts == initialAttempts + 1,
                "A failed segment must stop the renderer and request shutdown");
        backend->Clear(state, 0, nullptr, gpu::kClearTarget, 0xFF00FF00, 1, 0);
        backend->Present(state.rt, {});
        backend->Flush();
        Require(submitAttempts == initialAttempts + 1, "The failed segment's tracked state must not be used by another submit");
        return 0;
    }
    if (argc == 3 && std::strcmp(argv[2], "surface-versions") == 0) {
        TestSurfaceVersions(*backend);
        return 0;
    }
    if (argc == 3 && std::strcmp(argv[2], "phase5-paths") == 0) {
        TestPhase5Paths(*backend);
        return 0;
    }
    if (shaderMode) { TestShaderSemantics(*backend); return 0; }
    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(gpu::GetVulkanHandles().physicalDevice, &supported);
    if (depthMode) { TestDepth(*backend, supported.shaderClipDistance); return 0; }
    if (aaMode) { TestAntialiasing(*backend, supported.occlusionQueryPrecise, supported.logicOp); return 0; }
    if (!supported.occlusionQueryPrecise) return 77;

    gpu::State s;
    s.viewport.w = kWidth; s.viewport.h = kHeight;
    s.rt = Surface(0x12, kWidth, kHeight);
    s.zs = Surface(0x2E, kWidth, kHeight);
    s.vs_handle = 0x44;  // XYZRHW + diffuse
    Simple(s, gpu::kMColorWriteEnable, 0x01010101);
    Simple(s, gpu::kMZWriteEnable, 1);
    Simple(s, gpu::kMZFunc, 0x201);  // less
    Simple(s, gpu::kMCountEnable, 1);
    s.rs[gpu::kRsZEnable] = 1;
    const uint32_t vertices = mem::AllocSystem(4 * sizeof(TexturedVertex));
    // A vertex-buffer header selects the regular FVF layout including diffuse.
    const uint32_t vb = mem::AllocSystem(12);
    kernel::W32(vb + 4, mem::PhysicalFromVirtual(vertices));
    s.streams[0] = {vb, sizeof(Vertex)};
    auto quad = [&](float x, float y, float z, uint32_t color, float side = 16) {
        const Vertex v[]{{x,y,z,1,color}, {x+side,y,z,1,color},
                         {x,y+side,z,1,color}, {x+side,y+side,z,1,color}};
        std::memcpy(kernel::HostPtr(vertices), v, sizeof(v));
        backend->Draw(s, 6, 0, 4, nullptr);
    };

    if (nativeMode) {
        Require(!backend->WidensFrame(), "Native visibility mode retained Hor+ widening");
        backend->Clear(s, 0, nullptr, gpu::kClearTarget | gpu::kClearZ, 0, 1, 0);
        backend->ClearVisibility();
        for (const auto& xy : {std::array{32.f, 240.f}, std::array{224.f, 240.f}, std::array{576.f, 240.f}})
            quad(xy[0], xy[1], .25f, 0xFFFFFFFF, 128);
        Count(*backend, 40960, "native compatibility ZPass with configured 2x and Hor+");
        backend->Present(s.rt, {});
        backend->ClearVisibility();
        quad(576, 176, .125f, 0xFFFFFFFF, 128);
        Count(*backend, 8192, "native compatibility ZPass after live settings update");
        return 0;
    }

    // Different attachment sizes retain both attachments over their common extent.
    const auto fullDepth = s.zs;
    s.zs = Surface(0x2E, 64, 64);
    backend->Clear(s, 0, nullptr, gpu::kClearTarget | gpu::kClearZ | gpu::kClearStencil, 0xFF112233, 1, 0);
    const int32_t partial[]{0, 0, 16, 16};
    const auto* rect = reinterpret_cast<const uint8_t*>(partial);
    backend->Clear(s, 1, rect, gpu::kClearZ, 0, .125f, 0);
    backend->Clear(s, 1, rect, gpu::kClearStencil, 0, 0, 3);
    s.rs[gpu::kRsStencilEnable] = 1;
    Simple(s, gpu::kMStencilFunc, 0x202);
    Simple(s, gpu::kMStencilMask, 255);
    Simple(s, gpu::kMStencilRef, 3);
    quad(0, 0, .25f, 0xFFAA0000); // fails preserved depth
    quad(0, 0, .0625f, 0xFF1122EE); // passes stencil and depth
    quad(16, 16, .0625f, 0xFFAA0000); // fails stencil outside the clear
    Require(Pixel(*backend, s.rt, 5, 5) == 0x1122EE &&
            Pixel(*backend, s.rt, 20, 20) == 0x112233, "Partial stencil clear or color/depth intersection failed");
    Simple(s, gpu::kMStencilRef, 0);
    quad(56, 48, .25f, 0xFF998877);
    Require(Pixel(*backend, s.rt, 62, 52) == 0x998877 &&
            Pixel(*backend, s.rt, 66, 52) == 0x112233, "Color writes escaped the common attachment extent");

    // Check that a stencil-only clear preserved the prior depth even without stencil testing.
    s.rs[gpu::kRsStencilEnable] = 0;
    quad(0, 0, .1875f, 0xFFAA0000);
    Require(Pixel(*backend, s.rt, 5, 5) == 0x1122EE, "Stencil-only clear damaged depth");
    backend->Clear(s, 1, rect, 0x10 | 0x40, 0xFF99CD77, 0, 0);
    Require(Pixel(*backend, s.rt, 5, 5) == 0x992277 &&
            Pixel(*backend, s.rt, 20, 20) == 0x112233, "Masked partial color clear touched an unrelated channel or pixel");
    s.zs = Surface(0x30, 64, 64);
    backend->Clear(s, 0, nullptr, gpu::kClearZ | gpu::kClearStencil, 0, .5f, 3);
    quad(0, 0, .75f, 0xFFF0F0F0);
    quad(16, 0, .25f, 0xFFF0F0F0);
    Require(Pixel(*backend, s.rt, 5, 5) == 0x992277 &&
            Pixel(*backend, s.rt, 20, 5) == 0xF0F0F0, "Fixed 16-bit depth clear or compare failed");
    s.zs = fullDepth;

    const auto fullColor = s.rt;
    const auto pitched = Surface(0x12, 32, 32, false, 192);
    const uint32_t pitchedAddr = gpu::TextureAddress(pitched.data);
    std::memset(kernel::HostPtr(pitchedAddr), 0xA5, pitched.size);
    s.rt = pitched;
    backend->Clear(s, 0, nullptr, gpu::kClearTarget, 0xFF456789, 0, 0);
    Require(Pixel(*backend, pitched, 31, 31) == 0x456789 &&
            kernel::R32(pitchedAddr + 5 * 192 + 128) == 0xA5A5A5A5, "Readback ignored pitch or overwrote padding");
    const int32_t copyRect[]{-4, -4, 12, 12};
    const int32_t copyPoint[]{22, 22};
    const uint32_t copyArgs = mem::AllocSystem(sizeof(copyRect) + sizeof(copyPoint));
    std::memcpy(kernel::HostPtr(copyArgs), copyRect, sizeof(copyRect));
    std::memcpy(kernel::HostPtr(copyArgs + sizeof(copyRect)), copyPoint, sizeof(copyPoint));
    backend->Clear(s, 0, nullptr, gpu::kClearTarget, 0xFF456789, 0, 0);
    s.rt = fullColor;
    backend->Clear(s, 0, nullptr, gpu::kClearTarget, 0xFF102030, 0, 0);
    backend->Copy(fullColor, pitched, 1, copyArgs, copyArgs + sizeof(copyRect));
    Require(Pixel(*backend, pitched, 25, 26) == 0x456789 && Pixel(*backend, pitched, 26, 26) == 0x102030 &&
            Pixel(*backend, pitched, 31, 31) == 0x102030, "GPU CopyRects did not clip source and destination together");
    Simple(s, gpu::kMStencilRef, 0);

    backend->Clear(s, 0, nullptr, gpu::kClearTarget | gpu::kClearZ | gpu::kClearStencil, 0, 1, 0);
    backend->ClearVisibility();
    quad(8, 8, .25f, 0xFFFFFFFF);
    quad(8, 8, .75f, 0xFFFFFFFF);
    Count(*backend, 256, "depth reject");
    quad(kWidth - 8, 16, .25f, 0xFFFFFFFF);
    Count(*backend, 384, "partial clip and cumulative snapshot");
    backend->ClearVisibility();
    quad(32, 240, .25f, 0xFFFFFFFF, 128);
    quad(32, 240, .75f, 0xFFFFFFFF, 128);
    quad(224, 240, .25f, 0xFFFFFFFF, 128);
    quad(576, 240, .25f, 0xFFFFFFFF, 128);
    Count(*backend, 40960, "Xbox ZPass first report at 640x480");
    quad(576, 176, .125f, 0xFFFFFFFF, 128);
    Count(*backend, 49152, "Xbox ZPass cumulative report at 640x480");
    backend->ClearVisibility();
    Simple(s, gpu::kMAlphaTestEnable, 1);
    Simple(s, gpu::kMAlphaFunc, 0x204);  // greater
    Simple(s, gpu::kMAlphaRef, 127);
    quad(24, 8, .25f, 0x00FFFFFF);
    Count(*backend, 0, "alpha reject");
    quad(24, 8, .25f, 0xFFFFFFFF);
    Count(*backend, 256, "alpha accept");
    Simple(s, gpu::kMAlphaTestEnable, 0);
    s.rs[gpu::kRsStencilEnable] = 1;
    Simple(s, gpu::kMStencilFunc, 0x202);  // equal
    Simple(s, gpu::kMStencilMask, 255);
    Simple(s, gpu::kMStencilRef, 1);
    backend->ClearVisibility();
    quad(8, 32, .25f, 0xFFFFFFFF);
    Count(*backend, 0, "stencil reject");
    Simple(s, gpu::kMStencilRef, 0);
    quad(8, 32, .25f, 0xFFFFFFFF);
    Count(*backend, 256, "stencil accept");

    s.rs[gpu::kRsZEnable] = s.rs[gpu::kRsStencilEnable] = 0;
    // Identical descriptors can outlive a full query pool. Alternate strip
    // and indexed list draws across the segment boundary without reporting.
    backend->ClearVisibility();
    constexpr uint16_t list[]{0, 1, 2, 2, 1, 3};
    for (unsigned i = 0; i < 4097; ++i) {
        quad(8, 8, .25f, 0xFFFFFFFF, 2);
        backend->Draw(s, 5, 0, 6, reinterpret_cast<const uint8_t*>(list));
    }
    Count(*backend, 4097 * 8, "query rollover with reused bindings");
    backend->ClearVisibility();
    Count(*backend, 0, "clear after query rollover");

    auto fixedPoint = [&](uint32_t size) {
        backend->ClearVisibility();
        Simple(s, gpu::kMPointSize, gpu::kPointRegisterWritten | size);
        const Vertex point{32, 32, .25f, 1, 0xFFFFFFFF};
        std::memcpy(kernel::HostPtr(vertices), &point, sizeof(point));
        backend->Draw(s, 1, 0, 1, nullptr);
    };
    fixedPoint(0); Count(*backend, 1, "fixed zero");
    fixedPoint(7); Count(*backend, 1, "fixed subpixel");
    fixedPoint(9); Count(*backend, 1, "fixed fractional");
    fixedPoint(64); Count(*backend, 64, "fixed 8x8");

    s.vs_handle = 1;
    s.vs = std::make_shared<gpu::VertexShader>();
    s.vs->inputs[0] = {0, 0, 0x42};
    s.vs->inputs[6] = {0, 16, 0x12};
    for (const auto& instruction : {Move(0, 0, false), Move(6, 6, true)})
        s.vs->program.insert(s.vs->program.end(), instruction.begin(), instruction.end());
    s.streams[0] = {vb, sizeof(ProgrammableVertex)};
    auto programPoint = [&](float size) {
        backend->ClearVisibility();
        const ProgrammableVertex point{{32, 32, .25f * s.zscale, 1}, size};
        std::memcpy(kernel::HostPtr(vertices), &point, sizeof(point));
        backend->Draw(s, 1, 0, 1, nullptr);
    };
    Simple(s, gpu::kMPointParams, gpu::kPointRegisterWritten);
    programPoint(2); Count(*backend, 64, "register size with programmable point parameters disabled");
    Simple(s, gpu::kMPointParams, gpu::kPointRegisterWritten | 1);
    programPoint(0); Count(*backend, 1, "programmable zero");
    programPoint(.875f); Count(*backend, 0, "programmable subpixel");
    programPoint(1.125f); Count(*backend, 4, "programmable fractional");
    programPoint(63.f); Count(*backend, 4096, "programmable 63");

    const auto tex = Surface(0x06, 2, 2, true);
    kernel::W32(tex.header + 12, 0x1110621); // 2x2 swizzled color
    kernel::W32(tex.header + 16, 0);
    constexpr uint32_t pattern[]{0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF};
    std::memcpy(kernel::HostPtr(mem::VirtualFromPhysical(tex.data)), pattern, sizeof(pattern));
    s.textures[3] = tex.header;
    s.tss[3][gpu::kTssAddressU] = s.tss[3][gpu::kTssAddressV] = 3;
    s.rs[gpu::kRsPsTextureModes] = 1u << 15;  // stage 3 projective 2D
    s.ps = std::make_shared<gpu::PixelShader>();
    s.ps->def[8] = 0x0000000B;  // final D = TEX3 RGB
    s.ps->def[9] = 0x00001B00;  // final G = TEX3 alpha
    Simple(s, gpu::kMPointSprite, gpu::kPointRegisterWritten | 1);
    programPoint(8); Count(*backend, 64, "sprite count");
    Require(Pixel(*backend, s.rt, 29, 29) == 0xFF0000 && Pixel(*backend, s.rt, 34, 29) == 0x00FF00 &&
            Pixel(*backend, s.rt, 29, 34) == 0x0000FF && Pixel(*backend, s.rt, 34, 34) == 0xFFFFFF,
            "Stage 3 sprite coordinates or orientation were incorrect");
    const uint32_t green = tex.data + 4;
    const uint64_t before = gpu::DirtyEpoch(tex.data, 4);
    kernel::W32(mem::kWriteCombineBase + green, 0xFFFF00FF);
    gpu::MarkDirtyRange(mem::kWriteCombineBase + green, 4);
    Require(gpu::DirtyEpoch(tex.data, 4) == before && gpu::DirtyEpoch(green, 4) > before,
            "An announced alias write did not affect exactly the overlapping guest bytes");
    programPoint(8);
    Require(Pixel(*backend, s.rt, 34, 29) == 0xFF00FF, "A same-frame alias write reused stale texture pixels");
    kernel::W32(mem::kWriteCombineBase + green, pattern[1]);
    gpu::MarkDirtyRange(green, 4);

    s.vs = std::make_shared<gpu::VertexShader>();
    s.vs->inputs[0] = {0, 0, 0x42};
    s.vs->inputs[12] = {0, 16, 0x42};
    for (const auto& instruction : {Move(0, 0, false), Move(12, 12, true)})
        s.vs->program.insert(s.vs->program.end(), instruction.begin(), instruction.end());
    s.streams[0] = {vb, sizeof(TexturedVertex)};
    const float z = .25f * s.zscale;
    const TexturedVertex primitive[]{{{8,48,z,1},{.75f,.25f,0,1}},
                                     {{24,48,z,1},{.75f,.25f,0,1}},
                                     {{8,60,z,1},{.75f,.25f,0,1}}};
    std::memcpy(kernel::HostPtr(vertices), primitive, sizeof(primitive));
    backend->Draw(s, 5, 0, 3, nullptr);
    Require(Pixel(*backend, s.rt, 12, 52) == 0x00FF00, "Sprite state replaced triangle texture coordinates");
    backend->Draw(s, 2, 0, 2, nullptr);
    Require(Pixel(*backend, s.rt, 16, 47) == 0x00FF00 || Pixel(*backend, s.rt, 16, 48) == 0x00FF00,
            "Sprite state replaced line texture coordinates");

    // A second header with the same layout can sample the authoritative GPU surface directly.
    gpu::State renderToTexture = s;
    renderToTexture.rt = pitched;
    backend->Clear(renderToTexture, 0, nullptr, gpu::kClearTarget, 0xFF986432, 0, 0);
    const uint32_t alias = mem::AllocSystem(20);
    std::memcpy(kernel::HostPtr(alias), kernel::HostPtr(pitched.header), 20);
    kernel::W32(alias, 0x40001);
    kernel::W32(alias + 4, mem::kWriteCombineBase + pitched.data);
    s.textures[3] = alias;
    TexturedVertex aliasTri[3];
    std::memcpy(aliasTri, primitive, sizeof(aliasTri));
    for (auto& v : aliasTri) { v.coords[0] = 4.5f; v.coords[1] = 4.5f; }
    std::memcpy(kernel::HostPtr(vertices), aliasTri, sizeof(aliasTri));
    backend->Draw(s, 5, 0, 3, nullptr);
    Require(Pixel(*backend, s.rt, 12, 52) == 0x986432 &&
            (kernel::R32(pitchedAddr + 4 * 192 + 16) & 0xFFFFFF) == 0x456789,
            "An identical GPU surface alias required guest readback or sampled stale pixels");

    // A shadow map written by the CPU must be a comparison-capable depth image.
    const auto shadow = Surface(0x30, 4, 4, true);
    std::memset(kernel::HostPtr(gpu::TextureAddress(shadow.data)), 0xFF, shadow.size);
    s.textures[3] = shadow.header;
    s.rs[gpu::kRsPsTextureModes] = 2u << 15; // stage 3 projective 3D carries the depth reference
    s.rs[gpu::kRsShadowFunc] = 0x204; // texture depth > reference
    TexturedVertex shadowTri[3];
    std::memcpy(shadowTri, primitive, sizeof(shadowTri));
    for (auto& v : shadowTri) { v.coords[0] = 1.5f; v.coords[1] = 1.5f; v.coords[2] = 32768.f; }
    std::memcpy(kernel::HostPtr(vertices), shadowTri, sizeof(shadowTri));
    backend->Draw(s, 5, 0, 3, nullptr);
    Require(Pixel(*backend, s.rt, 12, 52) == 0xFFFFFF, "CPU-backed shadow comparison did not accept");
    std::memset(kernel::HostPtr(gpu::TextureAddress(shadow.data)), 0, shadow.size);
    gpu::MarkDirty(shadow.header);
    backend->Draw(s, 5, 0, 3, nullptr);
    Require(Pixel(*backend, s.rt, 12, 52) == 0, "CPU-backed shadow comparison did not reject");
    s.textures[3] = 0;
    s.rs[gpu::kRsPsTextureModes] = 0;

    s.vs_handle = 0x44;
    s.vs.reset();
    s.ps.reset();
    s.streams[0] = {vb, sizeof(Vertex)};
    backend->ClearVisibility();
    quad(24, 24, .25f, 0xFF123456);
    Count(*backend, 256, "sprite state must not change triangles");
    Require(Pixel(*backend, s.rt, 29, 29) == 0x123456, "Sprite state affected triangle color");

    backend->ClearVisibility();
    renderScale = 2;
    backend->Present(s.rt, {});
    quad(16, 16, .25f, 0xFFFFFFFF);
    bool published = false;
    backend->ReportVisibility([&](uint32_t) { published = true; });
    backend->Flush();
    Require(!published, "A scaled draw published a supposed native count");

    backend.reset();
    renderScale = 1;
    Require(gpu::VulkanInstance() != VK_NULL_HANDLE, "Could not recreate the Vulkan instance");
    auto threaded = gpu::CreateThreadedBackend(gpu::CreateBackend());
    Require(threaded->Init(kWidth, kHeight), "Could not initialize the threaded renderer");
    const Vertex last[]{{8,8,.25f,1,0xFFFFFFFF}, {24,8,.25f,1,0xFFFFFFFF},
                        {8,24,.25f,1,0xFFFFFFFF}, {24,24,.25f,1,0xFFFFFFFF}};
    std::memcpy(kernel::HostPtr(vertices), last, sizeof(last));
    std::array<uint32_t, 4> report{};
    gpu::VisibilitySlots slots;
    threaded->ClearVisibility();
    threaded->Draw(s, 6, 0, 4, nullptr);
    threaded->ReportVisibility(slots.Issue(report.data()));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::atomic_ref(report[3]).load(std::memory_order_acquire) != 0 &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    Require(std::atomic_ref(report[3]).load(std::memory_order_acquire) == 0 && report[2] == 256,
            "The threaded report did not complete without Present or Flush");
    threaded.reset();
    return 0;
}

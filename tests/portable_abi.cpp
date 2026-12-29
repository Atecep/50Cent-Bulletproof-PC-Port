#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#ifndef _WIN32
#define __declspec(x)
#endif

#define XBE_PORTABLE_FORWARD_SERVICES 1
#include "cpu/x86_ops.h"

extern const X86FuncMapping X86FuncMappings[] = {{0, nullptr}};
extern const uint32_t X86Continuations[] = {0};
extern const uint32_t X86CodeBase = 0x11000;
extern const uint32_t X86CodeEnd = 0x11010;
extern const uint32_t X86EntryPoint = 0x11000;

#include "app/portable_guest_module.cc"

namespace {
uint32_t g_last_debug_eax = 0, g_last_debug_ecx = 0;
uint32_t g_last_addr = 0, g_last_width = 0;
uint8_t* g_last_base = nullptr;
uint32_t g_void_calls = 0;
bool g_bool_result = false;

void MockIcall(X86Context&, uint8_t*, uint32_t) { std::abort(); }
void MockResume(X86Context&, uint8_t*, const X86Resume&) { std::abort(); }
void MockKernel(X86Context&, uint8_t*, uint32_t) { std::abort(); }
[[noreturn]] void MockTrap(X86Context&, uint32_t, const char*) { std::abort(); }
void MockPriv(X86Context&, uint32_t, const char*) { std::abort(); }
void MockDebug(X86Context& ctx) {
    g_last_debug_eax = ctx.eax;
    g_last_debug_ecx = ctx.ecx;
    ctx.eax = 0;
}
uint32_t MockTrace(X86Context&, uint32_t, uint32_t) { return 0; }
uint64_t MockRdtsc() { return 0x1234; }
void MockCpuid(X86Context&) {}
uint32_t MockSampleTime() { return 48000; }
uint32_t MockRead8(uint8_t* base, uint32_t addr) {
    g_last_base = base;
    g_last_addr = addr;
    g_last_width = 8;
    return 0x5Au;
}
uint32_t MockRead16(uint8_t* base, uint32_t addr) {
    g_last_base = base;
    g_last_addr = addr;
    g_last_width = 16;
    return 0xBE5Au;
}
uint32_t MockRead32(uint8_t* base, uint32_t addr) {
    g_last_base = base;
    g_last_addr = addr;
    g_last_width = 32;
    return 0x00004000u;
}
void MockHook(X86Context& ctx, uint8_t*) { ctx.eax = 0xCAFEu; }
void MockInsnVoid(X86Context& ctx, uint8_t* base) {
    ++g_void_calls;
    ctx.eax += 7;
    base[0] = 0xA5;
}
bool MockInsnBool(X86Context& ctx, uint8_t*) {
    ctx.edx = g_bool_result ? 1u : 0u;
    return g_bool_result;
}

std::string ReadFile(const std::string& path) {
    std::ifstream in(path);
    assert(in && "could not open source file for ABI consistency check");
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void CheckBridgeOrder(const std::string& bridge, size_t start) {
    const size_t pos = bridge.find("PortableGuestServices services{", start);
    assert(pos != std::string::npos);
    const char* ordered[] = {
        "x86_icall", "x86_resume", "x86_kernel", "x86_trap", "x86_priv",
        "x86_debug_service", "x86_trace", "x86_rdtsc", "x86_cpuid",
        "apu::SampleTime", "apu::ReadMmio8", "apu::ReadMmio16", "apu::ReadMmio32",
        "hooks", "sizeof(hooks) / sizeof(*hooks)",
        "insn_void_hooks", "insn_bool_hooks", "XBE_INSN_HOOK_HASH",
    };
    size_t cursor = pos;
    for (const char* token : ordered) {
        if (start != 0 && (std::string(token) == "hooks" || std::string(token) == "sizeof(hooks) / sizeof(*hooks)"))
            continue;
        const size_t next = bridge.find(token, cursor);
        assert(next != std::string::npos);
        cursor = next + 1;
    }
}
}  // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string sdk = argv[1];
    static_assert(kPortableGuestAbi == 4);

    X86Func* const hooks[] = {MockHook};
    const X86InsnHookVoid void_hooks[] = {MockInsnVoid, nullptr};
    const X86InsnHookBool bool_hooks[] = {MockInsnBool, nullptr};
    const X86InsnHookVoid null_void_hooks[] = {nullptr};
    const X86InsnHookBool null_bool_hooks[] = {nullptr};

    const PortableGuestServices good{
        MockIcall, MockResume, MockKernel, MockTrap, MockPriv, MockDebug,
        MockTrace, MockRdtsc, MockCpuid, MockSampleTime,
        MockRead8, MockRead16, MockRead32,
        hooks, 1,
        void_hooks, 1,
        bool_hooks, 1,
        uint64_t(XBE_INSN_HOOK_HASH),
    };
    PortableGuestImage img{};

    // Reject legacy ABI versions and malformed bindings.
    assert(!XbeBindGuest(2, &good, &img));
    assert(!XbeBindGuest(3, &good, &img));
    assert(!XbeBindGuest(4, nullptr, &img));
    assert(!XbeBindGuest(4, &good, nullptr));

    auto bad = good;
    bad.hook_count = 0;
    assert(!XbeBindGuest(4, &bad, &img));

    bad = good;
    bad.insn_void_hook_count = 0;
    assert(!XbeBindGuest(4, &bad, &img));

    bad = good;
    bad.insn_bool_hook_count = 0;
    assert(!XbeBindGuest(4, &bad, &img));

    bad = good;
    bad.insn_hook_hash ^= 1u;
    assert(!XbeBindGuest(4, &bad, &img));

    bad = good;
    bad.insn_void_hooks = null_void_hooks;
    assert(!XbeBindGuest(4, &bad, &img));

    bad = good;
    bad.insn_bool_hooks = null_bool_hooks;
    assert(!XbeBindGuest(4, &bad, &img));

    bad = good;
    bad.read_mmio32 = nullptr;
    assert(!XbeBindGuest(4, &bad, &img));

    // Accept valid ABI 4 binding.
    assert(XbeBindGuest(4, &good, &img));
    assert(img.code_base == X86CodeBase && img.code_end == X86CodeEnd && img.entry_point == X86EntryPoint);

    uint8_t dummy[16] = {};
    assert(apu::SampleTime() == 48000);
    assert(apu::ReadMmio8(dummy, 0xFE801100u) == 0x5Au && g_last_base == dummy && g_last_addr == 0xFE801100u && g_last_width == 8);
    assert(apu::ReadMmio16(dummy, 0xFE801102u) == 0xBE5Au && g_last_addr == 0xFE801102u && g_last_width == 16);
    assert(apu::ReadMmio32(dummy, 0xFE820010u) == 0x00004000u && g_last_addr == 0xFE820010u && g_last_width == 32);

    X86Context ctx{};
    ctx.eax = 1;
    ctx.ecx = 0x10020u;
    x86_debug_service(ctx);
    assert(g_last_debug_eax == 1 && g_last_debug_ecx == 0x10020u && ctx.eax == 0);

    sub_00011000(ctx, dummy);
    assert(ctx.eax == 0xCAFEu);

    TestInsnVoid(ctx, dummy);
    assert(g_void_calls == 1 && ctx.eax == 0xCAFEu + 7 && dummy[0] == 0xA5);

    g_bool_result = false;
    assert(!TestInsnBool(ctx, dummy) && ctx.edx == 0u);
    g_bool_result = true;
    assert(TestInsnBool(ctx, dummy) && ctx.edx == 1u);

    bool unwound = false;
    try {
        XbeProbeGuest([] { throw X86Resume{kPortableGuestAbi, 0}; });
    } catch (const X86Resume& r) {
        unwound = (r.target == kPortableGuestAbi && r.esp == 1);
    }
    assert(unwound);

    const std::string bridge = ReadFile(sdk + "/cmake/GuestBridge.cmake");
    CheckBridgeOrder(bridge, 0);
    const size_t linux_pos = bridge.find("return()\nendif()");
    assert(linux_pos != std::string::npos);
    CheckBridgeOrder(bridge, linux_pos);

    const std::string host = ReadFile(sdk + "/runtime/app/portable_guest.cc");
    assert(host.find("bulletproof-guest-elf-v2") == std::string::npos);
    assert(host.find("\"bulletproof-guest-elf-v\" + std::to_string(kPortableGuestAbi)") != std::string::npos);
    assert(host.find("\"bulletproof-guest-pe-msvc-x64-v\" + std::to_string(kPortableGuestAbi)") != std::string::npos);

    std::cout << "PASS: portable ABI 4, v2/v3 rejection, insn hook tables, hash/null checks and bridge order\n";
}

// Compiled locally into guest.dll / guest.so, outside the host target.
#include "app/portable_guest_abi.h"

#ifdef _WIN32
#define XBE_GUEST_EXPORT extern "C" __declspec(dllexport)
#define XBE_INSN_HOOK_VISIBILITY
#define XBE_PORTABLE_FORWARD_SERVICES 1
#else
#define XBE_GUEST_EXPORT extern "C" __attribute__((visibility("default")))
#define XBE_INSN_HOOK_VISIBILITY __attribute__((visibility("hidden")))
#endif

namespace {
const PortableGuestServices* host = nullptr;

#ifdef XBE_PORTABLE_FORWARD_SERVICES
enum Hook {
#define XBE_GUEST_HOOK(name) Hook_##name,
#include "guest_hook_list.inc"
#undef XBE_GUEST_HOOK
    HookCount
};
#endif

enum InsnVoidHook {
#define XBE_INSN_HOOK_VOID(name) InsnVoid_##name,
#include "insn_hooks.inc"
#undef XBE_INSN_HOOK_VOID
#undef XBE_INSN_HOOK_BOOL
    InsnVoidHookCount
};

enum InsnBoolHook {
#define XBE_INSN_HOOK_BOOL(name) InsnBool_##name,
#include "insn_hooks.inc"
#undef XBE_INSN_HOOK_VOID
#undef XBE_INSN_HOOK_BOOL
    InsnBoolHookCount
};

template <typename Fn>
bool ValidHookTable(const Fn* table, uint32_t got, uint32_t expected) {
    if (got != expected) return false;
    if (expected == 0) return true;
    if (!table) return false;
    for (uint32_t i = 0; i < expected; ++i)
        if (!table[i]) return false;
    return true;
}
}  // namespace

#define XBE_INSN_HOOK_VOID(name) \
    XBE_INSN_HOOK_VISIBILITY void name(X86Context& ctx, uint8_t* base) { host->insn_void_hooks[InsnVoid_##name](ctx, base); }
#define XBE_INSN_HOOK_BOOL(name) \
    XBE_INSN_HOOK_VISIBILITY bool name(X86Context& ctx, uint8_t* base) { return host->insn_bool_hooks[InsnBool_##name](ctx, base); }
#include "insn_hooks.inc"
#undef XBE_INSN_HOOK_VOID
#undef XBE_INSN_HOOK_BOOL

#ifdef XBE_PORTABLE_FORWARD_SERVICES
#define XBE_GUEST_HOOK(name) X86_FUNC(name) { host->hooks[Hook_##name](ctx, base); }
#include "guest_hook_list.inc"
#undef XBE_GUEST_HOOK

void x86_icall(X86Context& ctx, uint8_t* base, uint32_t target) { host->icall(ctx, base, target); }
void x86_resume(X86Context& ctx, uint8_t* base, const X86Resume& r) { host->resume(ctx, base, r); }
void x86_kernel(X86Context& ctx, uint8_t* base, uint32_t ordinal) { host->kernel(ctx, base, ordinal); }
[[noreturn]] void x86_trap(X86Context& ctx, uint32_t va, const char* what) {
    host->trap(ctx, va, what);
    __builtin_unreachable();
}
void x86_priv(X86Context& ctx, uint32_t va, const char* what) { host->priv(ctx, va, what); }
void x86_debug_service(X86Context& ctx) { host->debug_service(ctx); }
uint32_t x86_trace(X86Context& ctx, uint32_t va, uint32_t ret) { return host->trace(ctx, va, ret); }
uint64_t x86_rdtsc() { return host->rdtsc(); }
void x86_cpuid(X86Context& ctx) { host->cpuid(ctx); }
uint32_t apu::SampleTime() { return host->sample_time(); }
uint32_t apu::ReadMmio8(uint8_t* base, uint32_t address) { return host->read_mmio8(base, address); }
uint32_t apu::ReadMmio16(uint8_t* base, uint32_t address) { return host->read_mmio16(base, address); }
uint32_t apu::ReadMmio32(uint8_t* base, uint32_t address) { return host->read_mmio32(base, address); }
#endif

XBE_GUEST_EXPORT bool XbeBindGuest(
    uint32_t version, const PortableGuestServices* services, PortableGuestImage* image) {
    if (version != kPortableGuestAbi || !services || !image) return false;
#ifdef XBE_PORTABLE_FORWARD_SERVICES
    if (!services->icall || !services->resume || !services->kernel || !services->trap ||
        !services->priv || !services->debug_service || !services->trace || !services->rdtsc ||
        !services->cpuid || !services->sample_time || !services->read_mmio8 ||
        !services->read_mmio16 || !services->read_mmio32)
        return false;
    if (!ValidHookTable(services->hooks, services->hook_count, HookCount)) return false;
#endif
    if (services->insn_hook_hash != uint64_t(XBE_INSN_HOOK_HASH)) return false;
    if (!ValidHookTable(services->insn_void_hooks, services->insn_void_hook_count, InsnVoidHookCount)) return false;
    if (!ValidHookTable(services->insn_bool_hooks, services->insn_bool_hook_count, InsnBoolHookCount)) return false;
    host = services;
    *image = {X86FuncMappings, X86Continuations, X86CodeBase, X86CodeEnd, X86EntryPoint};
    return true;
}

XBE_GUEST_EXPORT bool XbeProbeGuest(void (*raise)()) {
    volatile bool unwound = false;
    try {
        struct Guard {
            volatile bool& unwound;
            ~Guard() { unwound = true; }
        } guard{unwound};
        raise();
    } catch (const X86Resume& resume) {
        if (unwound && resume.target == kPortableGuestAbi) throw X86Resume{resume.target, 1};
    }
    return false;
}

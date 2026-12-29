#pragma once

#include "cpu/x86_ops.h"

using X86InsnHookVoid = void (*)(X86Context&, uint8_t*);
using X86InsnHookBool = bool (*)(X86Context&, uint8_t*);

// Both sides share the same host/guest C++ ABI (ELF x86-64 on Linux, Clang Windows x64 MSVC ABI on Windows).
struct PortableGuestServices {
    decltype(&x86_icall) icall;
    decltype(&x86_resume) resume;
    decltype(&x86_kernel) kernel;
    decltype(&x86_trap) trap;
    decltype(&x86_priv) priv;
    decltype(&x86_debug_service) debug_service;
    decltype(&x86_trace) trace;
    decltype(&x86_rdtsc) rdtsc;
    decltype(&x86_cpuid) cpuid;
    decltype(&apu::SampleTime) sample_time;
    decltype(&apu::ReadMmio8) read_mmio8;
    decltype(&apu::ReadMmio16) read_mmio16;
    decltype(&apu::ReadMmio32) read_mmio32;
    X86Func* const* hooks;                   // guest function overrides (sub_*); nullptr/0 on Linux
    uint32_t hook_count;
    const X86InsnHookVoid* insn_void_hooks;  // [[hook]] void callbacks
    uint32_t insn_void_hook_count;
    const X86InsnHookBool* insn_bool_hooks;  // [[hook]] bool callbacks
    uint32_t insn_bool_hook_count;
    uint64_t insn_hook_hash;                 // deterministic signature digest of sorted (name, void/bool)
};

struct PortableGuestImage {
    const X86FuncMapping* mappings;
    const uint32_t* continuations;
    uint32_t code_base, code_end, entry_point;
};

using PortableGuestBind = bool(uint32_t, const PortableGuestServices*, PortableGuestImage*);
using PortableGuestProbe = bool(void (*)());
inline constexpr uint32_t kPortableGuestAbi = 4;

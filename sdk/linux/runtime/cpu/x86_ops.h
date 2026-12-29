#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

#include "x86_context.h"
#include "audio/apu_clock.h"
#include "audio/apu_window.h"

typedef uint16_t __attribute__((aligned(1), may_alias)) x86_u16u;
typedef uint32_t __attribute__((aligned(1), may_alias)) x86_u32u;
typedef uint64_t __attribute__((aligned(1), may_alias)) x86_u64u;
typedef float __attribute__((aligned(1), may_alias)) x86_f32u;
typedef double __attribute__((aligned(1), may_alias)) x86_f64u;

#define X86_MEM8(a) (*(uint8_t*)(base + (uint32_t)(a)))
#define X86_MEM16(a) (*(x86_u16u*)(base + (uint32_t)(a)))
#define X86_MEM32(a) (*(x86_u32u*)(base + (uint32_t)(a)))
#define X86_MEM64(a) (*(x86_u64u*)(base + (uint32_t)(a)))
#define X86_MEMF32(a) (*(x86_f32u*)(base + (uint32_t)(a)))
#define X86_MEMF64(a) (*(x86_f64u*)(base + (uint32_t)(a)))
#define X86_PTR(T, a) ((T*)(base + (uint32_t)(a)))

// Reads inside the emulated hardware windows route to the apu::ReadMmio*() helpers, which serve the
// implemented registers by value and read the rest from the committed window RAM; addresses outside them
// remain protected. Generated code routes every 8-, 16- and 32-bit memory read through these helpers so no
// access width can bypass the register rules. Stores and read/modify/write lvalues keep their raw path.
inline uint32_t x86_read32(uint8_t* base, uint32_t address) {
    if (__builtin_expect(address - apu::kInterceptBase < apu::kInterceptEnd - apu::kInterceptBase, 0)) {
        return apu::ReadMmio32(base, address);
    }
    return X86_MEM32(address);
}

inline uint32_t x86_read8(uint8_t* base, uint32_t address) {
    if (__builtin_expect(address - apu::kInterceptBase < apu::kInterceptEnd - apu::kInterceptBase, 0)) {
        return apu::ReadMmio8(base, address);
    }
    return X86_MEM8(address);
}

inline uint32_t x86_read16(uint8_t* base, uint32_t address) {
    if (__builtin_expect(address - apu::kInterceptBase < apu::kInterceptEnd - apu::kInterceptBase, 0)) {
        return apu::ReadMmio16(base, address);
    }
    return X86_MEM16(address);
}

#define X86_FUNC(name) extern "C" void name(X86Context& __restrict ctx, uint8_t* base)
#define X86_EXTERN_FUNC(name) extern "C" void name(X86Context& __restrict ctx, uint8_t* base)
#define X86_WEAK_FUNC(name, impl) \
    extern "C" __attribute__((weak, noinline)) void name(X86Context& __restrict ctx, uint8_t* base) { impl(ctx, base); }
// [xbe] trace: logs the caller and arguments on entry, eax on return
#define X86_TRACED_FUNC(name, impl, va)                                                                    \
    extern "C" __attribute__((weak, noinline)) void name(X86Context& __restrict ctx, uint8_t* base) {      \
        uint32_t x86_ret = x86_trace(ctx, va, 0);                                                         \
        impl(ctx, base);                                                                                  \
        x86_trace(ctx, va, x86_ret);                                                                      \
    }

#define X86_PUSH32(v)            \
    do {                         \
        uint32_t _v = (v);       \
        ctx.esp -= 4;            \
        X86_MEM32(ctx.esp) = _v; \
    } while (0)

#define X86_SAVE_FLAGS() (ctx.cf = cf, ctx.zf = zf, ctx.sf = sf, ctx.of = of, ctx.pf = pf)
#define X86_LOAD_FLAGS() uint32_t cf = ctx.cf, zf = ctx.zf, sf = ctx.sf, of = ctx.of, pf = ctx.pf
#define X86_BARRIER() __asm__ volatile("" ::: "memory")
#define X86_PARITY(r) ((uint32_t)(__builtin_parity((uint32_t)(r)&0xFF) ^ 1))

#define X87_ST(i) ctx.st[(ctx.top + (i)) & 7]

// runtime services, implemented in src/cpu/dispatch.cpp
void x86_icall(X86Context& ctx, uint8_t* base, uint32_t target);
// a jump to a C++ catch continuation unwinds the host stack to the frame that resumes there (esp as the CRT set it)
struct X86Resume {
    uint32_t target, esp;
};
void x86_resume(X86Context& ctx, uint8_t* base, const X86Resume& r);
void x86_kernel(X86Context& ctx, uint8_t* base, uint32_t ordinal);
[[noreturn]] void x86_trap(X86Context& ctx, uint32_t va, const char* what);
void x86_priv(X86Context& ctx, uint32_t va, const char* what);
// int 0x2D, the kernel's debug service: eax 1 prints the ANSI_STRING at ecx
void x86_debug_service(X86Context& ctx);
uint32_t x86_trace(X86Context& ctx, uint32_t va, uint32_t ret);  // ret 0 on entry, returns the return address
uint64_t x86_rdtsc();
void x86_cpuid(X86Context& ctx);

[[noreturn]] inline void x86_divide_error(X86Context& ctx, uint8_t* base, uint32_t va) {
    // Deliver vector 0 via the guest's existing SEH dispatcher. A CRT
    // handler can unwind to a recompiled continuation through X86Resume.
    const uint32_t esp = ctx.esp;
    ctx.esp -= 80;
    const uint32_t record = ctx.esp;
    std::memset(base + record, 0, 80);
    X86_MEM32(record) = 0xC0000094u;  // STATUS_INTEGER_DIVIDE_BY_ZERO, x86 #DE
    X86_MEM32(record + 12) = va;
    X86_PUSH32(record);
    X86_PUSH32(va);
    x86_kernel(ctx, base, 302);  // RtlRaiseException
    ctx.esp = esp;
    x86_trap(ctx, va, "divide error: handler returned without an unwind");
}

inline void x87_push(X86Context& ctx, double v) {
    ctx.top = (ctx.top - 1) & 7;
    ctx.st[ctx.top] = v;
    ctx.fpuOccupied |= 1u << ctx.top;
    ctx.fpuRawValid &= ~(1u << ctx.top);
}
inline void x87_pop(X86Context& ctx) {
    ctx.fpuOccupied &= ~(1u << ctx.top);
    ctx.top = (ctx.top + 1) & 7;
}

// precision control: results round to 24 bits when the control word asks for it
inline double x87_prec(X86Context& ctx, double v) { return (ctx.fcw & 0x300) ? v : double(float(v)); }

// C0 bit 8, C2 bit 10, C3 bit 14
inline void x87_compare(X86Context& ctx, double a, double b) {
    uint16_t c;
    if (std::isnan(a) || std::isnan(b)) c = 0x4500;
    else if (a > b) c = 0;
    else if (a < b) c = 0x0100;
    else c = 0x4000;
    ctx.fsw = uint16_t((ctx.fsw & ~0x4500) | c);
}

// TOP lives in status word bits 11 to 13
inline uint16_t x87_status(X86Context& ctx) { return uint16_t((ctx.fsw & ~0x3800) | ((ctx.top & 7) << 11)); }

inline double x87_round(X86Context& ctx, double v) {
    switch ((ctx.fcw >> 10) & 3) {  // control word RC field
        case 0: return std::nearbyint(v);
        case 1: return std::floor(v);
        case 2: return std::ceil(v);
        default: return std::trunc(v);
    }
}

// out of range gives the integer indefinite value, as the FPU does
inline int32_t x87_to_i32(X86Context& ctx, double v) {
    double r = x87_round(ctx, v);
    if (!(r >= -2147483648.0 && r <= 2147483647.0)) return INT32_MIN;
    return int32_t(r);
}
inline int16_t x87_to_i16(X86Context& ctx, double v) {
    double r = x87_round(ctx, v);
    if (!(r >= -32768.0 && r <= 32767.0)) return INT16_MIN;
    return int16_t(r);
}
inline int64_t x87_to_i64(X86Context& ctx, double v) {
    double r = x87_round(ctx, v);
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) return INT64_MIN;
    return int64_t(r);
}

inline double x87_load80(const uint8_t* p) {
    uint64_t mant;
    uint16_t se;
    std::memcpy(&mant, p, 8);
    std::memcpy(&se, p + 8, 2);
    int sign = se >> 15;
    int exp = se & 0x7FFF;
    double v;
    if (exp == 0 && mant == 0) v = 0.0;
    else if (exp == 0x7FFF) v = (mant << 1) ? NAN : INFINITY;
    else v = std::ldexp(double(mant), exp - 16383 - 63);
    return sign ? -v : v;
}

inline void x87_store80(uint8_t* p, double v) {
    uint64_t mant = 0;
    uint16_t se = std::signbit(v) ? 0x8000 : 0;
    double a = std::fabs(v);
    if (std::isnan(v)) {
        se |= 0x7FFF;
        mant = 0xC000000000000000ull;
    } else if (std::isinf(v)) {
        se |= 0x7FFF;
        mant = 0x8000000000000000ull;
    } else if (a != 0.0) {
        int e;
        double m = std::frexp(a, &e);  // a = m * 2^e, m in [0.5,1)
        mant = uint64_t(std::ldexp(m, 64));
        se |= uint16_t(e - 1 + 16383);
    }
    std::memcpy(p, &mant, 8);
    std::memcpy(p + 8, &se, 2);
}

// Physical registers back both MMX and x87. Retain the original binary80
// representation across context switches while arithmetic uses double.
inline void x87_get(X86Context& c, unsigned i, uint8_t* p) {
    if ((c.fpuRawValid & (1u << i)) && !__builtin_memcmp(&c.st[i], &c.fpuSnapshot[i], 8))
        std::memcpy(p, c.fpuRaw[i], 10);
    else x87_store80(p, c.st[i]);
}

inline void x87_put(X86Context& c, unsigned i, const uint8_t* p) {
    std::memcpy(c.fpuRaw[i], p, 10);
    std::memcpy(&c.mm[i], p, 8);
    c.fpuSnapshot[i] = c.st[i] = x87_load80(p);
    c.fpuRawValid |= 1u << i;
}

inline void x87_move(X86Context& c, unsigned dst, unsigned src, bool exchange = false) {
    uint8_t from[10], to[10];
    x87_get(c, src, from);
    if (exchange) {
        x87_get(c, dst, to);
        x87_put(c, src, to);
    }
    x87_put(c, dst, from);
    c.fpuOccupied |= 1u << dst;
}

inline void x86_mmx_read(X86Context& c, unsigned i) {
    uint8_t raw[10];
    x87_get(c, i, raw);
    std::memcpy(&c.mm[i], raw, 8);
}
inline void x86_mmx_write(X86Context& c, unsigned i) {
    uint8_t raw[10];
    std::memcpy(raw, &c.mm[i], 8);
    raw[8] = raw[9] = 0xff;
    x87_put(c, i, raw);
}

inline void x87_init(X86Context& c) {
    c.fcw = 0x37f;
    c.fsw = c.top = c.fpuOccupied = 0;
    c.fpuIp = c.fpuData = c.fpuCs = c.fpuDs = c.fpuOpcode = 0;
}

inline uint16_t x87_tags(X86Context& c) {
    uint16_t tags = 0;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned tag = 3;
        if (c.fpuOccupied & (1u << i)) {
            uint8_t raw[10];
            x87_get(c, i, raw);
            uint64_t mant;
            std::memcpy(&mant, raw, 8);
            unsigned exp = raw[8] | ((raw[9] & 127u) << 8);
            tag = !exp && !mant ? 1 : (!exp || exp == 32767 || !(mant >> 63)) ? 2 : 0;
        }
        tags |= tag << (2 * i);
    }
    return tags;
}

// IA-32 protected-mode environments. Tags are physical, data slots logical.
inline void x87_environment(X86Context& c, uint8_t* base, bool small, bool load, bool full) {
    const unsigned step = small ? 2 : 4;
    if (load) {
        c.fcw = X86_MEM16(0);
        c.fsw = X86_MEM16(step);
        c.top = (c.fsw >> 11) & 7;
        unsigned tags = X86_MEM16(step * 2);
        c.fpuOccupied = 0;
        for (unsigned i = 0; i < 8; ++i)
            if (((tags >> (2 * i)) & 3) != 3) c.fpuOccupied |= 1u << i;
        c.fpuIp = small ? X86_MEM16(6) : X86_MEM32(12);
        c.fpuCs = X86_MEM16(step * 4);
        c.fpuOpcode = small ? 0 : X86_MEM16(18) & 2047;
        c.fpuData = small ? X86_MEM16(10) : X86_MEM32(20);
        c.fpuDs = X86_MEM16(step * 6);
    } else {
        std::memset(base, 0xff, step * 7);
        X86_MEM16(0) = c.fcw;
        X86_MEM16(step) = x87_status(c);
        X86_MEM16(step * 2) = x87_tags(c);
        if (small) {
            X86_MEM16(6) = c.fpuIp;
            X86_MEM16(10) = c.fpuData;
        } else {
            X86_MEM32(12) = c.fpuIp;
            X86_MEM16(18) = c.fpuOpcode;
            X86_MEM32(20) = c.fpuData;
        }
        X86_MEM16(step * 4) = c.fpuCs;
        X86_MEM16(step * 6) = c.fpuDs;
        c.fcw |= 63;
    }
    if (!full) return;
    for (unsigned i = 0; i < 8; ++i) {
        auto p = base + step * 7 + i * 10;
        if (load) x87_put(c, (c.top + i) & 7, p);
        else x87_get(c, (c.top + i) & 7, p);
    }
    if (!load) x87_init(c);
}

inline void x86_fxstate(X86Context& c, uint8_t* base, uint32_t ea, uint32_t va, bool load) {
    constexpr uint32_t mask = 0xffbf; // SSE without DAZ
    if (ea & 15) x86_trap(c, va, "unaligned FX state");
    base += ea;
    if (load) {
        if (X86_MEM32(24) & ~mask) x86_trap(c, va, "reserved MXCSR bits");
        c.fcw = X86_MEM16(0);
        c.fsw = X86_MEM16(2);
        c.top = (c.fsw >> 11) & 7;
        c.fpuOccupied = base[4];
        c.fpuOpcode = X86_MEM16(6) & 2047;
        c.fpuIp = X86_MEM32(8);
        c.fpuCs = X86_MEM16(12);
        c.fpuData = X86_MEM32(16);
        c.fpuDs = X86_MEM16(20);
        c.mxcsr = X86_MEM32(24);
        std::memcpy(c.xmm, base + 160, sizeof c.xmm);
    } else {
        X86_MEM16(0) = c.fcw;
        X86_MEM16(2) = x87_status(c);
        base[4] = c.fpuOccupied;
        X86_MEM16(6) = c.fpuOpcode;
        X86_MEM32(8) = c.fpuIp;
        X86_MEM16(12) = c.fpuCs;
        X86_MEM32(16) = c.fpuData;
        X86_MEM16(20) = c.fpuDs;
        X86_MEM32(24) = c.mxcsr;
        X86_MEM32(28) = mask;
        std::memcpy(base + 160, c.xmm, sizeof c.xmm);
    }
    for (unsigned i = 0; i < 8; ++i) {
        auto p = base + 32 + 16 * i;
        if (load) x87_put(c, (c.top + i) & 7, p);
        else x87_get(c, (c.top + i) & 7, p);
    }
}

inline uint32_t x87_examine(X86Context& ctx) {
    // FXAM class into C3 C2 C0, C1 = sign
    double v = X87_ST(0);
    uint16_t c;
    if (!(ctx.fpuOccupied & (1u << ctx.top))) c = 0x4100;
    else if (std::isnan(v)) c = 0x0100;
    else if (std::isinf(v)) c = 0x0500;
    else if (v == 0.0) c = 0x4000;
    else if (std::fpclassify(v) == FP_SUBNORMAL) c = 0x4400;
    else c = 0x0400;
    if (std::signbit(v)) c |= 0x0200;
    ctx.fsw = uint16_t((ctx.fsw & ~0x4700) | c);
    return 0;
}

inline float sse_min(float a, float b) { return a < b ? a : b; }
inline float sse_max(float a, float b) { return a > b ? a : b; }

inline uint32_t sse_cmp(float a, float b, int pred) {
    bool r;
    switch (pred & 7) {
        case 0: r = a == b; break;
        case 1: r = a < b; break;
        case 2: r = a <= b; break;
        case 3: r = std::isnan(a) || std::isnan(b); break;
        case 4: r = !(a == b); break;
        case 5: r = !(a < b); break;
        case 6: r = !(a <= b); break;
        default: r = !(std::isnan(a) || std::isnan(b)); break;
    }
    return r ? 0xFFFFFFFFu : 0u;
}

inline int32_t sse_cvt(float v) {
    float r = std::nearbyint(v);
    if (!(r >= -2147483648.0f && r < 2147483648.0f)) return INT32_MIN;
    return int32_t(r);
}
inline int32_t sse_cvtt(float v) {
    if (!(v >= -2147483648.0f && v < 2147483648.0f)) return INT32_MIN;
    return int32_t(v);
}

template <typename T>
constexpr T sat(int64_t v) {
    constexpr int64_t lo = std::numeric_limits<T>::min(), hi = std::numeric_limits<T>::max();
    return T(v < lo ? lo : v > hi ? hi : v);
}
static_assert(sat<int16_t>(-300) == -300 && sat<int16_t>(40000) == 32767 && sat<int8_t>(-5) == -5);

// lane wise helpers on 64 bit MMX values
template <typename T, typename F>
inline uint64_t mmx_map2(uint64_t a, uint64_t b, F f) {
    constexpr int n = 8 / sizeof(T);
    T x[n], y[n], r[n];
    std::memcpy(x, &a, 8);
    std::memcpy(y, &b, 8);
    for (int i = 0; i < n; i++) r[i] = T(f(x[i], y[i]));
    uint64_t out;
    std::memcpy(&out, r, 8);
    return out;
}

// rep movs: element by element semantics, fast path when the ranges cannot interfere
inline void x86_rep_movs(X86Context& ctx, uint8_t* base, uint32_t w) {
    uint32_t n = ctx.ecx;
    if (!n) return;
    uint32_t bytes = n * w;
    if (!ctx.df && (ctx.edi - ctx.esi >= bytes || ctx.edi <= ctx.esi)) {
        std::memmove(base + ctx.edi, base + ctx.esi, bytes);
        ctx.esi += bytes;
        ctx.edi += bytes;
        ctx.ecx = 0;
        return;
    }
    int32_t d = ctx.df ? -int32_t(w) : int32_t(w);
    for (; n; n--) {
        std::memcpy(base + ctx.edi, base + ctx.esi, w);
        ctx.esi += d;
        ctx.edi += d;
    }
    ctx.ecx = 0;
}

inline void x86_rep_stos(X86Context& ctx, uint8_t* base, uint32_t w) {
    uint32_t n = ctx.ecx;
    if (!n) return;
    if (!ctx.df && w == 1) {
        std::memset(base + ctx.edi, uint8_t(ctx.eax), n);
        ctx.edi += n;
        ctx.ecx = 0;
        return;
    }
    int32_t d = ctx.df ? -int32_t(w) : int32_t(w);
    uint32_t v = ctx.eax;
    for (; n; n--) {
        std::memcpy(base + ctx.edi, &v, w);
        ctx.edi += d;
    }
    ctx.ecx = 0;
}

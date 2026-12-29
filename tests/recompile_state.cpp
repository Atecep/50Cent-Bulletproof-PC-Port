#include "x86_recomp_shared.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>

namespace apu {
uint32_t SampleTime() { std::abort(); }
uint32_t ReadMmio8(uint8_t*, uint32_t) { std::abort(); }
uint32_t ReadMmio16(uint8_t*, uint32_t) { std::abort(); }
uint32_t ReadMmio32(uint8_t*, uint32_t) { std::abort(); }
}
static unsigned g_debug_calls = 0;
void x86_debug_service(X86Context& ctx) {
    assert(ctx.eax == 1 && ctx.ecx == 0x1234);
    ++g_debug_calls;
    ctx.eax = 0;
}
void x86_icall(X86Context&, uint8_t*, uint32_t) { std::abort(); }
void x86_trap(X86Context&, uint32_t, const char*) { std::abort(); }
void x86_kernel(X86Context& ctx, uint8_t* base, uint32_t ordinal) {
    auto record = X86_MEM32(ctx.esp + 4);
    assert(ordinal == 302 && X86_MEM32(record) == 0xc0000094);
    assert(X86_MEM32(record + 12) == 0x11010 + ctx.esi * 12);
    throw X86Resume{0, 0};
}

int main() {
    static uint8_t base[0x12000];
    auto file = std::fopen("table.bin", "rb");
    assert(file && std::fread(base + 0x110c0, 1, 64, file) == 64);
    std::fclose(file);
    X86Context c{};
    auto run = [&](unsigned index, unsigned a, unsigned d, unsigned divisor, bool fault = false) {
        c.esp = 4096;
        c.esi = index;
        c.eax = a;
        c.edx = d;
        c.ecx = divisor;
        try {
            sub_00011000(c, base);
            assert(!fault);
        } catch (X86Resume&) {
            assert(fault && c.eax == a && c.edx == d);
        }
    };
    for (unsigned i = 0; i <= 6; ++i)
        if (i != 1) run(i, 1, 0, 0, true);
    run(0, 0x8000, 0, -1, true);
    run(2, 0, 0x8000, -1, true);
    run(3, 0, 0x80000000, -1, true);
    run(4, 256, 0, 1, true);
    run(5, 0, 1, 1, true);
    run(6, 0, 1, 1, true);
    run(2, 0x1234fff9, 0x5678ffff, 3);
    assert(c.eax == 0x1234fffe && c.edx == 0x5678ffff);

    c.mxcsr = 0x1f80;
    c.xmm[7].u[3] = 123;
    base[511] = 42;
    run(7, 0, 0, 0);
    assert(base[4] == 0xc0 && X86_MEM16(2) == 0x3000 && base[511] == 42);
    assert(X86_MEM16(56) == 0x3fff && X86_MEM32(284) == 123);
    base[48] = 1; // bit below double precision
    c = {};
    run(8, 0, 0, 0);
    assert(c.mxcsr == 0x1f80 && c.xmm[7].u[3] == 123 && !c.fpuOccupied);
    assert(X86_MEM16(8) == 0x1fff && base[38] == 1);
    X86_MEM16(0) = 0x340;
    run(9, 0, 0, 0);
    assert(c.top == 6 && c.st[7] == 1 && c.fcw == 0x37f && X86_MEM16(0) == 0x340);
    X86_MEM16(2) = 0x3000;
    X86_MEM16(4) = 0x1fff;
    base[94] = 12;
    run(10, 0, 0, 0);
    assert(base[24] == 1 && base[94] == 12);
    run(11, 0, 0, 1234);
    assert(base[4] == 255 && !c.fpuOccupied && X86_MEM64(32) == 1234 && X86_MEM16(40) == 65535);
    run(12, 1, 0, 0x1234);
    assert(g_debug_calls == 1 && c.eax == 0x1337);
}

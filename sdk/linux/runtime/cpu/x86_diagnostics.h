#pragma once
// Included only by explicitly instrumented static guest partitions.
#ifdef XBE_PORTABLE_GUEST
#error "Guest diagnostics require a static title build (disable icall_feedback and checkpoints for portable ABI 2)"
#endif
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include "x86_ops.h"

extern const char kImageSha1[];
namespace dispatch { X86Func* Find(uint32_t guest); }

namespace guest_diag {
inline std::mutex lock;

inline FILE* Open() {
    static FILE* file = []() -> FILE* {
        const char* path = std::getenv("XBER_DIAGNOSTICS");
        if (!path || !*path) return nullptr;
        FILE* f = std::fopen(path, "ab");
        if (!f) std::perror("XBER_DIAGNOSTICS");
        return f;
    }();
    return file;
}

inline void Indirect(X86Context& ctx, uint8_t* base, uint32_t target, uint32_t site, bool jump) {
    // The dispatcher handles synthetic thunks and CRT continuations separately.
    if (FILE* f = Open(); f && target < 0xFD000000 && !dispatch::Find(target)) {
        const uint32_t* c = X86Continuations;
        while (*c && *c != target) ++c;
        if (!*c) {
            std::lock_guard guard(lock);
            std::fprintf(f, "{\"sha1\":\"%s\",\"kind\":\"%s\",\"site\":%u,\"target\":%u,\"thread\":%u}\n",
                         kImageSha1, jump ? "jmp" : "call", site, target, ctx.thread_handle);
            std::fflush(f); // the original dispatch may abort
        }
    }
    x86_icall(ctx, base, target);
}

inline void Checkpoint(X86Context& c, uint32_t site) {
    FILE* f = Open();
    if (!f) return;
    std::lock_guard guard(lock);
    std::fprintf(f, "{\"sha1\":\"%s\",\"kind\":\"state\",\"site\":%u,\"thread\":%u,\"state\":{"
                    "\"eax\":%u,\"ecx\":%u,\"edx\":%u,\"ebx\":%u,\"esp\":%u,\"ebp\":%u,\"esi\":%u,\"edi\":%u,"
                    "\"cf\":%u,\"zf\":%u,\"sf\":%u,\"of\":%u,\"pf\":%u,\"df\":%u,"
                    "\"fcw\":%u,\"fsw\":%u,\"ftw\":%u,\"mxcsr\":%u",
                 kImageSha1, site, c.thread_handle, c.eax, c.ecx, c.edx, c.ebx, c.esp, c.ebp, c.esi, c.edi,
                 c.cf, c.zf, c.sf, c.of, c.pf, c.df, unsigned(c.fcw), unsigned(x87_status(c)),
                 unsigned(c.fpuOccupied), c.mxcsr);
    for (unsigned i = 0; i < 8; ++i) {
        uint8_t raw[10];
        x87_get(c, (c.top + i) & 7, raw);
        std::fprintf(f, ",\"st%u\":\"", i);
        for (int j = 9; j >= 0; --j) std::fprintf(f, "%02x", unsigned(raw[j]));
        std::fprintf(f, "\",\"xmm%u\":\"%08x%08x%08x%08x\"", i, c.xmm[i].u[3], c.xmm[i].u[2],
                     c.xmm[i].u[1], c.xmm[i].u[0]);
    }
    std::fputs("}}\n", f);
    std::fflush(f);
}
}  // namespace guest_diag

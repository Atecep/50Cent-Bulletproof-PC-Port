// Monotonic guest clock with pause hold support.
// Derived from XboxXBERecomp (MIT, Copyright (c) 2026 TGP482), commit 090e822.
#include <chrono>
#include <cstdint>
#include <mutex>

#include "kernel/kernel.h"

namespace kernel {

namespace {
using Clock = std::chrono::steady_clock;

std::mutex g_clock_lock;
bool g_held = false;
Clock::time_point g_hold_start{};
int64_t g_held_ns = 0;

int64_t RawNs(Clock::time_point tp) {
    static const auto start = tp;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp - start).count();
}
}  // namespace

void HoldTime(bool hold) {
    std::lock_guard<std::mutex> lock(g_clock_lock);
    if (hold == g_held) return;
    const auto tp = Clock::now();
    RawNs(tp);
    if (hold) {
        g_hold_start = tp;
        g_held = true;
    } else {
        g_held_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(tp - g_hold_start).count();
        g_held = false;
    }
}

bool TimeHeld() {
    std::lock_guard<std::mutex> lock(g_clock_lock);
    return g_held;
}

uint64_t GuestNs() {
    std::lock_guard<std::mutex> lock(g_clock_lock);
    const auto tp = Clock::now();
    int64_t now = RawNs(tp);
    if (g_held) {
        int64_t cur_hold = std::chrono::duration_cast<std::chrono::nanoseconds>(tp - g_hold_start).count();
        int64_t v = now - g_held_ns - cur_hold;
        return v > 0 ? uint64_t(v) : 0;
    }
    int64_t v = now - g_held_ns;
    return v > 0 ? uint64_t(v) : 0;
}

}  // namespace kernel

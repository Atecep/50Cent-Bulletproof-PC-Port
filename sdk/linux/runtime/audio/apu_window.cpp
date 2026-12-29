#include "audio/apu_window.h"

#include <cstring>

#include "audio/apu_clock.h"
#include "kernel/memory.h"

namespace apu {

bool InitWindow() {
    // Freshly committed pages come zeroed from the OS, which is the reset state the titles expect; no
    // explicit clearing is needed. Failures are already logged by mem::Commit().
    return mem::Commit(kWindowBase, kWindowSize) && mem::Commit(kDsoundWindowBase, kDsoundWindowSize);
}

uint32_t ReadMmio32(uint8_t* base, uint32_t address) {
    switch (address) {
        case kSampleCounter: return SampleTime();
        case kIntStatus: return kIntStatusValue;
        case kPioFree: return kPioFreeValue;
        case kDsoundDone: return kDsoundDoneValue;
        default: break;
    }
    // Unimplemented registers inside a window: committed RAM, zero until the guest writes to it.
    uint32_t value;
    std::memcpy(&value, base + address, sizeof(value));
    return value;
}

namespace {

// One narrow (1 or 2 byte) read inside the intercept range, following the rules documented in the header.
uint32_t ReadMmioNarrow(uint8_t* base, uint32_t address, unsigned width) {
    const uint32_t mask = (1u << (width * 8)) - 1;
    if (address >= kDsoundWindowBase && address < kDsoundWindowBase + kDsoundWindowSize) {
        return address == kDsoundDone ? (kDsoundDoneValue & mask) : 0;
    }
    switch (address) {
        case kIntStatus: return kIntStatusValue & mask;
        case kPioFree: return kPioFreeValue & mask;
        default: break;
    }
    uint32_t value = 0;
    std::memcpy(&value, base + address, width);
    return value;
}

}  // namespace

uint32_t ReadMmio8(uint8_t* base, uint32_t address) { return ReadMmioNarrow(base, address, 1); }
uint32_t ReadMmio16(uint8_t* base, uint32_t address) { return ReadMmioNarrow(base, address, 2); }

}  // namespace apu

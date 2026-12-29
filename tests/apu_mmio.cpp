#include "cpu/x86_ops.h"
#include "kernel/memory.h"
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#ifdef __linux__
#include <sys/wait.h>
#include <sys/resource.h>
#include <unistd.h>
#include <csignal>
#endif

static void Check(bool ok, const char* why) {
    if (!ok) { std::cerr << why << '\n'; std::exit(1); }
}
int main() {
    using namespace std::chrono;
    Check(apu::SamplesAtNanoseconds(0) == 0, "clock epoch");
    Check(apu::SamplesAtNanoseconds(1000000000) == 48000, "48 kHz rate");
    Check(apu::SamplesAtNanoseconds(20833) == 0 && apu::SamplesAtNanoseconds(20834) == 1, "sample rounding");
    const uint64_t wrapNs = ((1ull << 32) * 1000000000 + 47999) / 48000;
    Check(apu::SamplesAtNanoseconds(wrapNs - 1) == UINT32_MAX, "before 32-bit wrap");
    Check(apu::SamplesAtNanoseconds(wrapNs) == 0, "32-bit wrap");
    Check(mem::Init(), "reserve guest space");
    auto* base = mem::Base();
    Check(apu::InitWindow(), "commit hardware windows");
    Check(mem::Commit(0x10000, mem::kPage), "commit RAM");
    const uint32_t marker = 0x78563412;
    std::memcpy(base + 0x10001, &marker, 4);
    Check(x86_read32(base, 0x10001) == marker, "unaligned RAM read unchanged");
    volatile uint32_t address = apu::kSampleCounter;  // exercise dynamic addressing too
    const auto before = steady_clock::now();
    const uint32_t first = x86_read32(base, address);
    std::this_thread::sleep_for(milliseconds(20));
    const uint32_t last = x86_read32(base, address);
    const auto after = steady_clock::now();
    const uint32_t delta = last - first;
    Check(delta >= 400, "clock advances without audio output");
    Check(delta <= duration_cast<nanoseconds>(after - before).count() * 48000 / 1000000000 + 2,
          "counter tracks monotonic elapsed time");
    // Hardware window: implemented registers answer by value, unimplemented ones read idle zero from the
    // committed RAM, and guest stores are absorbed without changing the intercepted reads.
    Check(x86_read32(base, apu::kIntStatus) == apu::kIntStatusValue, "interrupt status idle");
    Check(x86_read32(base, apu::kPioFree) == apu::kPioFreeValue, "FIFO reports room for a full batch");
    Check(x86_read32(base, apu::kDsoundDone) == apu::kDsoundDoneValue, "stream completion asserted");
    X86_MEM32(apu::kIntStatus) = 0xFFFFFFFF;  // the title's clear-all store
    X86_MEM32(apu::kDsoundDone) = 0;
    Check(x86_read32(base, apu::kIntStatus) == apu::kIntStatusValue, "clear-all does not resurrect status");
    Check(x86_read32(base, apu::kDsoundDone) == apu::kDsoundDoneValue, "completion flag stays asserted");
    Check(x86_read32(base, apu::kSampleCounter + 4) == 0, "unimplemented register reads idle");
    Check(x86_read32(base, apu::kDsoundWindowBase) == 0, "DirectSound window idle");
    // Narrow reads follow the same rules: the mailbox page's poll registers read idle zero even after the
    // guest's busy/kick stores persist in RAM (this is what deadlocked the audited title's voice poller),
    // and the completion flag keeps its value at every width.
    X86_MEM8(apu::kDsoundWindowBase + 0x10B) = 0x02;  // the title's voice-busy kick
    X86_MEM8(apu::kDsoundWindowBase + 0x106) = 0x01;  // voice-end flag write-back
    X86_MEM16(apu::kDsoundWindowBase + 0x106) = 0x0009;
    Check(x86_read8(base, apu::kDsoundWindowBase + 0x10B) == 0, "busy kick never reads back");
    Check(x86_read8(base, apu::kDsoundWindowBase + 0x106) == 0, "voice-end flag reads idle");
    Check(x86_read16(base, apu::kDsoundWindowBase + 0x106) == 0, "voice-end word reads idle");
    Check(x86_read8(base, apu::kDsoundWindowBase + 0x134) == 0, "command status reads idle");
    Check(x86_read16(base, apu::kDsoundDone) == apu::kDsoundDoneValue, "completion flag at word width");
    Check(x86_read8(base, apu::kDsoundDone) == (apu::kDsoundDoneValue & 0xFF), "completion flag at byte width");
    Check(x86_read16(base, apu::kPioFree) == (apu::kPioFreeValue & 0xFFFF), "FIFO free at word width");
    Check(x86_read8(base, apu::kIntStatus) == 0, "interrupt status idle at byte width");
    // Narrow RAM reads inside the windows still observe guest stores (readback).
    X86_MEM8(0xFE801100) = 0x5A;
    Check(x86_read8(base, 0xFE801100) == 0x5A, "window RAM readback at byte width");
    X86_MEM16(0xFE801102) = 0xBE5A;
    Check(x86_read16(base, 0xFE801102) == 0xBE5A, "window RAM readback at word width");
#ifdef __linux__
    // Addresses outside the emulated windows must still fault, not silently read zero.
    const pid_t child = fork();
    Check(child >= 0, "fork");
    if (child == 0) {
        const rlimit noCore{0, 0};
        setrlimit(RLIMIT_CORE, &noCore);
        volatile auto value = x86_read32(base, apu::kWindowBase + apu::kWindowSize);
        (void)value;
        _exit(0);
    }
    int status = 0;
    Check(waitpid(child, &status, 0) == child, "waitpid");
    Check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "unknown MMIO remains protected");
#endif
    std::cout << "PASS: 48 kHz, rounding, wrap, MMIO window (all widths) and RAM\n";
}

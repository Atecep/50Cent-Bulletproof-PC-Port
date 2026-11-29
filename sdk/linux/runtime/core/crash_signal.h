#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>

namespace crash_signal {

// Set on the startup thread before the runtime starts its worker threads.
inline std::atomic<int> log_fd{-1};
static_assert(std::atomic<int>::is_always_lock_free);

struct Line {
    char data[192];
    size_t size = 0;

    void Text(const char* text) {
        while (*text) data[size++] = *text++;
    }

    void Number(int value) {
        unsigned magnitude = static_cast<unsigned>(value);
        if (value < 0) {
            Text("-");
            magnitude = 0u - magnitude;
        }
        char digits[3 * sizeof(value)];
        unsigned count = 0;
        do {
            digits[count++] = char('0' + magnitude % 10);
            magnitude /= 10;
        } while (magnitude);
        while (count) data[size++] = digits[--count];
    }

    void Address(uintptr_t value) {
        Text("0x");
        for (int shift = int(sizeof(value)) * 8 - 4; shift >= 0; shift -= 4)
            data[size++] = "0123456789abcdef"[(value >> shift) & 0xf];
    }
};

inline void Handle(int sig, siginfo_t* info, void* context) {
    // Use only the diagnostic data supplied by the kernel. Unwinding, stdio
    // and guest memory inspection can take locks or fault again.
    Line line;
    line.Text("\nFATAL signal ");
    line.Number(sig);
    if (info) {
        line.Text(" code=");
        line.Number(info->si_code);
        if (info->si_code > 0 && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE)) {
            line.Text(" addr=");
            line.Address(reinterpret_cast<uintptr_t>(info->si_addr));
        }
    }
#if defined(__x86_64__)
    if (context) {
        const auto& regs = static_cast<const ucontext_t*>(context)->uc_mcontext.gregs;
        line.Text(" ip=");
        line.Address(uintptr_t(regs[REG_RIP]));
        line.Text(" sp=");
        line.Address(uintptr_t(regs[REG_RSP]));
    }
#endif
    line.Text("\n");
    const int fd = log_fd.load(std::memory_order_relaxed);
    if (fd >= 0) (void)::write(fd, line.data, line.size);
    (void)::write(STDERR_FILENO, line.data, line.size);

    // SA_RESETHAND restores the default action on entry. Unblock the signal
    // before raising it so the kernel can perform normal crash termination.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, sig);
    sigprocmask(SIG_UNBLOCK, &mask, nullptr);
    raise(sig);
    _exit(128 + sig);
}

inline void Install() {
    struct sigaction sa{};
    sa.sa_sigaction = Handle;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    const int signals[] = {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTERM};
    for (int sig : signals) sigaction(sig, &sa, nullptr);
}

}  // namespace crash_signal

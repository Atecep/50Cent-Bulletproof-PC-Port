// Optional pause on window focus loss (SDL3 / Win32 portable seam).
// Derived from XboxXBERecomp (MIT, Copyright (c) 2026 TGP482), commit d436087.
#include <atomic>
#include <chrono>
#include <thread>

#include "app/app.h"
#include "app/platform.h"
#include "audio/audio.h"
#include "kernel/kernel.h"

namespace xnet {
bool InSession();
}

namespace app {

namespace {
std::atomic<bool> g_paused{false};

bool ShouldPause() {
    if (!Get().pause_on_focus_loss) return false;
    if (platform::HasFocus() && !platform::IsMinimized()) return false;
    if (xnet::InSession()) return false;
    return true;
}
}  // namespace

void WaitForFocus() {
    if (!ShouldPause()) {
        if (g_paused.exchange(false)) {
            kernel::HoldTime(false);
            audio::SetPaused(false);
        }
        return;
    }
    if (!g_paused.exchange(true)) {
        kernel::HoldTime(true);
        audio::SetPaused(true);
    }
    while (ShouldPause()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    if (g_paused.exchange(false)) {
        kernel::HoldTime(false);
        audio::SetPaused(false);
    }
}

}  // namespace app

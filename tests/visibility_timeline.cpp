#include "gpu/visibility.h"

#include <array>
#include <cstdio>

int main() {
    constexpr uint32_t apertureStart = 0x10000;
    if (gpu::VisibilityReportOffset(0x01010000, 0, apertureStart) != 0x10000 ||
        gpu::VisibilityReportOffset(0x0100FFF0, 0, apertureStart) != 0 ||
        gpu::VisibilityReportOffset(0x01100130, 0, apertureStart) != 0x100130 ||
        gpu::VisibilityReportOffset(0x01100130, 12, apertureStart) != 0x100130 ||
        gpu::VisibilityReportOffset(0x02100130, 0, apertureStart) ||
        gpu::VisibilityReportOffset(0x01100134, 0, apertureStart) ||
        gpu::VisibilityReportOffset(0x01100130, 13, apertureStart) ||
        gpu::VisibilityReportOffset(0x01000010, 0, apertureStart)) return 1;
    gpu::VisibilitySlots slots;
    gpu::VisibilityTimeline timeline;
    std::array<uint32_t, 4> a{0, 0, 91, 0}, b{};

    timeline.Clear();
    timeline.AddQuery();
    timeline.Report(slots.Issue(a.data()));
    auto first = timeline.Seal();
    timeline.AddQuery();
    timeline.Report(slots.Issue(b.data()));
    auto second = timeline.Seal();
    timeline.Complete(second, {7});
    if (a[3] != UINT32_MAX || b[3] != UINT32_MAX) {
        std::fputs("A report retired ahead of an earlier submission\n", stderr);
        return 1;
    }

    // Replace the first pending generation before the GPU completes it.
    timeline.Clear();
    timeline.Report(slots.Issue(a.data()));
    timeline.Seal();
    timeline.Complete(first, {5});
    if (a[3] != 0 || a[2] != 0 || b[3] != 0 || b[2] != 12) {
        std::fputs("Counter snapshot, completed zero or report reuse was incorrect\n", stderr);
        return 1;
    }

    const auto old = slots.Issue(a.data());
    const auto latest = slots.Issue(a.data());
    old(45);
    if (a[3] != UINT32_MAX || a[2] != 0) return 1;
    latest(3);
    if (a[3] || a[2] != 3) return 1;

    timeline.AddQuery();
    timeline.Report(slots.Issue(b.data()));
    auto failed = timeline.Seal();
    timeline.Complete(failed, {});
    if (b[3] != UINT32_MAX) return 1;
    timeline.Clear();
    timeline.Report(slots.Issue(b.data()));
    timeline.Seal();
    if (b[3] || b[2]) return 1;

    return gpu::NativeVisibilityExtent(640, 480, 640, 480, 1, 1, 1) &&
          !gpu::NativeVisibilityExtent(1280, 960, 640, 480, 1, 1, 1) &&
          !gpu::NativeVisibilityExtent(640, 480, 640, 480, 1, 2, 2) ? 0 : 1;
}

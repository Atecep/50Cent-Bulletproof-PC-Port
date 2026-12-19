#include "gpu/vulkan_frame_fence.h"

#include <array>
#include <cstdio>

int main() {
    bool pending = false;
    unsigned waits = 0;
    VkResult driverResult = VK_SUCCESS;
    auto wait = [&] {
        ++waits;
        return driverResult;
    };

    if (gpu::CompleteFrameFence(pending, wait) != VK_SUCCESS || waits != 0) {
        std::fputs("An unused frame waited on its fence\n", stderr);
        return 1;
    }

    pending = true;
    for (VkResult failure : std::array{VK_TIMEOUT, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_DEVICE_LOST}) {
        driverResult = failure;
        if (gpu::CompleteFrameFence(pending, wait) != failure || !pending) {
            std::fprintf(stderr, "Fence error %d was treated as frame completion\n", int(failure));
            return 1;
        }
    }

    driverResult = VK_SUCCESS;
    if (gpu::CompleteFrameFence(pending, wait) != VK_SUCCESS || pending || waits != 4) {
        std::fputs("A confirmed completion did not clear the pending fence\n", stderr);
        return 1;
    }

    return 0;
}

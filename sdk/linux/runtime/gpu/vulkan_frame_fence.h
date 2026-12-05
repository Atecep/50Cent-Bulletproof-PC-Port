#pragma once

#include <vulkan/vulkan.h>

namespace gpu {

// Keep the fence pending until its submission is known to have completed.
inline VkResult CompleteFrameFence(bool& pending, auto wait) {
    if (!pending) return VK_SUCCESS;
    const VkResult result = wait();
    if (result == VK_SUCCESS) pending = false;
    return result;
}

}  // namespace gpu

#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

#include <vulkan/vulkan.h>

namespace gpu {

inline bool CompatiblePipelineCache(std::span<const uint8_t> bytes, const VkPhysicalDeviceProperties& device) {
    // Vulkan serializes the v1 header as 32 bytes, least significant byte first.
    constexpr uint32_t headerSize = 16 + VK_UUID_SIZE;
    if (bytes.size() < headerSize) return false;
    const auto word = [&](size_t offset) {
        return uint32_t(bytes[offset]) | uint32_t(bytes[offset + 1]) << 8 |
               uint32_t(bytes[offset + 2]) << 16 | uint32_t(bytes[offset + 3]) << 24;
    };
    return word(0) == headerSize && word(4) == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           word(8) == device.vendorID && word(12) == device.deviceID &&
           std::equal(bytes.begin() + 16, bytes.begin() + headerSize, device.pipelineCacheUUID);
}

}  // namespace gpu

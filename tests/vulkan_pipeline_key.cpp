#include "gpu/vulkan_pipeline_key.h"
#include "gpu/vulkan_pipeline_cache.h"

#include <algorithm>
#include <cstdio>
#include <unordered_map>

namespace {

bool Check(bool condition, const char* message) {
    if (!condition) std::fprintf(stderr, "%s\n", message);
    return condition;
}

bool CheckDiskCacheHeader() {
    VkPhysicalDeviceProperties device{};
    device.vendorID = 0x1002;
    device.deviceID = 0x7550;
    device.pipelineCacheUUID[0] = 0xAC;
    device.pipelineCacheUUID[15] = 0xBD;
    const std::array<uint8_t, 33> valid{
        32, 0, 0, 0, 1, 0, 0, 0, 0x02, 0x10, 0, 0, 0x50, 0x75, 0, 0,
        0xAC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xBD, 0x01,
    };
    if (!Check(gpu::CompatiblePipelineCache(valid, device), "Matching v1 header must be accepted") ||
        !Check(!gpu::CompatiblePipelineCache(std::span(valid).first(31), device), "Truncated header accepted"))
        return false;
    for (size_t field : {0, 4, 8, 12, 16, 31}) {
        auto wrong = valid;
        wrong[field] ^= 1;
        if (!Check(!gpu::CompatiblePipelineCache(wrong, device), "Incompatible cache header accepted"))
            return false;
    }
    return true;
}

uint64_t HashWithLegacyVertexIdentity(gpu::PsoKey key) {
    // The old identity kept the attribute declarations but omitted binding strides.
    std::ranges::fill(key.input.strides, 0);
    return gpu::PipelineHash(key);
}

bool CheckCacheOrder(const gpu::PsoKey& first, const gpu::PsoKey& second, const gpu::PsoKey& unusedStrideChanged) {
    std::unordered_map<uint64_t, unsigned> cache;
    unsigned creations = 0;
    auto pipeline = [&](const gpu::PsoKey& key) {
        auto [it, inserted] = cache.try_emplace(gpu::PipelineHash(key), 0);
        if (inserted) it->second = ++creations;
        return it->second;
    };
    const unsigned firstPipeline = pipeline(first);
    const unsigned secondPipeline = pipeline(second);
    return Check(firstPipeline != secondPipeline, "Different active strides reused one pipeline")
        && Check(pipeline(first) == firstPipeline && pipeline(second) == secondPipeline, "Warm lookup recreated a pipeline")
        && Check(pipeline(unusedStrideChanged) == firstPipeline && creations == 2, "Inactive stride changed the cache identity");
}

}  // namespace

int main() {
    gpu::Assembled draw;
    draw.regs = (1u << 0) | (1u << 3) | (1u << 9);
    draw.buffer_count = 3;
    draw.elements[0] = {6, 0, 0};
    draw.elements[3] = {28, 0, 12};
    draw.elements[9] = {16, 2, 0};
    draw.buffers[0].stride = 16;
    draw.buffers[1].stride = 8;
    draw.buffers[2].stride = 8;

    gpu::PsoKey compact{};
    compact.input = gpu::PipelineVertexInput(draw);
    draw.buffers[0].stride = 32;
    gpu::PsoKey padded{};
    padded.input = gpu::PipelineVertexInput(draw);
    draw.buffers[1].stride = 64;
    gpu::PsoKey paddedWithUnusedStride{};
    paddedWithUnusedStride.input = gpu::PipelineVertexInput(draw);
    draw.buffers[0].stride = 16;
    gpu::PsoKey compactWithUnusedStride{};
    compactWithUnusedStride.input = gpu::PipelineVertexInput(draw);

    if (!CheckDiskCacheHeader()
        || !Check(HashWithLegacyVertexIdentity(compact) == HashWithLegacyVertexIdentity(padded), "Fixture does not reproduce the old collision")
        || !CheckCacheOrder(compact, padded, compactWithUnusedStride)
        || !CheckCacheOrder(padded, compact, paddedWithUnusedStride)
        || !Check(compact.input.bindings == 0b101 && compact.input.strides[0] == 16 &&
                  padded.input.strides[0] == 32 && padded.input.strides[2] == 8,
                  "Pipeline bindings do not contain the effective strides"))
        return 1;
    return 0;
}

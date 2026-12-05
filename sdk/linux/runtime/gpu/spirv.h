#pragma once
// HLSL (as gpu/shaders.cpp emits it) to SPIR-V, at run time.
#if !defined(_WIN32) || defined(XBE_VK_TARGET)

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gpu {

// Compiles one HLSL entry point to SPIR-V words. fragment selects ps vs vs. Bindings come out
// in the one layout the Vulkan backend binds: b0/b1 at bindings 0/1, t0..t3 at 2..5, s0..s3
// at 6..9, all in descriptor set 0. Results are cached in memory and, once SetSpirvCacheDir
// has run, as .spv files keyed by a hash of source, entry point and stage. On failure returns
// false and, when error is given, leaves the compiler's message there.
bool CompileHlslToSpirv(const std::string& hlsl, const char* entry, bool fragment,
                        std::vector<uint32_t>& words, std::string* error = nullptr);

// D4: forget one shader's cached SPIR-V, in memory and on disk. Called when a blob
// that passed CompileHlslToSpirv is rejected by vkCreateShaderModule, so the next
// attempt and the next run recompile from HLSL instead of reusing the bad entry.
void DiscardCachedSpirv(const std::string& hlsl, const char* entry, bool fragment);

// Select the on-disk SPIR-V namespace below dir, by device/driver and compiler version.
void SetSpirvCacheDir(std::filesystem::path dir, std::string device_key);

// The last compiler that generated SPIR-V in this process, or "none" before the first compile.
const char* SpirvCompilerName();

}  // namespace gpu

#endif  // !defined(_WIN32)

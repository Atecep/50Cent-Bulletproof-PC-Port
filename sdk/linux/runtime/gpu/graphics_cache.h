#pragma once

#include <cstdint>
#include <filesystem>
#include <span>

namespace gpu {

bool WriteGraphicsCache(const std::filesystem::path& path, std::span<const uint8_t> bytes);

}  // namespace gpu

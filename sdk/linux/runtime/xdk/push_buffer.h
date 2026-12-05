#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace d3d::push {

struct Packet {
    uint32_t method = 0;
    bool repeat = false;
    std::span<const uint32_t> values;
};

inline bool ReadPacket(std::span<const uint32_t>& words, Packet& out) {
    if (words.empty()) return false;
    uint32_t head = words.front(), method = head & 0x1FFC, count = (head >> 18) & 0x7FF;
    bool repeat = (head & 0x40000000) != 0;
    if ((head & 0xA003E003) || count >= words.size() || (!repeat && count > (0x2000 - method) / 4))
        return false;
    out = {method, repeat, words.subspan(1, count)};
    words = words.subspan(1 + count);
    return true;
}

// Fixup records are byte copies. The next record follows immediately after the payload.
inline bool ApplyFixups(std::span<std::byte> commands, std::span<const std::byte> fixups) {
    while (fixups.size() >= 4) {
        uint32_t length;
        std::memcpy(&length, fixups.data(), sizeof(length));
        if (length == UINT32_MAX) return true;
        if (fixups.size() < 8 || length > fixups.size() - 8) return false;
        uint32_t dest;
        std::memcpy(&dest, fixups.data() + 4, sizeof(dest));
        if (dest > commands.size() || length > commands.size() - dest) return false;
        if (length) std::memcpy(commands.data() + dest, fixups.data() + 8, length);
        fixups = fixups.subspan(8 + length);
    }
    return false;
}

}  // namespace d3d::push

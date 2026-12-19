#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace kernel::dvd {

struct Reply {
    // Space for an eight-byte MODE SENSE (10) header and a twenty-byte mode page.
    std::array<uint8_t, 28> data{};
    uint32_t size = 0;
    uint8_t asc = 0;  // additional sense code for ILLEGAL REQUEST
};

// SCSI MODE SENSE (6/10) on a mounted, read-only virtual DVD-ROM.
// MMC optical drives do not return block descriptors. The only implemented
// mode page is Read/Write Error Recovery, with fixed zero retry counts.
inline Reply Execute(std::span<const uint8_t> cdb, uint8_t direction) {
    if (cdb.empty()) return {.asc = 0x24};
    const bool longHeader = cdb[0] == 0x5a;
    if (!longHeader && cdb[0] != 0x1a) return {.asc = 0x20};  // invalid opcode
    const size_t header = longHeader ? 8 : 4;
    if (cdb.size() != (longHeader ? 10 : 6) || direction != 1)
        return {.asc = 0x24};  // invalid field in CDB
    const uint8_t page = cdb[2] & 0x3f;
    if (page != 0x01 && page != 0x3f) return {.asc = 0x24};
    if (cdb[2] >> 6 == 3) return {.asc = 0x39};  // saving parameters unsupported

    Reply reply;
    constexpr uint8_t pageLength = 10;
    const uint32_t length = uint32_t(header) + 2 + pageLength;
    if (longHeader) reply.data[1] = uint8_t(length - 2);
    else reply.data[0] = uint8_t(length - 1);
    reply.data[longHeader ? 3 : 2] = 0x80;  // write protected
    reply.data[header] = 0x01;
    reply.data[header + 1] = pageLength;
    const uint32_t allocation = longHeader ? (uint32_t(cdb[7]) << 8) | cdb[8] : cdb[4];
    reply.size = std::min(length, allocation);
    return reply;
}

}  // namespace kernel::dvd

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace d3d::push {

// All streams of a draw must belong to one fence interval. A fence taken
// while copying a draw cannot cover the command that will consume it later.
struct VertexRingCursor {
    static constexpr uint32_t half = 8u << 20;
    uint32_t bank = 0, used = 0;

    constexpr uint32_t Reserve(uint64_t bytes) {
        if (!bytes || bytes > half) return UINT32_MAX;
        if (bytes > half - used) {
            bank ^= 1;
            used = 0;
        }
        const uint32_t offset = bank * half + used;
        used += uint32_t(bytes);
        return offset;
    }
};

// Keep the same two contiguous allocation halves, but retire 2 MiB
// regions independently. A large draw can span several regions. Seal a
// region only on the next reservation, after the draw has been recorded.
struct VertexRingFences {
    static constexpr uint32_t region = VertexRingCursor::half / 4;
    std::array<uint32_t, 8> fences{};
    uint32_t active = 0;

    template<class Backend>
    uint32_t Acquire(uint32_t offset, uint32_t bytes, Backend& backend) {
        const uint32_t first = offset / region;
        const uint32_t end = (offset + bytes - 1) / region + 1;
        const uint32_t next = (1u << end) - (1u << first);
        if (next == active) return 0;
        for (auto bits = active & ~next; bits; bits &= bits - 1)
            fences[std::countr_zero(bits)] = backend.Fence();
        uint32_t wait = 0;
        for (auto bits = next & ~active; bits; bits &= bits - 1)
            wait = std::max(wait, fences[std::countr_zero(bits)]);
        active = next;
        return wait;
    }
};

constexpr uint32_t kClearZStencilValue = 0x1D8C;
constexpr uint32_t kClearColorValue = 0x1D90;
constexpr uint32_t kClearSurface = 0x1D94;
constexpr uint32_t kClearHorizontal = 0x1D98;
constexpr uint32_t kClearVertical = 0x1D9C;

struct ClearRegisters {
    uint32_t zStencil = 0;
    uint32_t color = 0;
    uint32_t horizontal = 0;
    uint32_t vertical = 0;
    uint32_t axes = 0;

    constexpr bool Write(uint32_t method, uint32_t value) {
        switch (method) {
            case kClearZStencilValue: zStencil = value; return true;
            case kClearColorValue: color = value; return true;
            case kClearHorizontal: horizontal = value; axes |= 1; return true;
            case kClearVertical: vertical = value; axes |= 2; return true;
            default: return false;
        }
    }

    constexpr bool HasRect() const { return axes == 3; }
    constexpr std::array<int32_t, 4> Rect() const {
        return {int32_t(horizontal & 0xFFFF), int32_t(vertical & 0xFFFF),
                int32_t(horizontal >> 16) + 1, int32_t(vertical >> 16) + 1};
    }
};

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

// Local DMA window only. One hardware return slot, no implicit wrap.
// Bound total work (including payloads) even on cyclic command graphs.
struct Flow {
    std::span<const uint32_t> window;
    uint32_t base;
    size_t pc = 0, resume = SIZE_MAX;
    size_t remaining = window.size() * 4;

    bool Done() const { return pc == window.size() && resume == SIZE_MAX; }

    bool Next(Packet& packet) {
        while (pc < window.size() && remaining) {
            uint32_t h = window[pc];
            --remaining;
            if (h == 0x00020000) {
                if (resume == SIZE_MAX) return false;
                pc = resume;
                resume = SIZE_MAX;
            } else if ((h & 3) == 1 || (h & 3) == 2 || (h & 0xE0000003) == 0x20000000) {
                uint32_t target = (h & 3) ? h & ~3u : h & 0x1FFFFFFC;
                if (target < base || (target - base) % 4) return false;
                size_t next = (target - base) / 4;
                if (next > window.size()) return false;
                if ((h & 3) == 2) {
                    if (resume != SIZE_MAX || next == window.size()) return false;
                    resume = pc + 1;
                }
                pc = next;
            } else {
                auto words = window.subspan(pc);
                if (!ReadPacket(words, packet) || packet.values.size() > remaining) return false;
                remaining -= packet.values.size();
                pc += 1 + packet.values.size();
                return true;
            }
        }
        return false;
    }
};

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

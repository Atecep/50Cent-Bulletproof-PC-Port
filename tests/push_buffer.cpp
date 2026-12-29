#include "xdk/push_buffer.h"

#include <array>
#include <cstdlib>

void Check(bool ok) {
    if (!ok) std::abort();
}

int main() {
    using namespace d3d::push;
    VertexRingCursor ring;
    constexpr uint32_t half = VertexRingCursor::half;
    Check(ring.Reserve(half - 128) == 0);
    Check(ring.Reserve(3 * 64) == half && ring.bank == 1);
    Check(ring.Reserve(half + 1) == UINT32_MAX && ring.used == 192 && ring.bank == 1);
    Check(ring.Reserve(half - 192) == half + 192);
    Check(ring.Reserve(half) == 0 && ring.bank == 0);
    Check(ring.Reserve(64) == half && ring.bank == 1);

    struct Backend {
        uint32_t batch = 1;
        uint32_t Fence() const { return batch; }
    } backend;
    VertexRingFences fences;
    constexpr auto region = VertexRingFences::region;
    Check(!fences.Acquire(0, region + 64, backend));
    Check(!fences.Acquire(region + 64, 64, backend)); // seal region zero only
    ++backend.batch;
    Check(!fences.Acquire(half, half, backend));
    ++backend.batch;
    Check(fences.Acquire(0, 64, backend) == 1);
    Check(fences.Acquire(64, region, backend) == 2);
    Check(fences.Acquire(half, half, backend) == 3);

    std::array<uint32_t, 7> commands{0x00081720, 1, 2, 0x40081800, 3, 4, 0x000417FC};
    std::span<const uint32_t> words(commands);
    Packet packet;
    Check(ReadPacket(words, packet) && packet.method == 0x1720 && !packet.repeat && packet.values[1] == 2);
    Check(ReadPacket(words, packet) && packet.method == 0x1800 && packet.repeat && packet.values[1] == 4);
    Check(!ReadPacket(words, packet) && words.size() == 1);
    std::array<uint32_t, 1> jump{0x20000000};
    words = jump;
    Check(!ReadPacket(words, packet));

    // CALL a packet, RETURN, then jump past the subroutine to the end.
    std::array<uint32_t, 7> program{0x1012, 0x40304, 0, 0x101D, 0x40304, 1, 0x20000};
    Flow flow{program, 0x1000};
    Check(flow.Next(packet) && packet.method == 0x304 && packet.values[0] == 1);
    Check(flow.Next(packet) && packet.values[0] == 0);
    Check(!flow.Next(packet) && flow.Done());
    std::array<uint32_t, 4> wrap{0x2000100C, 0x40358, 15, 0x1005};
    Flow cycle{wrap, 0x1000};
    Check(cycle.Next(packet) && packet.method == 0x358);
    while (cycle.Next(packet)) {}
    Check(!cycle.Done() && !cycle.remaining);
    for (uint32_t invalid : {0x20000u, 0x20001010u, 0x1002u, 0x42000u}) {
        std::array<uint32_t, 2> bad{invalid, 0};
        Flow fail{bad, 0x1000};
        Check(!fail.Next(packet) && !fail.Done());
    }
    std::array<uint32_t, 2> missing{0x1006, 0};
    Flow noReturn{missing, 0x1000};
    Check(noReturn.Next(packet) && !noReturn.Next(packet) && !noReturn.Done());

    ClearRegisters clear;
    Check(clear.Write(kClearHorizontal, (0xFFFFu << 16) | 3) && !clear.HasRect());
    Check(!clear.Write(kClearSurface, 0xF3));
    Check(clear.Write(kClearVertical, (9u << 16) | 2) && clear.HasRect());
    Check(clear.Rect() == std::array<int32_t, 4>{3, 2, 65536, 10});
    Check(clear.Write(kClearColorValue, 0x11223344) && clear.color == 0x11223344);
    Check(clear.Write(kClearZStencilValue, 0xFFFFFFAB) && clear.zStencil == 0xFFFFFFAB);

    std::array<std::byte, 12> output{};
    std::array<std::byte, 25> fixups{};
    auto put = [&](size_t at, uint32_t value) { std::memcpy(fixups.data() + at, &value, 4); };
    put(0, 3);
    put(4, 1);
    fixups[8] = std::byte{1};
    fixups[9] = std::byte{2};
    fixups[10] = std::byte{3};
    put(11, 2);
    put(15, 3);
    fixups[19] = std::byte{4};
    fixups[20] = std::byte{5};
    put(21, UINT32_MAX);
    Check(ApplyFixups(output, fixups));
    Check(output[0] == std::byte{} && output[1] == std::byte{1} && output[2] == std::byte{2} &&
          output[3] == std::byte{4} && output[4] == std::byte{5} && output[5] == std::byte{});
    Check(!ApplyFixups(output, std::span(fixups).first(21)));
    put(15, 11);
    Check(!ApplyFixups(output, fixups));
}

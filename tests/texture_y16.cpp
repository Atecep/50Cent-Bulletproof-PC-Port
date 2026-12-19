#include "gpu/texture.h"

#include <algorithm>
#include <array>
#include <cstdio>

namespace kernel {
uint8_t* g_base = nullptr;
}

namespace {

bool DecodeMatches(const gpu::TextureDesc& texture, uint32_t level, const uint8_t* input,
                   const auto& expected, uint32_t expectedPitch) {
    std::vector<uint8_t> decoded;
    uint32_t pitch = 0;
    gpu::DecodeLevel(texture, level, 0, input, nullptr, decoded, pitch);
    if (pitch == expectedPitch && std::ranges::equal(decoded, expected)) return true;
    std::fprintf(stderr, "Unexpected format %#x, mip %u decode (%u bytes per row, %zu bytes)\n",
                 texture.format, level, pitch, decoded.size());
    return false;
}

}  // namespace

int main() {
    const auto& swizzledFormat = gpu::Format(0x32);
    const auto& linearFormat = gpu::Format(0x35);
    if (!swizzledFormat.swizzled || linearFormat.swizzled || swizzledFormat.bits != 16 ||
        linearFormat.bits != 16 || swizzledFormat.host != gpu::Host::R16Unorm ||
        linearFormat.host != gpu::Host::R16Unorm) {
        std::fputs("Y16 formats must upload the original 16-bit scalar\n", stderr);
        return 1;
    }

    constexpr std::array<uint8_t, 16> rows{
        0x00, 0x00, 0xff, 0x00, 0x01, 0x80, 0xff, 0xff,
        0x02, 0x10, 0x7f, 0x10, 0x80, 0x80, 0xfe, 0xff,
    };
    std::array<uint8_t, 128> pitched;
    pitched.fill(0xcc);
    std::copy_n(rows.begin(), 8, pitched.begin());
    std::copy_n(rows.begin() + 8, 8, pitched.begin() + 64);
    const gpu::TextureDesc linear{.format = 0x35, .width = 4, .height = 2, .pitch = 64, .linear = true};
    if (!DecodeMatches(linear, 0, pitched.data(), rows, 8)) return 1;

    const gpu::TextureDesc swizzled{.format = 0x32, .width = 4, .height = 2, .levels = 2};
    constexpr std::array<uint8_t, 20> morton{
        0x00, 0x00, 0xff, 0x00, 0x02, 0x10, 0x7f, 0x10,
        0x01, 0x80, 0xff, 0xff, 0x80, 0x80, 0xfe, 0xff,
        0x00, 0x42, 0x01, 0x42,
    };
    constexpr std::array<uint8_t, 4> mip{0x00, 0x42, 0x01, 0x42};
    if (!DecodeMatches(swizzled, 0, morton.data(), rows, 8) ||
        !DecodeMatches(swizzled, 1, morton.data(), mip, 4)) return 1;

    constexpr std::array<uint8_t, 3> l8{0x12, 0xe9, 0xcc};
    constexpr std::array<uint8_t, 8> bgra{0x12, 0x12, 0x12, 0xff, 0xe9, 0xe9, 0xe9, 0xff};
    const gpu::TextureDesc luminance8{.format = 0x00, .width = 2};
    return DecodeMatches(luminance8, 0, l8.data(), bgra, 8) ? 0 : 1;
}

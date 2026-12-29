#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "app/image_decode.h"

namespace fs = std::filesystem;

namespace {

uint32_t Crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

uint32_t Adler32(const std::vector<uint8_t>& data) {
    uint32_t s1 = 1, s2 = 0;
    for (uint8_t b : data) {
        s1 = (s1 + b) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

void PushBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t((v >> 24) & 0xFF));
    out.push_back(uint8_t((v >> 16) & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
    out.push_back(uint8_t(v & 0xFF));
}

void PushChunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& payload) {
    PushBe32(out, uint32_t(payload.size()));
    std::vector<uint8_t> body;
    body.reserve(4 + payload.size());
    body.insert(body.end(), type, type + 4);
    body.insert(body.end(), payload.begin(), payload.end());
    out.insert(out.end(), body.begin(), body.end());
    PushBe32(out, Crc32(body.data(), body.size()));
}

// Wraps raw filtered scanlines into a valid zlib stream with one stored deflate block.
std::vector<uint8_t> ZlibStored(const std::vector<uint8_t>& raw) {
    assert(raw.size() <= 0xFFFFu);
    std::vector<uint8_t> z;
    z.push_back(0x78);  // CMF: deflate, 32K window
    z.push_back(0x01);  // FLG: no dict, fastest (valid FCHECK)
    z.push_back(0x01);  // BFINAL=1, BTYPE=00 (stored)
    const uint16_t len = uint16_t(raw.size());
    const uint16_t nlen = uint16_t(~len);
    z.push_back(uint8_t(len & 0xFF));
    z.push_back(uint8_t((len >> 8) & 0xFF));
    z.push_back(uint8_t(nlen & 0xFF));
    z.push_back(uint8_t((nlen >> 8) & 0xFF));
    z.insert(z.end(), raw.begin(), raw.end());
    PushBe32(z, Adler32(raw));
    return z;
}

std::vector<uint8_t> MakePng(uint32_t w, uint32_t h, uint8_t colour_type, const std::vector<uint8_t>& raw_scanlines,
                             const std::vector<uint8_t>& plte = {}, const std::vector<uint8_t>& trns = {}) {
    static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    std::vector<uint8_t> png(kSig, kSig + 8);
    std::vector<uint8_t> ihdr;
    PushBe32(ihdr, w);
    PushBe32(ihdr, h);
    ihdr.push_back(8);            // bit depth
    ihdr.push_back(colour_type);
    ihdr.push_back(0);            // compression
    ihdr.push_back(0);            // filter
    ihdr.push_back(0);            // non-interlaced
    PushChunk(png, "IHDR", ihdr);
    if (!plte.empty()) PushChunk(png, "PLTE", plte);
    if (!trns.empty()) PushChunk(png, "tRNS", trns);
    PushChunk(png, "IDAT", ZlibStored(raw_scanlines));
    PushChunk(png, "IEND", {});
    return png;
}

void WriteBytes(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    assert(out && "failed to open temp test file for writing");
    if (!bytes.empty()) out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    out.close();
    assert(out && "failed to write temp test file");
}

void ExpectInvalid(const fs::path& path) {
    std::vector<uint8_t> rgba{1, 2, 3, 4};
    uint32_t w = 99, h = 77;
    assert(!app::DecodePng(path, rgba, w, h));
    assert(rgba.empty());
    assert(w == 0 && h == 0);
}

}  // namespace

int main(int argc, char** argv) {
    const fs::path dir = argc >= 2 ? fs::path(argv[1]) : (fs::temp_directory_path() / "xber-png-decode-test");
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    assert(!ec);

    // 1. RGBA8 (colour type 6) with straight alpha (opaque, semi-transparent, fully transparent).
    {
        const std::vector<uint8_t> scanlines = {
            0, 255, 0, 0, 255,   0, 255, 0, 128,
            0, 10, 20, 250, 0,   12, 34, 56, 200,
        };
        const fs::path file = dir / "rgba8.png";
        WriteBytes(file, MakePng(2, 2, 6, scanlines));
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        assert(app::DecodePng(file, rgba, w, h));
        assert(w == 2 && h == 2);
        const std::vector<uint8_t> expected = {
            255, 0, 0, 255,   0, 255, 0, 128,
            10, 20, 250, 0,   12, 34, 56, 200,
        };
        assert(rgba == expected);
#ifdef _WIN32
        std::vector<uint32_t> splash;
        assert(app::DecodeWicPbgra(file, splash, w, h));
        assert(w == 2 && h == 2 && splash.size() == 4);
        assert(splash[0] == 0xffff0000u && splash[1] == 0x80008000u && splash[2] == 0);
#endif
    }

    // 2. RGB8 (colour type 2) expands to opaque RGBA8.
    {
        const std::vector<uint8_t> scanlines = {0, 100, 150, 200, 10, 20, 30};
        const fs::path file = dir / "rgb8.png";
        WriteBytes(file, MakePng(2, 1, 2, scanlines));
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        assert(app::DecodePng(file, rgba, w, h));
        assert(w == 2 && h == 1);
        const std::vector<uint8_t> expected = {100, 150, 200, 255, 10, 20, 30, 255};
        assert(rgba == expected);
    }

    // 3. Palette (colour type 3) with tRNS alpha.
    {
        const std::vector<uint8_t> plte = {255, 0, 0, 0, 0, 255};
        const std::vector<uint8_t> trns = {0, 180};
        const std::vector<uint8_t> scanlines = {0, 0, 1};
        const fs::path file = dir / "palette.png";
        WriteBytes(file, MakePng(2, 1, 3, scanlines, plte, trns));
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        assert(app::DecodePng(file, rgba, w, h));
        assert(w == 2 && h == 1);
        const std::vector<uint8_t> expected = {255, 0, 0, 0, 0, 0, 255, 180};
        assert(rgba == expected);
    }

    // 4. Greyscale + Alpha (colour type 4).
    {
        const std::vector<uint8_t> scanlines = {0, 80, 255, 200, 64};
        const fs::path file = dir / "grey_alpha.png";
        WriteBytes(file, MakePng(2, 1, 4, scanlines));
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        assert(app::DecodePng(file, rgba, w, h));
        assert(w == 2 && h == 1);
        const std::vector<uint8_t> expected = {80, 80, 80, 255, 200, 200, 200, 64};
        assert(rgba == expected);
    }

    // 5. Invalid inputs must fail cleanly and clear output parameters.
    ExpectInvalid(dir / "does-not-exist.png");

    const fs::path empty_file = dir / "empty.png";
    WriteBytes(empty_file, {});
    ExpectInvalid(empty_file);

    const fs::path bmp_file = dir / "not_png.bmp";
    WriteBytes(bmp_file, {'B', 'M', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    ExpectInvalid(bmp_file);

    const std::vector<uint8_t> valid = MakePng(1, 1, 6, {0, 1, 2, 3, 4});
    const fs::path truncated_file = dir / "truncated.png";
    WriteBytes(truncated_file, std::vector<uint8_t>(valid.begin(), valid.begin() + 20));
    ExpectInvalid(truncated_file);

    const fs::path bad_crc_file = dir / "bad_crc.png";
    std::vector<uint8_t> bad_crc = valid;
    bad_crc[8 + 4 + 4 + 13] ^= 0xFF;  // Flip a byte in IHDR CRC.
    WriteBytes(bad_crc_file, bad_crc);
    ExpectInvalid(bad_crc_file);

    const fs::path bad_idat_file = dir / "bad_idat.png";
    std::vector<uint8_t> bad_idat;
    static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    bad_idat.insert(bad_idat.end(), kSig, kSig + 8);
    std::vector<uint8_t> ihdr;
    PushBe32(ihdr, 1);
    PushBe32(ihdr, 1);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    PushChunk(bad_idat, "IHDR", ihdr);
    PushChunk(bad_idat, "IDAT", {0xDE, 0xAD, 0xBE, 0xEF});
    PushChunk(bad_idat, "IEND", {});
    WriteBytes(bad_idat_file, bad_idat);
    ExpectInvalid(bad_idat_file);

    fs::remove_all(dir, ec);
    std::cout << "PASS: png_decode (RGBA8 straight alpha, RGB8, palette+tRNS, grey+alpha, invalid inputs)\n";
    return 0;
}

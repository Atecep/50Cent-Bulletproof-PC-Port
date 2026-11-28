#include "controller_icons.h"

#include "app/app.h"
#include "core/desktop_input.h"
#include "core/log.h"
#include "input_system.h"

#include <SDL3/SDL.h>
#include <fstream>
#include <memory>
#include <span>
#include <vector>

namespace controller_icons {
namespace {

enum OverlayVariant : uint32_t {
    kNone = 0,
    kXbox360 = 1,
    kPlayStation = 2,
};

std::vector<uint8_t> playstationPixels;
std::vector<uint8_t> xbox360Pixels;

uint64_t Fingerprint(std::span<const uint8_t> bytes) {
    uint64_t hash = 14695981039346656037ull;
    for (auto byte : bytes) hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}

bool Matches(uint32_t width, uint32_t height, const uint8_t* indices, const uint32_t* palette) {
    // The supported disc has identical copies of buttons_Xbox.xtf in common.ark
    // and subway.ark. Compare both original payloads, independent of guest addresses.
    return (!xbox360Pixels.empty() || !playstationPixels.empty()) && width == kWidth && height == kHeight &&
           Fingerprint({reinterpret_cast<const uint8_t*>(palette), 1024}) == 0x926938ebf5439065ull &&
           Fingerprint({indices, kWidth * kHeight}) == 0xd9b9754e92aa4661ull;
}

uint32_t ActiveVariant() {
    if (ShowingPlayStation()) return kPlayStation;
    if (!xbox360Pixels.empty()) return kXbox360;
    return kNone;
}

void ApplyOverlay(uint8_t* bgra, uint32_t pitch) {
    const uint32_t variant = ActiveVariant();
    if (variant == kPlayStation) Apply(bgra, pitch, playstationPixels.data());
    else if (variant == kXbox360) Apply(bgra, pitch, xbox360Pixels.data());
}

void LoadOverlay(const char* filename, uint64_t expectedHash, const char* label, std::vector<uint8_t>& outPixels) {
    outPixels.clear();
    const auto path = app::ExeDir() / "resources/controller" / filename;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto size = in.tellg();
    if (size <= 0 || size > 65536) {
        LOGW("controller icons: %s overlay absent or invalid; falling back", label);
        return;
    }
    std::vector<uint8_t> png(static_cast<size_t>(size));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(png.data()), size) || Fingerprint(png) != expectedHash) {
        LOGW("controller icons: unexpected %s overlay contents; falling back", label);
        return;
    }
    using Surface = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;
    Surface image(SDL_LoadPNG_IO(SDL_IOFromConstMem(png.data(), png.size()), true), SDL_DestroySurface);
    if (!image || image->w != kWidth || image->h != kHeight) {
        LOGW("controller icons: invalid %s overlay image; falling back", label);
        return;
    }
    Surface bgra(SDL_ConvertSurface(image.get(), SDL_PIXELFORMAT_BGRA32), SDL_DestroySurface);
    if (!bgra) {
        LOGW("controller icons: cannot convert %s overlay; falling back", label);
        return;
    }
    outPixels.resize(kWidth * kHeight * 4);
    const auto* source = static_cast<const uint8_t*>(bgra->pixels);
    for (int y = 0; y < kHeight; ++y)
        std::memcpy(outPixels.data() + y * kWidth * 4, source + y * bgra->pitch, kWidth * 4);
}

}  // namespace

void Load() {
    LoadOverlay("buttons_Xbox360_overlay.png", 0x3e2ec0abd30580f2ull, "Xbox 360", xbox360Pixels);
    LoadOverlay("buttons_PlayStation_overlay.png", 0x24e49486d116556full, "PlayStation", playstationPixels);
}

bool Available() { return !playstationPixels.empty(); }

bool ShowingPlayStation() {
    return Available() && InputSystem_GetPlayStationIcons() && !input::DesktopUsesKeyboardPrompts();
}

const app::IndexedTextureOverlay kOverlay{Matches, ActiveVariant, ApplyOverlay};

}  // namespace controller_icons

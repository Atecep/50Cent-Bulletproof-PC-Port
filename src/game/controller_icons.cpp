#include "controller_icons.h"

#include "app/app.h"
#include "core/desktop_input.h"
#include "core/log.h"
#include "input_system.h"
#ifdef XBE_VK_TARGET
#include "native_menu_state.h"
#include "prompt_bindings.h"
#endif

#include <SDL3/SDL.h>
#ifdef XBE_VK_TARGET
#include "kernel/kernel.h"
#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#endif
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
    kKeyboard = 3,
};

std::vector<uint8_t> playstationPixels;
std::vector<uint8_t> xbox360Pixels;
std::vector<uint8_t> keyboardPixels;
constexpr int keyScale = 4;
constexpr int controllerScale = 4;
constexpr int keyCellSize = 32 * keyScale;
constexpr int keyboardWidth = 8 * keyCellSize, keyboardHeight = keyCellSize;
#ifdef XBE_VK_TARGET
thread_local std::vector<app::ButtonPrompt> keyDraws;
int keyAtlasRect = -1;
ImFont* keyFont = nullptr;
struct Glyph {
    int width = 0, height = 0, top = 0, left = 0, advance = 0;
    std::vector<uint8_t> alpha;
};
std::array<Glyph, 128> glyphs;
thread_local std::array<std::string, kRects.size()> keyboardLabels;
thread_local uint32_t keyboardVariant = kKeyboard;

constexpr std::string_view mouseNames[] = {"Mouse Left", "Mouse Right", "Mouse Middle",
    "Mouse X1", "Mouse X2", "Wheel Up", "Wheel Down"};

int SpriteCell(std::string_view binding) {
    const auto mouse = std::find(std::begin(mouseNames), std::end(mouseNames), binding);
    return mouse == std::end(mouseNames) ? 0 : 1 + int(mouse - std::begin(mouseNames));
}

std::string KeyLabel(std::string_view binding) {
    std::string label(binding);
    if (label.starts_with("Left ")) label.replace(0, 5, "L.");
    if (label.starts_with("Right ")) label.replace(0, 6, "R.");
    for (char& c : label) c = char(std::toupper(static_cast<unsigned char>(c)));
    return label;
}

uint32_t KeyboardVariant() {
    using enum prompts::Control;
    using prompts::Context;
    using input::DesktopAction;
    const auto descriptor = native_menu::Descriptor(kernel::R32);
    Context menu = Context::Menu;
    if (descriptor == native_menu::CodesTextEntry) menu = Context::PdaTextEntry;
    else if (descriptor == native_menu::PdaMessages) menu = Context::PdaMessages;
    else if (descriptor == native_menu::PdaMusicList) menu = Context::PdaMusicList;
    const bool gameplay = input::DesktopGameplayActive();
    const auto context = gameplay ? Context::Gameplay : menu;
    const auto key = [&](prompts::Control button) { return prompts::KeyboardLabel({context, button}); };
    const auto gameKey = [&](prompts::Control button) { return prompts::KeyboardLabel({Context::Gameplay, button}); };
    std::array<std::string, kRects.size()> labels{
        key(A), gameplay ? key(Y) : "Left Shift",
        key(X), key(B), gameplay ? "Esc" : "Enter", "Esc",
        gameKey(LT), gameKey(RT), gameKey(White), gameKey(Black),
        "Up", "Down", "Left", "Right",
        gameplay ? input::DesktopBindingName(DesktopAction::Forward) : "",
        ""
    };
    if (labels != keyboardLabels) {
        keyboardLabels = std::move(labels);
        if (++keyboardVariant < kKeyboard) keyboardVariant = kKeyboard;
    }
    return keyboardVariant;
}

void PaintKeyLabel(uint8_t* cell, uint32_t pitch, std::string_view binding) {
    const auto& fallback = glyphs['?'];
    const auto glyph = [&](unsigned char c) -> const Glyph& { return c < glyphs.size() ? glyphs[c] : fallback; };
    const auto label = KeyLabel(binding);
    int advance = 0, top = 128, bottom = -128, left = 128, right = -128;
    for (const auto c : label) {
        const auto& g = glyph(c);
        if (g.width && g.height) {
            top = std::min(top, g.top);
            bottom = std::max(bottom, g.top + g.height);
            left = std::min(left, advance + g.left);
            right = std::max(right, advance + g.left + g.width);
        }
        advance += g.advance;
    }
    if (left >= right || top >= bottom) return;
    const float scale = std::min(14.f * keyScale / (bottom - top), 23.f * keyScale / (right - left));
    const float x0 = 16.f * keyScale - (left + right) * scale / 2;
    const float y0 = 13.5f * keyScale - (top + bottom) * scale / 2;
    int pen = 0;
    for (const auto c : label) {
        const auto& g = glyph(c);
        for (int y = 4 * keyScale; y < 23 * keyScale; ++y) {
            for (int x = 4 * keyScale; x < 28 * keyScale; ++x) {
                unsigned coverage = 0;
                for (const float sy : {.25f, .75f}) {
                    const int gy = int(std::floor((y + sy - y0) / scale)) - g.top;
                    if (gy < 0 || gy >= g.height) continue;
                    for (const float sx : {.25f, .75f}) {
                        const int gx = int(std::floor((x + sx - x0) / scale)) - pen - g.left;
                        if (gx >= 0 && gx < g.width) coverage += g.alpha[gy * g.width + gx];
                    }
                }
                const unsigned alpha = (coverage + 2) / 4;
                auto* pixel = cell + y * pitch + x * 4;
                for (int ch = 0; ch < 3; ++ch)
                    pixel[ch] = uint8_t((pixel[ch] * (255 - alpha) + 255 * alpha + 127) / 255);
            }
        }
        pen += g.advance;
    }
}

void ApplyKeyboard(uint8_t* bgra, uint32_t pitch) {
    for (size_t index = 0; index < kRects.size(); ++index) {
        const auto& label = keyboardLabels[index];
        if (label.empty()) continue;
        const auto& rect = kRects[index];
        const int sprite = SpriteCell(label);
        auto* rectPixels = bgra + rect.y * keyScale * pitch + rect.x * keyScale * 4;
        const int inset = (rect.width - 32) * keyScale / 2;
        for (int y = 0; y < keyCellSize; ++y) {
            auto* row = rectPixels + y * pitch;
            if (inset) std::memset(row, 0, rect.width * keyScale * 4);
            const auto* src = keyboardPixels.data() + (y * keyboardWidth + sprite * keyCellSize) * 4;
            std::memcpy(row + inset * 4, src, keyCellSize * 4);
        }
        if (!sprite) PaintKeyLabel(rectPixels + inset * 4, pitch, label);
    }
}
#endif

uint64_t Fingerprint(std::span<const uint8_t> bytes) {
    uint64_t hash = 14695981039346656037ull;
    for (auto byte : bytes) hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}

bool Matches(uint32_t width, uint32_t height, const uint8_t* indices, const uint32_t* palette) {
    // The supported disc has identical copies of buttons_Xbox.xtf in common.ark
    // and subway.ark. Compare both original payloads, independent of guest addresses.
    return (!xbox360Pixels.empty() || !playstationPixels.empty() || !keyboardPixels.empty()) && width == kWidth && height == kHeight &&
           Fingerprint({reinterpret_cast<const uint8_t*>(palette), 1024}) == 0x926938ebf5439065ull &&
           Fingerprint({indices, kWidth * kHeight}) == 0xd9b9754e92aa4661ull;
}

OverlayVariant SelectedOverlay() {
    if (ShowingKeyboard()) return kKeyboard;
    if (ShowingPlayStation()) return kPlayStation;
    if (!xbox360Pixels.empty()) return kXbox360;
    return kNone;
}

uint32_t ActiveVariant() {
    const auto overlay = SelectedOverlay();
#ifdef XBE_VK_TARGET
    if (overlay == kKeyboard) return KeyboardVariant();
#endif
    return overlay;
}

void ApplyOverlay(uint8_t* bgra, uint32_t pitch, uint32_t variant) {
#ifdef XBE_VK_TARGET
    if (variant >= kKeyboard) {
        ApplyKeyboard(bgra, pitch);
        return;
    }
#endif
    if (variant == kPlayStation) Apply(bgra, pitch, playstationPixels.data(), controllerScale);
    else if (variant == kXbox360) Apply(bgra, pitch, xbox360Pixels.data(), controllerScale);
}

void LoadOverlay(const char* filename, uint64_t expectedHash, const char* label, std::vector<uint8_t>& outPixels,
                 int width = kWidth, int height = kHeight) {
    outPixels.clear();
    const auto path = app::ExeDir() / "resources/controller" / filename;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto size = in.tellg();
    if (size <= 0 || size > 256 * 1024) {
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
    if (!image || image->w != width || image->h != height) {
        LOGW("controller icons: invalid %s overlay image; falling back", label);
        return;
    }
    Surface bgra(SDL_ConvertSurface(image.get(), SDL_PIXELFORMAT_BGRA32), SDL_DestroySurface);
    if (!bgra) {
        LOGW("controller icons: cannot convert %s overlay; falling back", label);
        return;
    }
    outPixels.resize(width * height * 4);
    const auto* source = static_cast<const uint8_t*>(bgra->pixels);
    for (int y = 0; y < height; ++y)
        std::memcpy(outPixels.data() + y * width * 4, source + y * bgra->pitch, width * 4);
}

}  // namespace

void Load() {
    LoadOverlay("buttons_Xbox360_overlay_4x.png", 0x24c9db571baa74efull, "Xbox 360",
                xbox360Pixels, kWidth * controllerScale, kHeight * controllerScale);
    LoadOverlay("buttons_KeyboardMouse_4x.png", 0x4e66a1607c3b9d39ull, "keyboard and mouse",
                keyboardPixels, keyboardWidth, keyboardHeight);
    LoadOverlay("buttons_PlayStation_overlay_4x.png", 0x50c7498b087b7ddbull, "PlayStation",
                playstationPixels, kWidth * controllerScale, kHeight * controllerScale);
}

bool ShowingCustomOverlay() { return SelectedOverlay() != kNone; }

bool Available() { return !playstationPixels.empty(); }

bool ShowingPlayStation() {
    return Available() && InputSystem_GetPlayStationIcons() && !input::DesktopUsesKeyboardPrompts();
}

void InitKeyboardAtlas(void*) {
#ifdef XBE_VK_TARGET
    if (keyboardPixels.empty() || !ImGui::GetCurrentContext()) return;
    auto& atlas = *ImGui::GetIO().Fonts;
    std::ifstream file(app::ExeDir() / "resources/controller/LiberationSans-Bold.ttf",
                       std::ios::binary | std::ios::ate);
    const auto fontSize = file.tellg();
    if (fontSize < 12 || fontSize > 1024 * 1024) return;
    std::vector<uint8_t> fontData(static_cast<size_t>(fontSize));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(fontData.data()), fontSize) ||
        Fingerprint(fontData) != 0xd0821eaeb9b16f0cull) return;

    // Keep the regular ImGui font first. Only keycaps use the bundled bold face.
    if (atlas.Fonts.empty()) atlas.AddFontDefault();
    ImFontConfig fontConfig;
    fontConfig.FontDataOwnedByAtlas = false;
    fontConfig.OversampleH = fontConfig.OversampleV = 1;
    static constexpr ImWchar keyCharacters[] = {0x20, 0x7e, 0};
    keyFont = atlas.AddFontFromMemoryTTF(fontData.data(), int(fontSize), 104.f, &fontConfig, keyCharacters);
    atlas.TexDesiredWidth = 2048;
    keyAtlasRect = atlas.AddCustomRectRegular(keyboardWidth, keyboardHeight);
    unsigned char* pixels;
    int stride, height;
    atlas.GetTexDataAsRGBA32(&pixels, &stride, &height);
    const auto& rect = *atlas.GetCustomRectByIndex(keyAtlasRect);
    if (!pixels || !rect.IsPacked()) {
        keyAtlasRect = -1;
        return;
    }
    auto& font = *keyFont;
    for (unsigned c = 0x20; c < glyphs.size(); ++c) {
        const auto* source = font.FindGlyphNoFallback(ImWchar(c));
        if (!source) continue;
        auto& glyph = glyphs[c];
        const int x = int(std::lround(source->U0 * stride));
        const int y = int(std::lround(source->V0 * height));
        glyph.width = int(std::lround(source->U1 * stride)) - x;
        glyph.height = int(std::lround(source->V1 * height)) - y;
        glyph.left = int(std::lround(source->X0));
        glyph.top = int(std::lround(source->Y0));
        glyph.advance = int(std::lround(source->AdvanceX));
        glyph.alpha.reserve(glyph.width * glyph.height);
        for (int row = 0; row < glyph.height; ++row)
            for (int col = 0; col < glyph.width; ++col)
                glyph.alpha.push_back(pixels[((y + row) * stride + x + col) * 4 + 3]);
    }
    for (int y = 0; y < keyboardHeight; ++y) {
        for (int x = 0; x < keyboardWidth; ++x) {
            const auto* src = keyboardPixels.data() + (y * keyboardWidth + x) * 4;
            auto* dst = pixels + ((rect.Y + y) * stride + rect.X + x) * 4;
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = src[3];
        }
    }
#endif
}

bool ShowingKeyboard() {
#ifdef XBE_VK_TARGET
    return keyAtlasRect >= 0 && input::DesktopUsesKeyboardPrompts();
#else
    return false;
#endif
}

bool QueueKeyboardIcon(std::string_view binding, float x, float y, float width, float height) {
#ifdef XBE_VK_TARGET
    if (ShowingKeyboard() && !binding.empty() && width > 0 && height > 0) {
        const auto screenWidth = kernel::R32(0x00349460);
        const auto screenHeight = kernel::R32(0x00349464);
        if (screenWidth && screenHeight && keyDraws.size() < 256) {
            keyDraws.push_back({std::string(binding), x / screenWidth, y / screenHeight,
                                width / screenWidth, height / screenHeight});
            return true;
        }
    }
#endif
    return false;
}

std::vector<app::ButtonPrompt> TakeKeyboardIcons() {
#ifdef XBE_VK_TARGET
    return std::exchange(keyDraws, {});
#else
    return {};
#endif
}

void DrawKeyboardIcons(std::span<const app::ButtonPrompt> prompts) {
#ifdef XBE_VK_TARGET
    if (prompts.empty()) return;
    if (ShowingKeyboard()) {
        const auto& io = ImGui::GetIO();
        auto& atlas = *io.Fonts;
        const auto& rect = *atlas.GetCustomRectByIndex(keyAtlasRect);
        auto& draw = *ImGui::GetBackgroundDrawList();
        const float aspect = app::PresentationAspect();
        const float height = std::min(io.DisplaySize.y, io.DisplaySize.x / aspect);
        const float width = height * aspect;
        const ImVec2 origin{(io.DisplaySize.x - width) / 2, (io.DisplaySize.y - height) / 2};
        for (const auto& key : prompts) {
            const int cell = SpriteCell(key.binding);
            const float side = std::min(key.width * width, key.height * height);
            const ImVec2 top{origin.x + key.x * width + (key.width * width - side) / 2,
                             origin.y + key.y * height + (key.height * height - side) / 2};
            const float u = float(rect.X + cell * keyCellSize), v = float(rect.Y);
            draw.AddImage(atlas.TexID, top, {top.x + side, top.y + side},
                          {(u + 1.f) / atlas.TexWidth, (v + 1.f) / atlas.TexHeight},
                          {(u + keyCellSize - 1.f) / atlas.TexWidth, (v + keyCellSize - 1.f) / atlas.TexHeight});
            if (cell) continue;
            const auto label = KeyLabel(key.binding);
            auto* font = keyFont;
            float size = side * .55f;
            auto extent = font->CalcTextSizeA(size, 10000, 0, label.c_str());
            if (extent.x > side * .66f) {
                size *= side * .66f / extent.x;
                extent = font->CalcTextSizeA(size, 10000, 0, label.c_str());
            }
            const ImVec2 position{top.x + (side - extent.x) / 2,
                                  top.y + side * (13.5f / 32) - extent.y / 2};
            draw.AddText(font, size, position, IM_COL32_WHITE, label.c_str());
        }
    }
#endif
}

const app::IndexedTextureOverlay kOverlay{Matches, ActiveVariant, nullptr, ApplyOverlay,
    [](uint32_t variant) -> uint32_t { return variant >= kKeyboard ? keyScale : variant != kNone ? controllerScale : 1; }};

}  // namespace controller_icons

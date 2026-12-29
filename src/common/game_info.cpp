#include <SDL3/SDL_init.h>
#include "app/app.h"
#include "../game/controller_icons.h"
#include "bulletproof_metadata.h"
#if defined(__linux__) || defined(XBE_VK_TARGET)
#include "../game/typography.h"
#include "../game/native_audio_settings.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {
struct InterfaceShaders final : gpu::ShaderHooks {
    static constexpr uint8_t Font = 1, Button = 2;
    uint8_t OverlayFlags(const gpu::State& s, const gpu::TextureDesc& d, float aspect,
                         float (&params)[4]) const override {
        if (s.ps || d.width != controller_icons::kWidth || d.height != controller_icons::kHeight ||
            d.format != 0x0B || d.sign || aspect <= 0) return 0;
        params[0] = app::PresentationAspect() / aspect;
        return Button;
    }

    uint8_t TextureFlags(const gpu::State& s, int stage, const gpu::TextureDesc& d) const override {
        if (stage || s.ps || d.format != 0x0B || d.levels != 1 || d.linear || d.cube || d.sign ||
            d.depth != 1 || d.data < mem::kContiguousBase + typography::IndexOffset ||
            d.data >= mem::kContiguousBase + mem::kPhysicalSize) return 0;
        return typography::FontAtlas(kernel::g_base + d.data - typography::IndexOffset, d.width, d.height)
            ? Font : 0;
    }

    std::string Fetched(const gpu::TexInfo& tex, int stage) const override {
        if (stage) return {};
        if (tex.flags == Font) return typography::Coverage;
        if (tex.flags == Button) return controller_icons::ProjectedIcon;
        return {};
    }
};
const InterfaceShaders interfaceShaders;
}

void BulletproofLinuxLoaded();
namespace input {
extern uint32_t mouseSensitivity;
extern bool invertMouseY;
}
#endif

void GraphicsMenu_RenderUi(double fps);
void GraphicsMenu_ProcessPad(int port, input::Pad& pad, input::ControllerCancel cancel);
void InputSystem_Load(const void* table);
void InputSystem_Save(void* table);
extern bool s_invert_y;

namespace {
void SetAppMetadata() {
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, bulletproof_metadata::name);
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_VERSION_STRING, bulletproof_metadata::version);
#if defined(__linux__) || defined(XBE_VK_TARGET)
    gpu::g_shader_hooks = &interfaceShaders;
#endif
    controller_icons::Load();
}
}

// what the runtime asks of the game; strings must be set, hooks may stay null
const app::GameInfo app::kGame = {
    .title = bulletproof_metadata::wide_name,     // window and splash
    .short_title = bulletproof_metadata::wide_name, // message boxes
    .name = L"Bulletproof",                      // window classes, crash dumps, handover event
    .log = "bulletproof",                        // log file prefix
    .settings = "settings.toml",          // settings file beside the exe
    .splash = L"splash",                  // optional splash.png or splash.bmp beside the exe
    .missing = L"Put the game in the assets folder: its disc image (.iso), or default.xbe with its folders beside it.",
    .images = {{"default.xbe", "Bulletproof"}},  // each recompiled xbe and its exe, for title launches
    .options = {
        {"invert_camera_y", &s_invert_y, nullptr},
#if defined(__linux__) || defined(XBE_VK_TARGET)
        {"mouse_sensitivity", nullptr, &input::mouseSensitivity},
        {"invert_mouse_y", &input::invertMouseY, nullptr},
#endif
    },                        // game settings kept in the settings file
#if defined(__linux__) || defined(XBE_VK_TARGET)
    .load = [](const void* table) {
        InputSystem_Load(table);
        if (table) native_audio::Load(*static_cast<const toml::table*>(table));
        else native_audio::saved.reset();
    },
    .save = [](void* table) {
        InputSystem_Save(table);
        if (table) native_audio::Save(*static_cast<toml::table*>(table));
    },
#else
    .load = InputSystem_Load,
    .save = InputSystem_Save,
#endif
    .init = SetAppMetadata,
#if defined(__linux__) || defined(XBE_VK_TARGET)
    .loaded = BulletproofLinuxLoaded,     // restore DSOUND's pure guest table initializers
#else
    .loaded = nullptr,
#endif
    .window = controller_icons::InitKeyboardAtlas,                    // the game window is up
    .message = nullptr,                   // window messages first; true takes one
    .take_button_prompts = controller_icons::TakeKeyboardIcons,
    .draw_button_prompts = controller_icons::DrawKeyboardIcons,
    .ui = GraphicsMenu_RenderUi,          // ImGui drawing each frame
    .pad = GraphicsMenu_ProcessPad,       // changes a polled pad
    .rumble = nullptr,                    // changes a rumble before it is set
    .indexed_texture_overlay = &controller_icons::kOverlay,
    // Pager wallpaper: the title reuses the CPU-written source after CopyRects.
    // Race identified by joeygio in https://github.com/hk21x/50cent-recomp/pull/7.
    .ordered_copy_caller = 0x00114B86,
};

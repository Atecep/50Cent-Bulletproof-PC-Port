#undef NDEBUG
#include <cassert>
#include <filesystem>
#include <toml++/toml.hpp>
#include "app/app.h"
#include "src/game/input_system.h"
#include "src/game/controller_icons.h"
#include "core/log.h"
#include "core/desktop_input.h"
#include <SDL3/SDL.h>

namespace logx { void Write(Level, const char*, ...) {} }

namespace {
int saves = 0;
std::filesystem::path exe_dir;
}
namespace app {
void Save() { ++saves; }
std::filesystem::path ExeDir() { return exe_dir; }
}

int main() {
    assert(InputSystem_GetL3Crouch());
    for (const auto* legacy : {"modern", "classic", "Classic Xbox"}) {
        toml::table table{{"controller_profile", legacy}, {"invert_camera_y", true}};
        const bool enabled = std::string_view(legacy) == "modern";
        InputSystem_Load(&table);
        assert(InputSystem_GetL3Crouch() == enabled);
        InputSystem_Save(&table);
        assert(!table.contains("controller_profile"));
        assert(table["l3_crouch"].value_exact<bool>() == enabled);
        assert(table["invert_camera_y"].value_exact<bool>() == true);
    }

    toml::table table{{"controller_profile", 1}};
    InputSystem_Load(&table);
    assert(!InputSystem_GetL3Crouch());
    table.insert("l3_crouch", true);
    InputSystem_Load(&table);
    assert(InputSystem_GetL3Crouch());
    assert(saves == 0);

    assert(input::AssignDesktopBinding(input::DesktopAction::Forward, SDL_SCANCODE_I)
           == input::BindingResult::Applied);
    assert(input::AssignDesktopBinding(input::DesktopAction::Inventory, -SDL_BUTTON_X2)
           == input::BindingResult::Applied);
    constexpr auto previous = input::DesktopAction::PreviousTrack;
    constexpr auto next = input::DesktopAction::NextTrack;
    assert(input::AssignDesktopBinding(previous, SDL_SCANCODE_J) == input::BindingResult::Applied);
    assert(input::AssignDesktopBinding(next, SDL_SCANCODE_K) == input::BindingResult::Applied);
    InputSystem_Save(&table);
    assert(table["keyboard_bindings"]["previous_track"].value<int>() == SDL_SCANCODE_J);
    assert(table["keyboard_bindings"]["next_track"].value<int>() == SDL_SCANCODE_K);
    input::ResetDesktopBindings();
    InputSystem_Load(&table);
    assert(input::GetDesktopBindings()[0] == SDL_SCANCODE_I);
    assert(input::GetDesktopBindings()[static_cast<unsigned>(input::DesktopAction::Inventory)] == -SDL_BUTTON_X2);
    assert(input::GetDesktopBindings()[static_cast<unsigned>(previous)] == SDL_SCANCODE_J);
    assert(input::GetDesktopBindings()[static_cast<unsigned>(next)] == SDL_SCANCODE_K);
    const toml::table legacyBindings{{"keyboard_bindings", toml::table{{"move_forward", SDL_SCANCODE_I}}}};
    InputSystem_Load(&legacyBindings);
    assert(input::GetDesktopBindings()[0] == SDL_SCANCODE_I);
    assert(input::GetDesktopBindings()[static_cast<unsigned>(input::DesktopAction::Inventory)] == SDL_SCANCODE_TAB);

    assert(input::GetDesktopBindings()[static_cast<unsigned>(previous)] == SDL_SCANCODE_LEFT);
    assert(input::GetDesktopBindings()[static_cast<unsigned>(next)] == SDL_SCANCODE_RIGHT);

    input::Pad physical{};
    physical.connected = true;
    physical.buttons = 0x0032 | 0x0040 | 0x0080;
    physical.analog[1] = 31;
    physical.analog[6] = 90;
    auto pad = physical;
    InputSystem_ProcessPad(0, pad);
    assert(pad.buttons == physical.buttons);
    assert(pad.analog[1] == 31 && pad.analog[6] == 255);
    assert(saves == 0 && InputSystem_GetL3Crouch());

    InputSystem_SetL3Crouch(false);
    InputSystem_SetL3Crouch(false);
    assert(saves == 1);
    pad = physical;
    InputSystem_ProcessPad(0, pad);
    assert(pad.buttons == physical.buttons);
    assert(pad.analog[1] == 31 && pad.analog[6] == 90);
    InputSystem_Load(nullptr);
    assert(InputSystem_GetL3Crouch());
    assert(!InputSystem_GetPlayStationIcons());
    InputSystem_SetPlayStationIcons(true);
    InputSystem_SetPlayStationIcons(true);
    assert(saves == 2);
    InputSystem_Save(&table);
    assert(table["button_icons"].value_exact<std::string_view>() == "playstation");
    InputSystem_Load(&table);
    assert(InputSystem_GetPlayStationIcons());
    table.insert_or_assign("button_icons", 42);
    InputSystem_Load(&table);
    assert(!InputSystem_GetPlayStationIcons());
    InputSystem_Save(&table);
    assert(table["button_icons"].value_exact<std::string_view>() == "xbox");

    const auto source = std::filesystem::path(__FILE__).parent_path().parent_path();
    exe_dir = source / "tests";
    InputSystem_SetPlayStationIcons(true);
    input::PreferController();
    controller_icons::Load();
    assert(!controller_icons::ShowingPlayStation());
    exe_dir = source;
    controller_icons::Load();
    assert(controller_icons::Available() && controller_icons::ShowingPlayStation());
    const std::array<uint8_t, controller_icons::kWidth * controller_icons::kHeight> unrelated_indices{};
    const std::array<uint32_t, 256> unrelated_palette{};
    assert(!controller_icons::kOverlay.matches(controller_icons::kWidth, controller_icons::kHeight,
                                               unrelated_indices.data(), unrelated_palette.data()));
    SDL_Event event{};
    event.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    input::DesktopEvent(event);
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.scancode = SDL_SCANCODE_RETURN;
    event.key.down = true;
    input::DesktopEvent(event);
    assert(!controller_icons::ShowingPlayStation() && InputSystem_GetPlayStationIcons());
    input::PreferController();
    assert(controller_icons::ShowingPlayStation());
    InputSystem_SetPlayStationIcons(false);
    assert(!controller_icons::ShowingPlayStation());

    // A replacement clears the old pixel even where the supplied art is
    // transparent. The alternate arrows, plus and ring retain their bytes.
    constexpr int pitch = controller_icons::kWidth * 4 + 16;
    std::array<uint8_t, pitch * controller_icons::kHeight> atlas;
    atlas.fill(0xA7);
    std::array<uint8_t, controller_icons::kWidth * controller_icons::kHeight * 4> overlay{};
    overlay[(32 * controller_icons::kWidth + 160) * 4 + 3] = 0xFF;
    // Opposite D-pad directions occupy corresponding rows in each column.
    for (int i = 10; i < 14; ++i) {
        const auto rect = controller_icons::kRects[i];
        assert(rect.width == 32 && rect.x == (i < 12 ? 32 : 0));
        assert(rect.y == (i % 2) * 32);
        overlay[(rect.y * controller_icons::kWidth + rect.x) * 4] = i;
    }
    controller_icons::Apply(atlas.data(), pitch, overlay.data());
    assert(atlas[0] == 12 && atlas[32 * pitch] == 13);
    assert(atlas[128] == 10 && atlas[32 * pitch + 128] == 11);
    assert(atlas[32 * pitch + 160 * 4 + 3] == 0xFF);
    assert(atlas[32 * pitch + 161 * 4 + 3] == 0x00);
    assert(atlas[32 * pitch + 255 * 4 + 3] == 0x00);
    for (const int x : {64, 96, 448, 479, 511, 512})
        assert(atlas[32 * pitch + x * 4 + 3] == 0xA7);
}

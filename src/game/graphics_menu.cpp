#include "graphics_menu.h"
#include "input_system.h"
#include "controller_icons.h"
#include "native_menu_state.h"
#include <imgui.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#if defined(__linux__) || defined(XBE_VK_TARGET)
#include "core/desktop_input.h"
#else
namespace input {
extern uint32_t mouseSensitivity;
extern bool invertMouseY;
}
#endif
#include "kernel/kernel.h"

// Modern Invert Camera Y option (default: false = modern standard, stick UP looks UP)
bool s_invert_y = false;

namespace {

const char* ViewControlsPrompt() {
    if (input::DesktopUsesKeyboardPrompts()) return "(Enter) View";
    return controller_icons::ShowingPlayStation() ? "\x01 View" : "(A) View";
}

struct ResPreset {
    uint32_t width;
    uint32_t height;
};

static constexpr ResPreset kPresets[] = {
    {0, 0}, {1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160},
};

static const char* kAspectOptions[] = {"auto", "4:3", "16:9", "21:9"};
static const char* kDisplayModeNames[] = {"Fullscreen", "Borderless", "Windowed"};

struct FpsPreset {
    const char* label;
    uint32_t cap;
};

// Frame rate presets: 30, 60, 90, 120 FPS.
// 60 FPS standard default. Unlimited removed from normal menu.
static const FpsPreset kFpsPresets[] = {
    {"30 FPS", 30},
    {"60 FPS", 60},
    {"90 FPS", 90},
    {"120 FPS", 120},
};

static bool s_initialized = false;

constexpr int kControllerReferenceRows = 7;
constexpr int kKeyboardReferenceRows = 6;

static int s_native_select = -1;

// Controller settings and control reference
static int s_controls_page = 0;
static int s_controls_nav_index = 0;
static bool s_was_in_controls_menu = false;

// Keyboard & Mouse submenu state
static uint32_t s_kbm_descriptor = 0;
static int s_kbm_transition = 0;

// PC Port Settings submenu state
enum class PcPortPage { Root, Display, Graphics, Cinematics, Gameplay };
static uint32_t s_pc_descriptor = 0;
static int s_pc_transition = 0;
static PcPortPage s_pc_page = PcPortPage::Root;
static int s_pc_nav_index = 0;
static bool s_was_in_pc_menu = false;

#if defined(__linux__) || defined(XBE_VK_TARGET)
bool s_binding_capture = false;
const char* s_binding_prompt = "Press a key...";
constexpr const char* kBindingActions[] = {
    "Move Forward", "Move Backward", "Move Left", "Move Right", "Walk",
    "Fire", "Jump", "Reload / Action", "Crouch", "Evade / Dive",
    "Grab / Hostage / Melee", "Heal / Painkiller", "Weapon Inventory",
    "Previous Track", "Next Track"
};
constexpr int kFirstBindingPage = 3;
constexpr int kBindingCount = static_cast<int>(input::DesktopAction::Count);
static_assert(std::size(kBindingActions) == kBindingCount);
constexpr int kBindingsPerPage = 7;
constexpr int kBindingRows = kBindingCount + 2;
constexpr int kBindingPages = (kBindingRows + kBindingsPerPage - 1) / kBindingsPerPage;

#endif
static int s_kbm_page = 0;
static int s_kbm_nav_index = 0;
static bool s_was_in_kbm_menu = false;
#if defined(__linux__) || defined(XBE_VK_TARGET)
int BindingPageStart() { return (s_kbm_page - kFirstBindingPage) * kBindingsPerPage; }
int BindingPageRows() { return std::min(kBindingsPerPage, kBindingRows - BindingPageStart()); }
#endif

int MoveMenuRow(int row, int count, bool up) {
    return (row + (up ? count - 1 : 1)) % count;
}

static int s_main_menu_row = -1;
static bool s_exit_confirming = false;
static int s_exit_confirm_row = 0;  // 0 = No, 1 = Yes, Exit Game

// Options menu navigation state
static int s_options_nav_index = 0;
static bool s_was_in_options_menu = false;
static uint32_t s_options_controller = 0;

// Pending settings being edited in Audio/Video menu
static app::DisplayMode s_pending_mode = app::DisplayMode::Borderless;
static uint32_t s_pending_width = 0;
static uint32_t s_pending_height = 0;
static int s_pending_preset = 0;
static int s_pending_fps_idx = 1;  // 60 FPS standard default
static int s_pending_aspect_idx = 0;
static bool s_pending_vsync = true;
static int s_pending_scale = 100;

// Confirmation dialog state (15-second countdown)
static bool s_confirming = false;
static bool s_display_apply_failed = false;
static int s_confirm_selection = 0;  // 0 = Keep Changes, 1 = Revert Now
static app::Settings s_revert_settings;
static std::chrono::steady_clock::time_point s_confirm_deadline;

// Physical gamepad edge detection
static input::Pad s_prev_pad = {};
static bool s_resume_requested = false;
static native_menu::ActionReleaseGuard s_action_release;
static std::mutex s_sound_mutex;
static std::vector<int> s_pending_sounds;

void QueueMenuSound(MenuSound sound) {
    std::lock_guard lock(s_sound_mutex);
    if (s_pending_sounds.size() < 8) {
        s_pending_sounds.push_back(static_cast<int>(sound));
    }
}

enum class GameMenuState { None, AudioVideoMenu, CameraMenu, ControlsMenu, KeyboardMouseMenu, PcPortSettingsMenu, OptionsMenu, MainMenu };
static GameMenuState s_prev_menu_state = GameMenuState::None;

static GameMenuState GetCurrentMenuState() {
    if (!kernel::HostPtr(0)) return GameMenuState::None;
    // Native pagerState is 1 while opening and 2 when the PDA is active.
    const uint32_t pager_state = kernel::R32(0x00329A10);
    if (pager_state != 1 && pager_state != 2) return GameMenuState::None;
    // Active descriptor belongs to the top controller on the MenuManager stack.
    const auto active_menu=native_menu::Descriptor([](uint32_t a){return kernel::R32(a);});
    if (active_menu == native_menu::MainMenuDescriptor) return GameMenuState::MainMenu;
    if (active_menu==0x00332B14) return GameMenuState::AudioVideoMenu;
    if (active_menu==0x003329AC) return GameMenuState::ControlsMenu;
    if (active_menu && active_menu == s_kbm_descriptor) return GameMenuState::KeyboardMouseMenu;
    if (active_menu && active_menu == s_pc_descriptor) return GameMenuState::PcPortSettingsMenu;
    if (active_menu==0x00333384 || active_menu==0x00332A60 || active_menu==0x0033321C) return GameMenuState::CameraMenu;
    if (active_menu==0x003328F8 || active_menu==0x00332844) return GameMenuState::OptionsMenu;
    return GameMenuState::None;
}

void SetPendingResolution(app::Mode mode) {
    const auto selected = app::ResolutionForAspect(mode, kAspectOptions[s_pending_aspect_idx]);
    s_pending_width = selected.width;
    s_pending_height = selected.height;
}

std::string PendingResolutionLabel() {
    if (!s_pending_width || !s_pending_height) return "Auto";
    return std::to_string(s_pending_width) + "x" + std::to_string(s_pending_height);
}

void SyncPendingWithActive() {
    const auto& cur = app::Get();
    s_pending_mode = cur.display_mode;
    s_pending_width = cur.width;
    s_pending_height = cur.height;
    s_pending_vsync = cur.vsync;
    s_pending_scale = int(cur.render_percent);

    s_pending_preset = -1;
    for (int i = 0; i < int(std::size(kPresets)); i++) {
        if (kPresets[i].height == cur.height && (kPresets[i].width == cur.width ||
            (cur.height && cur.width == cur.height * 4 / 3) ||
            (cur.width && cur.width == app::UltrawideWidth(cur.height)))) {
            s_pending_preset = i;
            break;
        }
    }

    s_pending_fps_idx = 1;  // Default 60 FPS
    for (int i = 0; i < int(std::size(kFpsPresets)); i++) {
        if (kFpsPresets[i].cap == cur.fps_cap) {
            s_pending_fps_idx = i;
            break;
        }
    }

    s_pending_aspect_idx = 0;
    for (int i = 0; i < int(std::size(kAspectOptions)); i++) {
        if (cur.aspect_ratio == kAspectOptions[i]) {
            s_pending_aspect_idx = i;
            break;
        }
    }
    SetPendingResolution({cur.width, cur.height});
}

bool HasPendingChanges() {
    const auto& cur = app::Get();
    if (s_pending_mode != cur.display_mode) return true;
    const auto mode = app::ResolutionForAspect({cur.width, cur.height}, cur.aspect_ratio);
    if (s_pending_width != mode.width || s_pending_height != mode.height) return true;
    if (kFpsPresets[s_pending_fps_idx].cap != cur.fps_cap) return true;
    if (std::string(kAspectOptions[s_pending_aspect_idx]) != cur.aspect_ratio) return true;
    if (s_pending_vsync != cur.vsync) return true;
    return false;
}

void ApplyPendingSettings() {
    s_display_apply_failed = false;
    s_revert_settings = app::Get();

    auto& cur = app::Get();
    cur.display_mode = s_pending_mode;
    cur.width = s_pending_width;
    cur.height = s_pending_height;
    cur.fps_cap = kFpsPresets[s_pending_fps_idx].cap;
    cur.aspect_ratio = kAspectOptions[s_pending_aspect_idx];
    cur.vsync = s_pending_vsync;
    cur.render_percent = uint32_t(s_pending_scale);

    LOGI("graphics_menu: applying settings (mode=%s, %ux%u, fps_cap=%u, aspect=%s, vsync=%d, scale=%u%%)",
         kDisplayModeNames[uint32_t(cur.display_mode)], cur.width, cur.height, cur.fps_cap,
         cur.aspect_ratio.c_str(), int(cur.vsync), cur.render_percent);

    app::ApplyDisplay();

    // Start 15-second confirmation countdown
    s_confirming = true;
    s_confirm_selection = 0;  // Default to Keep Changes
    s_native_select = 0;
    s_confirm_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
}

void ConfirmNewSettings() {
#if !defined(_WIN32) || defined(XBE_VK_TARGET)
    if (app::LastDisplayApply() != app::DisplayApplyResult::Applied) return;
#endif
    LOGI("graphics_menu: new display settings confirmed by user; saving to settings.toml");
    app::Save();
    s_confirming = false;
    s_native_select = 0;
    SyncPendingWithActive();
}

void RevertSettings() {
    LOGI("graphics_menu: reverting display settings to previous configuration");
    app::Get() = s_revert_settings;
    app::ApplyDisplay();
    s_confirming = false;
    s_native_select = 0;
    SyncPendingWithActive();
}

bool AdjustVideoSlot(int slot, int direction) {
    s_display_apply_failed = false;
    switch (slot) {
        case 4: {  // Resolution
            int num = int(std::size(kPresets));
            if (s_pending_preset < 0) s_pending_preset = 0;
            do {
                s_pending_preset = (s_pending_preset + direction + num) % num;
            } while (kPresets[s_pending_preset].height == 720 &&
                     std::string_view(kAspectOptions[s_pending_aspect_idx]) == "21:9");
            SetPendingResolution({kPresets[s_pending_preset].width, kPresets[s_pending_preset].height});
            return true;
        }
        case 5: {  // Window Mode
            int mode = int(s_pending_mode);
            mode = (mode + direction + 3) % 3;
            s_pending_mode = app::DisplayMode(mode);
            return true;
        }
        case 6: {  // Frame Rate Lock
            int num = int(std::size(kFpsPresets));
            s_pending_fps_idx = (s_pending_fps_idx + direction + num) % num;
            return true;
        }
        case 7: {  // V-Sync
            s_pending_vsync = !s_pending_vsync;
            return true;
        }
        case 8: {  // Aspect Ratio
            int num = int(std::size(kAspectOptions));
            s_pending_aspect_idx = (s_pending_aspect_idx + direction + num) % num;
            if (s_pending_preset == 1 && std::string_view(kAspectOptions[s_pending_aspect_idx]) == "21:9")
                ++s_pending_preset;  // First ultrawide preset is 1080p.
            if (s_pending_preset >= 0)
                SetPendingResolution({kPresets[s_pending_preset].width, kPresets[s_pending_preset].height});
            return true;
        }
        case 9: {  // 3D Render Scale
            const int prev = s_pending_scale;
            s_pending_scale = std::clamp(s_pending_scale + direction * 10, 50, 200);
            return s_pending_scale != prev;
        }
        case 10:  // Actions are activated by A, not by left/right.
            return false;
        default:
            return false;
    }
}

void CycleRenderScalePreset() {
    const int kScalePresets[] = {50, 75, 100, 125, 150, 200};
    int next_idx = 0;
    for (int i = 0; i < int(std::size(kScalePresets)); i++) {
        if (s_pending_scale < kScalePresets[i]) {
            next_idx = i;
            break;
        }
    }
    s_pending_scale = kScalePresets[next_idx];
}

void SyncNativeCameraInvertY() {
    auto* base=static_cast<uint8_t*>(kernel::HostPtr(0));
    if(!base)return;
    auto& flag=base[0x0032346E];
    static bool was_camera=false;
    const bool camera=GetCurrentMenuState()==GameMenuState::CameraMenu;
    if(!camera || !was_camera) {
        // Guest initialization writes the console default later than host
        // startup. It must not silently turn a saved modern preference on.
        flag=s_invert_y?1:0;
    } else if((flag!=0)!=s_invert_y) {
        s_invert_y=flag!=0;app::Save();
        LOGI("camera: native Controls preference saved: invert_y=%d",int(s_invert_y));
    }
    was_camera=camera;
}

}  // namespace

uint32_t GraphicsMenu_KeyboardDescriptor() { return s_kbm_descriptor; }
void GraphicsMenu_SetKeyboardDescriptor(uint32_t desc) { s_kbm_descriptor = desc; }
int GraphicsMenu_TakeKeyboardTransition() {
    const auto result = s_kbm_transition;
    s_kbm_transition = 0;
    return result;
}

uint32_t GraphicsMenu_PcPortDescriptor() { return s_pc_descriptor; }
void GraphicsMenu_SetPcPortDescriptor(uint32_t desc) { s_pc_descriptor = desc; }
int GraphicsMenu_TakePcPortTransition() {
    const auto result = s_pc_transition;
    s_pc_transition = 0;
    return result;
}

void GraphicsMenu_Init() {
    SyncPendingWithActive();
    s_initialized = true;
}

bool GraphicsMenu_IsOpen() {
    return s_confirming;
}

void GraphicsMenu_SetOpen(bool open) {
    (void)open;
}

bool GraphicsMenu_GetInvertY() {
    return s_invert_y;
}

void GraphicsMenu_SetInvertY(bool invert) {
    s_invert_y = invert;
    app::Save();

    uint8_t* base = static_cast<uint8_t*>(kernel::HostPtr(0));
    if (base) {
        *reinterpret_cast<uint8_t*>(base + 0x0032346E) = s_invert_y ? 1 : 0;
    }
}

void GraphicsMenu_ProcessPad(int port, input::Pad& pad, input::ControllerCancel cancel) {
    if (!pad.connected || port != 0) return;

    // Always process centralized input system (optional L3 shortcut) first
    InputSystem_ProcessPad(port, pad);

    // At Title Screen, pressing Enter/A triggers START so the game begins
    const auto active_desc = native_menu::Descriptor([](uint32_t a){return kernel::R32(a);});
    bool gameplay = false;
#if defined(__linux__) || defined(XBE_VK_TARGET)
    gameplay = input::DesktopGameplayActive();
    if (!gameplay && native_menu::PdaHasKeyboardShift(active_desc) && input::DesktopMenuShift()) {
        pad.analog[3] = 255;
    }
#endif
    const uint8_t* mem_base = static_cast<const uint8_t*>(kernel::HostPtr(0));
    const bool title_press_start = !gameplay && active_desc == 0 && mem_base &&
        mem_base[0x00334270] == 0 && mem_base[0x00323069] == 0;
    if (title_press_start && pad.analog[0] > 128) {
        pad.buttons |= 0x0010;
    }

    // Track the physical button even when desktop input wins this poll.
    // A held cancel from a submenu must not become a new press at the root.
    static bool cancel_held = false;
    static bool cancel_consumed = false;
    const bool controller_pressed = !cancel_held && cancel == input::ControllerCancel::Forwarded;
    cancel_held = cancel != input::ControllerCancel::Released;
    if (!cancel_held) cancel_consumed = false;
    if (cancel_consumed && cancel == input::ControllerCancel::Forwarded) pad.analog[1] = 0;

    const auto physical_pad = pad;
    bool keyboard_resume = false;
    const bool can_resume = !s_confirming && !gameplay && native_menu::CanResumeWithCancel(active_desc, kernel::R32);
#if defined(__linux__) || defined(XBE_VK_TARGET)
    keyboard_resume = can_resume && input::TakeDesktopMenuEscapeForResume();
#endif
    if (can_resume && (controller_pressed || keyboard_resume)) {
        cancel_consumed = cancel_held;
        s_resume_requested = true;
        // Continue owns this poll, including any simultaneous confirmation.
        pad = {};
        pad.connected = true;
        s_prev_pad = physical_pad;
        return;
    }
    bool block_actions = s_action_release.Block(physical_pad.analog[0] > 128, physical_pad.analog[1] > 128);

    // Synchronize native Controls menu Camera Invert Y flag with settings.toml
    SyncNativeCameraInvertY();

    // Edge detection for D-pad & Left Stick
    bool up = ((pad.buttons & 0x0001) && !(s_prev_pad.buttons & 0x0001)) ||
              (pad.ly > 16000 && s_prev_pad.ly <= 16000);
    bool down = ((pad.buttons & 0x0002) && !(s_prev_pad.buttons & 0x0002)) ||
                (pad.ly < -16000 && s_prev_pad.ly >= -16000);
    bool left = ((pad.buttons & 0x0004) && !(s_prev_pad.buttons & 0x0004)) ||
                (pad.lx < -16000 && s_prev_pad.lx >= -16000);
    bool right = ((pad.buttons & 0x0008) && !(s_prev_pad.buttons & 0x0008)) ||
                 (pad.lx > 16000 && s_prev_pad.lx <= 16000);

    // Edge detection for action buttons
    bool btn_a = !block_actions && (pad.analog[0] > 128 && s_prev_pad.analog[0] <= 128);
    bool btn_b = !block_actions && (pad.analog[1] > 128 && s_prev_pad.analog[1] <= 128);

    // Confirmation Modal Navigation
    if (s_confirming) {
        if (up || down || left || right) {
            s_confirm_selection = 1 - s_confirm_selection;  // Alternate exclusively between Keep Changes (0) and Revert (1)
            s_native_select = 0;
            QueueMenuSound((up || left) ? MenuSound::Up : MenuSound::Down);
        }

        if (btn_a) {
            if (s_confirm_selection == 0) {
                ConfirmNewSettings();
                QueueMenuSound(MenuSound::Confirm);
            } else {
                RevertSettings();
                QueueMenuSound(MenuSound::Back);
            }
        } else if (btn_b) {
            RevertSettings();
            QueueMenuSound(MenuSound::Back);
        }

        if (!s_confirming) s_action_release.Arm();

        // Swallow gameplay inputs during confirmation
        pad.buttons &= ~0x003F;
        std::memset(pad.analog, 0, sizeof(pad.analog));
        pad.lx = pad.ly = pad.rx = pad.ry = 0;
        s_prev_pad = physical_pad;
        return;
    }

    // Native widgets own the audio and controller settings. Expanded text
    // lists use logical rows and position the native highlight on the UI thread.
    GameMenuState state = GetCurrentMenuState();
    if (state != s_prev_menu_state) {
        // Clear pending confirmation/action inputs and stale navigation state on transitions.
        s_action_release.Arm();
        block_actions = s_action_release.Block(physical_pad.analog[0] > 128, physical_pad.analog[1] > 128);
        if (block_actions) {
            btn_a = false;
            btn_b = false;
        }
        s_exit_confirming = false;
        s_exit_confirm_row = 0;
        s_native_select = -1;
        s_kbm_transition = 0;
        s_pc_transition = 0;
        if (state == GameMenuState::None) {
            s_main_menu_row = -1;
            s_was_in_controls_menu = false; s_controls_page = 0; s_controls_nav_index = 0;
            s_was_in_kbm_menu = false; s_kbm_page = 0; s_kbm_nav_index = 0;
            s_was_in_pc_menu = false; s_pc_page = PcPortPage::Root; s_pc_nav_index = 0;
            s_was_in_options_menu = false; s_options_nav_index = 0; s_options_controller = 0;
        }
        s_prev_menu_state = state;
    }
#if defined(__linux__) || defined(XBE_VK_TARGET)
    if (state != GameMenuState::KeyboardMouseMenu && s_binding_capture) {
        input::EndDesktopBindingCapture();
        s_binding_capture = false;
    }
#endif
    if (state != GameMenuState::OptionsMenu) s_was_in_options_menu = false;
    if (state != GameMenuState::MainMenu) {
        s_main_menu_row = -1;
        s_exit_confirming = false;
        s_exit_confirm_row = 0;
    }
    if (state == GameMenuState::MainMenu) {
        if (s_main_menu_row < 0) {
            s_main_menu_row = std::max(0, native_menu::SelectedSlot(
                [](uint32_t a){return kernel::R32(a);},
                [](uint32_t a){return *static_cast<const uint8_t*>(kernel::HostPtr(a));}));
            s_exit_confirming = false;
            s_exit_confirm_row = 0;
        }
        if (s_exit_confirming) {
            const auto action = native_menu::ExitDialogInput(s_exit_confirm_row, up || down, btn_a, btn_b);
            if (action == native_menu::ExitDialogAction::Move) {
                s_exit_confirm_row = (s_exit_confirm_row + 1) % 2;
                s_native_select = 0;
                if (btn_a) s_action_release.Arm();
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            } else if (action == native_menu::ExitDialogAction::Back) {
                s_exit_confirming = false;
                s_exit_confirm_row = 0;
                s_native_select = native_menu::ExitGameRow - 1;
                s_action_release.Arm();
                QueueMenuSound(MenuSound::Back);
            } else if (action == native_menu::ExitDialogAction::Quit) {
                app::RequestQuit("menu: Exit Game confirmed");
            }
            pad.buttons &= ~0x003F;
            std::memset(pad.analog, 0, sizeof(pad.analog));
            pad.lx = pad.ly = 0;
            s_prev_pad = physical_pad;
            return;
        }
        if (up || down) {
            constexpr int count = native_menu::ExitGameRow + 1;
            s_main_menu_row = (s_main_menu_row + (up ? -1 : 1) + count) % count;
            s_native_select = std::min(s_main_menu_row, native_menu::ExitGameRow - 1);
            QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
        }
        pad.buttons &= ~0xF;
        pad.lx = pad.ly = 0;
        if (s_main_menu_row == native_menu::ExitGameRow) {
            pad.analog[0] = 0;
            if (btn_a) {
                s_exit_confirming = true;
                s_exit_confirm_row = 0;  // Default selection: No
                s_native_select = 0;
                s_action_release.Arm();
                QueueMenuSound(MenuSound::Confirm);
            }
        }
    } else if (state == GameMenuState::AudioVideoMenu) {
        // Native Audio menu owns all 4 rows (SFX, Voice-Over, Music, Default).
        pad.buttons &= ~0xF;
        pad.lx = pad.ly = 0;
        if (up) pad.buttons |= 1;
        if (down) pad.buttons |= 2;
        if (left) pad.buttons |= 4;
        if (right) pad.buttons |= 8;
    } else if (state == GameMenuState::PcPortSettingsMenu) {
        if (!s_was_in_pc_menu) {
            s_was_in_pc_menu = true;
            s_pc_page = PcPortPage::Root;
            s_pc_nav_index = 0;
            s_native_select = 0;
            SyncPendingWithActive();
        }
        pad.buttons &= ~0xF;
        pad.lx = pad.ly = 0;
        pad.analog[0] = pad.analog[1] = 0;

        auto backToRoot = [&](int rootRow) {
            s_pc_page = PcPortPage::Root;
            s_pc_nav_index = rootRow;
            s_native_select = 0;
            s_action_release.Arm();
            QueueMenuSound(MenuSound::Back);
        };

        switch (s_pc_page) {
        case PcPortPage::Root: {
            constexpr int kRootRows = 4;
            if (up || down) {
                s_pc_nav_index = MoveMenuRow(s_pc_nav_index, kRootRows, up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            } else if (btn_a) {
                static constexpr PcPortPage kSubPages[] = {
                    PcPortPage::Display, PcPortPage::Graphics, PcPortPage::Cinematics, PcPortPage::Gameplay
                };
                s_pc_page = kSubPages[s_pc_nav_index];
                s_pc_nav_index = 0;
                s_native_select = 0;
                if (s_pc_page == PcPortPage::Display) SyncPendingWithActive();
                s_action_release.Arm();
                QueueMenuSound(MenuSound::Confirm);
            } else if (btn_b) {
                s_pc_transition = -1;
                s_action_release.Arm();
                QueueMenuSound(MenuSound::Back);
            }
            break;
        }
        case PcPortPage::Display: {
            constexpr int kDisplayCount = 6;
            if (btn_b) {
                s_display_apply_failed = false;
                SyncPendingWithActive();
                backToRoot(0);
            } else if (up || down) {
                s_pc_nav_index = MoveMenuRow(s_pc_nav_index, kDisplayCount, up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            } else if (left || right) {
                if (s_pc_nav_index < 5 && AdjustVideoSlot(s_pc_nav_index + 4, left ? -1 : 1)) {
                    QueueMenuSound(s_pc_nav_index == 3 ? MenuSound::Toggle : MenuSound::Adjust);
                } else {
                    QueueMenuSound(MenuSound::Invalid);
                }
            } else if (btn_a) {
                if (s_pc_nav_index == 5) {
                    if (HasPendingChanges()) {
                        ApplyPendingSettings();
                        QueueMenuSound(MenuSound::Confirm);
                    } else {
                        QueueMenuSound(MenuSound::Invalid);
                    }
                } else if (AdjustVideoSlot(s_pc_nav_index + 4, 1)) {
                    QueueMenuSound(s_pc_nav_index == 3 ? MenuSound::Toggle : MenuSound::Adjust);
                }
            }
            break;
        }
        case PcPortPage::Graphics: {
            constexpr int kGraphicsCount = 4;
            if (btn_b) {
                backToRoot(1);
            } else if (up || down) {
                s_pc_nav_index = MoveMenuRow(s_pc_nav_index, kGraphicsCount, up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            } else if (btn_a || left || right) {
                auto& settings = app::Get();
                if (s_pc_nav_index == 0) {
                    const uint32_t prev = settings.render_percent;
                    if (btn_a && !left && !right) {
                        CycleRenderScalePreset();
                    } else {
                        s_pending_scale = std::clamp(int(settings.render_percent) + (left ? -10 : 10), 50, 200);
                    }
                    settings.render_percent = uint32_t(s_pending_scale);
                    if (settings.render_percent != prev) {
                        app::Save();
                        QueueMenuSound(MenuSound::Adjust);
                    } else {
                        QueueMenuSound(MenuSound::Invalid);
                    }
                } else if (s_pc_nav_index == 1) {
                    constexpr uint32_t levels[] = {0, 2, 4, 8, 16};
                    const int index = int(std::find(std::begin(levels), std::end(levels), settings.aniso) - std::begin(levels));
                    settings.aniso = levels[(index + (left ? 4 : 1)) % 5];
                    app::Save();
                    QueueMenuSound(MenuSound::Adjust);
                } else if (s_pc_nav_index == 2) {
                    const int current = int(settings.sharpening_percent);
                    const int next = btn_a && !left && !right ? (current + 10) % 110
                        : std::clamp(current + (left ? -10 : 10), 0, 100);
                    settings.sharpening_percent = uint32_t(next);
                    if (int(settings.sharpening_percent) != current) {
                        app::Save();
                        QueueMenuSound(MenuSound::Adjust);
                    } else {
                        QueueMenuSound(MenuSound::Invalid);
                    }
                } else if (s_pc_nav_index == 3) {
                    settings.smaa = !settings.smaa;
                    app::Save();
                    QueueMenuSound(MenuSound::Toggle);
                }
            }
            break;
        }
        case PcPortPage::Cinematics: {
            constexpr int kCinematicsCount = 3;
            if (btn_b) {
                backToRoot(2);
            } else if (up || down) {
                s_pc_nav_index = MoveMenuRow(s_pc_nav_index, kCinematicsCount, up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            } else if (btn_a || left || right) {
                auto& settings = app::Get();
                switch (s_pc_nav_index) {
                case 0: settings.skip_intro_movies = !settings.skip_intro_movies; break;
                case 1: settings.fmv_aspect = settings.fmv_aspect == app::FmvAspect::Original
                                                   ? app::FmvAspect::Fill : app::FmvAspect::Original; break;
                case 2: settings.cinematic_black_borders = !settings.cinematic_black_borders; break;
                }
                app::Save();
                QueueMenuSound(MenuSound::Toggle);
            }
            break;
        }
        case PcPortPage::Gameplay: {
            constexpr int kGameplayCount = 3;
            if (btn_b) {
                backToRoot(3);
            } else if (up || down) {
                s_pc_nav_index = MoveMenuRow(s_pc_nav_index, kGameplayCount, up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            } else if (btn_a || left || right) {
                auto& settings = app::Get();
                if (s_pc_nav_index == 0) {
                    const uint32_t previous = settings.fov_percent;
                    if (btn_a && !left && !right) {
                        settings.fov_percent = settings.fov_percent >= 120 ? 80 : settings.fov_percent + 5;
                    } else {
                        const int next = int(settings.fov_percent) + (right ? 5 : -5);
                        settings.fov_percent = uint32_t(std::clamp(next, 80, 120));
                    }
                    if (settings.fov_percent != previous) {
                        app::Save();
                        QueueMenuSound(MenuSound::Adjust);
                    } else {
                        QueueMenuSound(MenuSound::Invalid);
                    }
                } else {
                    if (s_pc_nav_index == 1) settings.hide_hud = !settings.hide_hud;
                    else settings.extended_corpse_duration = !settings.extended_corpse_duration;
                    app::Save();
                    QueueMenuSound(MenuSound::Toggle);
                }
            }
            break;
        }
        }
    } else if (state == GameMenuState::ControlsMenu) {
        if (!s_was_in_controls_menu) {
            s_was_in_controls_menu = true;
            s_controls_page = 0;
            s_controls_nav_index = 0;
        }
        pad.buttons &= ~0xF;
        pad.lx = pad.ly = 0;
        if (s_controls_page == 0) {
            const int slot = native_menu::SelectedSlot(
                [](uint32_t a){return kernel::R32(a);},
                [](uint32_t a){return *static_cast<const uint8_t*>(kernel::HostPtr(a));});
            if (slot >= 0) s_controls_nav_index = slot;
            if (!btn_b && ((btn_a && s_controls_nav_index == 3) ||
                           (down && s_controls_nav_index == 4) || (up && s_controls_nav_index == 0))) {
                s_controls_page = 1;
                s_controls_nav_index = up ? kControllerReferenceRows - 1 : 0;
                s_native_select = 0;
                pad.analog[0] = 0;
                if (btn_a) s_action_release.Arm();
                QueueMenuSound(btn_a ? MenuSound::Confirm : (up ? MenuSound::Up : MenuSound::Down));
            } else {
                if (up) pad.buttons |= 1;
                if (down) pad.buttons |= 2;
                if (s_controls_nav_index == 1 || s_controls_nav_index == 2) {
                    if (left) pad.buttons |= 4;
                    if (right) pad.buttons |= 8;
                }
                if (s_controls_nav_index == 0) {
                    if (left || right || btn_a) {
                        InputSystem_SetL3Crouch(!InputSystem_GetL3Crouch());
                        QueueMenuSound(MenuSound::Toggle);
                    }
                    pad.analog[0] = 0;
                } else if (s_controls_nav_index == 4) {
                    if (left || right || btn_a) {
                        InputSystem_SetPlayStationIcons(!InputSystem_GetPlayStationIcons());
                        QueueMenuSound(MenuSound::Toggle);
                    }
                    pad.analog[0] = 0;
                }
            }
        } else {
            pad.analog[0] = pad.analog[1] = 0;
            if (btn_a || btn_b || left || right) {
                s_controls_page = 0;
                s_controls_nav_index = s_native_select = 3;
                if (btn_a || btn_b) s_action_release.Arm();
                QueueMenuSound(btn_a ? MenuSound::Confirm : MenuSound::Back);
            } else if (up || down) {
                s_controls_nav_index = MoveMenuRow(s_controls_nav_index, kControllerReferenceRows, up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            }
        }
    } else if (state == GameMenuState::KeyboardMouseMenu) {
        if (!s_was_in_kbm_menu) {
            s_was_in_kbm_menu = true;
            s_kbm_page = 0;
            s_kbm_nav_index = 0;
        }
        pad.buttons &= ~0xF;
        pad.lx = pad.ly = 0;
        pad.analog[0] = pad.analog[1] = 0;

#if defined(__linux__) || defined(XBE_VK_TARGET)
        if (s_kbm_page >= kFirstBindingPage) {
            if (s_binding_capture) {
                const int binding = input::TakeDesktopBindingCapture();
                if (btn_b || binding == input::DesktopBindingCancelled) {
                    input::EndDesktopBindingCapture();
                    s_binding_capture = false;
                    QueueMenuSound(MenuSound::Back);
                } else if (binding) {
                    const int action = BindingPageStart() + s_kbm_nav_index;
                    const auto result = input::AssignDesktopBinding(static_cast<input::DesktopAction>(action), binding);
                    if (result == input::BindingResult::Applied) {
                        input::EndDesktopBindingCapture();
                        s_binding_capture = false;
                        app::Save();
                        QueueMenuSound(MenuSound::Confirm);
                    } else {
                        s_binding_prompt = result == input::BindingResult::InUse
                            ? "Key in use. Try another" : "Reserved. Try another";
                        QueueMenuSound(MenuSound::Invalid);
                    }
                }
            } else if (btn_b) {
                s_kbm_page = 0;
                s_kbm_nav_index = s_native_select = 2;
                QueueMenuSound(MenuSound::Back);
            } else if (left || right) {
                const int page = s_kbm_page - kFirstBindingPage;
                s_kbm_page = kFirstBindingPage + (page + (left ? -1 : 1) + kBindingPages) % kBindingPages;
                s_kbm_nav_index = s_native_select = 0;
                QueueMenuSound(left ? MenuSound::Left : MenuSound::Right);
            } else if (up || down) {
                s_kbm_nav_index = MoveMenuRow(s_kbm_nav_index, BindingPageRows(), up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            } else if (btn_a) {
                const int action = BindingPageStart() + s_kbm_nav_index;
                if (action < kBindingCount) {
                    input::BeginDesktopBindingCapture();
                    s_binding_capture = true;
                    s_binding_prompt = "Press a key...";
                } else if (action == kBindingCount) {
                    input::ResetDesktopBindings();
                    app::Save();
                } else {
                    s_kbm_page = 1;
                    s_kbm_nav_index = s_native_select = 0;
                }
                QueueMenuSound(MenuSound::Confirm);
            }
        } else
#endif
        if (s_kbm_page == 0) {
            if (up || down) {
                s_kbm_nav_index = (s_kbm_nav_index + (up ? 2 : 1)) % 3;
                s_native_select = s_kbm_nav_index;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            }

            if (s_kbm_nav_index == 0) {
                // Mouse Sensitivity: adjust by 5% on Left/Right
                if (left) {
                    if (input::mouseSensitivity > 10) {
                        input::mouseSensitivity = (input::mouseSensitivity <= 15) ? 10 : input::mouseSensitivity - 5;
                        app::Save();
                        LOGI("kbm_menu: mouse_sensitivity decreased to %u%%", input::mouseSensitivity);
                        QueueMenuSound(MenuSound::Adjust);
                    } else {
                        QueueMenuSound(MenuSound::Invalid);
                    }
                }
                if (right) {
                    if (input::mouseSensitivity < 400) {
                        input::mouseSensitivity = std::min(400u, input::mouseSensitivity + 5);
                        app::Save();
                        LOGI("kbm_menu: mouse_sensitivity increased to %u%%", input::mouseSensitivity);
                        QueueMenuSound(MenuSound::Adjust);
                    } else {
                        QueueMenuSound(MenuSound::Invalid);
                    }
                }
            } else if (s_kbm_nav_index == 1) {
                // Invert Mouse Y
                if (left || right || btn_a) {
                    input::invertMouseY = !input::invertMouseY;
                    app::Save();
                    LOGI("kbm_menu: invert_mouse_y toggled to %s", input::invertMouseY ? "On" : "Off");
                    QueueMenuSound(MenuSound::Toggle);
                }
            } else if (s_kbm_nav_index == 2) {
                // View Controls
                if (btn_a) {
#if defined(__linux__) || defined(XBE_VK_TARGET)
                    s_kbm_page = kFirstBindingPage;
#else
                    s_kbm_page = 1;
#endif
                    s_kbm_nav_index = s_native_select = 0;
                    s_action_release.Arm();
                    QueueMenuSound(MenuSound::Confirm);
                }
            }

            if (btn_b) {
                s_kbm_page = 0;
                s_kbm_transition = -1;
                s_action_release.Arm();
                QueueMenuSound(MenuSound::Back);
            }
        } else {
            if (left || right || btn_a || btn_b) {
#if defined(__linux__) || defined(XBE_VK_TARGET)
                s_kbm_page = kFirstBindingPage + kBindingPages - 1;
                s_kbm_nav_index = BindingPageRows() - 1;
                s_native_select = 0;
#else
                s_kbm_page = 0;
                s_kbm_nav_index = s_native_select = 2;
#endif
                if (btn_a || btn_b) s_action_release.Arm();
                QueueMenuSound(btn_a ? MenuSound::Confirm : MenuSound::Back);
            } else if (up || down) {
                s_kbm_nav_index = MoveMenuRow(s_kbm_nav_index, kKeyboardReferenceRows, up);
                s_native_select = 0;
                QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
            }
        }
    } else if (state == GameMenuState::OptionsMenu) {
        const auto desc = native_menu::Descriptor([](uint32_t a){return kernel::R32(a);});
        const bool is_pause = (desc == 0x00332844);
        const int max_visible = native_menu::OptionsOriginalCount(is_pause);
        const int total_items = max_visible + 2;

        if (!s_was_in_options_menu) {
            s_was_in_options_menu = true;
            const auto controller = native_menu::Controller([](uint32_t a){return kernel::R32(a);});
            if (controller != s_options_controller) s_options_nav_index = 0;
            s_options_controller = controller;
            if (s_options_nav_index < 0 || s_options_nav_index >= total_items) {
                s_options_nav_index = 0;
            }
            s_native_select = native_menu::OptionsWidgetRow(s_options_nav_index);
        }

        if (up || down) {
            s_options_nav_index = (s_options_nav_index + (up ? -1 : 1) + total_items) % total_items;
            s_native_select = native_menu::OptionsWidgetRow(s_options_nav_index);
            QueueMenuSound(up ? MenuSound::Up : MenuSound::Down);
        }
        // The native menu must not also process held directions on subsequent polls.
        pad.buttons &= ~0xF;
        pad.lx = pad.ly = 0;

        if (btn_b) s_options_controller = 0;
        if (btn_a && s_options_nav_index == native_menu::OptionsKeyboardRow) {
            s_kbm_transition = 1;
            pad.analog[0] = 0;
            s_action_release.Arm();
            s_was_in_kbm_menu = false;
            QueueMenuSound(MenuSound::Confirm);
        } else if (btn_a && s_options_nav_index == native_menu::OptionsPcPortRow) {
            s_pc_transition = 1;
            pad.analog[0] = 0;
            s_action_release.Arm();
            s_was_in_pc_menu = false;
            QueueMenuSound(MenuSound::Confirm);
        }
    } else {
        s_was_in_controls_menu = false; s_controls_page = 0; s_controls_nav_index = 0;
        s_was_in_kbm_menu = false; s_kbm_page = 0; s_kbm_nav_index = 0;
        s_was_in_pc_menu = false; s_pc_page = PcPortPage::Root; s_pc_nav_index = 0;
        s_was_in_options_menu = false;
    }

    if (state != GameMenuState::None && block_actions) pad.analog[0]=pad.analog[1]=0;
    s_prev_pad = physical_pad;
}

void GraphicsMenu_RenderUi(double fps) {
    (void)fps;
    if (!s_initialized) {
        GraphicsMenu_Init();
    }

#if !defined(_WIN32) || defined(XBE_VK_TARGET)
    if (s_confirming && app::LastDisplayApply() == app::DisplayApplyResult::Failed) {
        RevertSettings();
        s_display_apply_failed = true;
    }
#endif

    // Confirmation auto-revert countdown (15 seconds)
    if (s_confirming) {
        if (std::chrono::steady_clock::now() >= s_confirm_deadline) {
            RevertSettings();
        }
    }
}

int GraphicsMenu_TakeNativeSelection() {
    const int result=s_native_select; s_native_select=-1; return result;
}
std::vector<int> GraphicsMenu_TakePendingSounds() {
    std::lock_guard lock(s_sound_mutex);
    std::vector<int> out;
    out.swap(s_pending_sounds);
    return out;
}
bool GraphicsMenu_NativeText(int role, bool value, std::string& text) {
    (void)value;
    if (GetCurrentMenuState() != GameMenuState::AudioVideoMenu) return false;
    if (role == 4) {
        text = "Audio";
        return true;
    }
    return false;
}

bool ControlsMenu_NativeText(int role, bool is_value, std::string& text) {
    if (GetCurrentMenuState() != GameMenuState::ControlsMenu) return false;
    switch (role) {
    case 10: text = s_controls_page ? "View Controls (2/2)" : "Controller (1/2)"; return true;
    case 11:
        text = s_controls_page ? "Done" : s_controls_nav_index == 3 ? "View"
                                     : s_controls_nav_index == 0 ? "Change" : "Toggle";
        return true;
    case 12: text = s_controls_page ? "Back to Controller" : "Back"; return true;
    case 4:
        if (s_controls_page) {
            text.clear();
            return true;
        }
        text = !InputSystem_GetPlayStationIcons() ? "Button Icons: Xbox"
             : controller_icons::Available() ? "Button Icons: PlayStation" : "Button Icons: PlayStation (unavailable)";
        return true;
    case 0: text = is_value ? (InputSystem_GetL3Crouch() ? "On" : "Off") : "L3 Crouch"; return true;
    case 3:
        text = is_value ? "View" : "View Controls";
        return true;
    default: return false; // Native Vibration and Crouch Mode labels and values.
    }
}

bool MainMenu_ExitSelected() {
    return s_main_menu_row == native_menu::ExitGameRow;
}

int OptionsMenu_HighlightOffset() {
    if (s_options_nav_index > native_menu::OptionsPcPortRow) return 2;
    if (s_options_nav_index > native_menu::OptionsKeyboardRow) return 1;
    return 0;
}

int OptionsMenu_SelectedRow() {
    return s_options_nav_index;
}

bool GraphicsMenu_TakeResumeRequest() {
    const bool requested = s_resume_requested;
    s_resume_requested = false;
    return requested;
}

bool PcPortMenu_NativeText(int role, bool is_value, std::string& text) {
    (void)is_value;
    if (GetCurrentMenuState() != GameMenuState::PcPortSettingsMenu) return false;
    if (s_confirming) {
        if (role == 10) { text = "Confirm Display"; return true; }
        if (role == 11) { text = s_confirm_selection == 0 ? "Keep Changes" : "Revert"; return true; }
        if (role == 12) { text = "Revert"; return true; }
        return false;
    }
    if (role == 10) {
        switch (s_pc_page) {
        case PcPortPage::Root: text = "PC Port Settings"; break;
        case PcPortPage::Display: text = "Display"; break;
        case PcPortPage::Graphics: text = "Graphics"; break;
        case PcPortPage::Cinematics: text = "Cinematics"; break;
        case PcPortPage::Gameplay: text = "Gameplay"; break;
        }
        return true;
    }
    if (role == 11) {
        switch (s_pc_page) {
        case PcPortPage::Root: text = "Select"; break;
        case PcPortPage::Display: text = s_pc_nav_index == 5 ? "Apply" : (s_pc_nav_index == 3 ? "Toggle" : "Adjust"); break;
        case PcPortPage::Graphics: text = s_pc_nav_index == 3 ? "Toggle" : "Adjust"; break;
        case PcPortPage::Cinematics: text = "Toggle"; break;
        case PcPortPage::Gameplay: text = s_pc_nav_index == 0 ? "Adjust" : "Toggle"; break;
        }
        return true;
    }
    if (role == 12) {
        text = "Back";
        return true;
    }
    return false;
}

bool KeyboardMouseMenu_NativeText(int role, bool is_value, std::string& text) {
    if (GetCurrentMenuState() != GameMenuState::KeyboardMouseMenu) return false;

#if defined(__linux__) || defined(XBE_VK_TARGET)
    if (s_kbm_page >= kFirstBindingPage) {
        const int page = s_kbm_page - kFirstBindingPage;
        if (role == 10) {
            text = s_binding_capture ? s_binding_prompt
                : "Bindings (" + std::to_string(page + 1) + "/" + std::to_string(kBindingPages) + ")";
        } else if (role == 11) {
            text = s_binding_capture ? "" : "Edit / Left-Right Pages";
        } else if (role == 12) {
            text = s_binding_capture ? "Cancel" : "Back";
        } else return false;
        return true;
    }
#endif

    // Role 10: Menu Title
    if (role == 10) {
        if (s_kbm_page == 0) text = "Keyboard & Mouse";
        else text = "Other Controls";
        return true;
    }

    // Role 11: Button Hint (A)
    if (role == 11) {
        if (s_kbm_page == 0) {
            if (s_kbm_nav_index == 0) text = "Adjust";
            else if (s_kbm_nav_index == 1) text = "Toggle";
            else text = "View";
        } else {
            text = "Done";
        }
        return true;
    }

    // Role 12: Button Hint (B)
    if (role == 12) {
        if (s_kbm_page == 0) text = "Back";
        else text = "Back to Menu";
        return true;
    }

    // Roles 0..2
    if (role < 0 || role > 2) return false;

    if (s_kbm_page == 0) {
        if (role == 0) {
            // Mouse Sensitivity: 10% to 400%
            if (!is_value) {
                text = "Mouse Sensitivity";
            } else {
                text = std::to_string(input::mouseSensitivity) + "%";
            }
            return true;
        } else if (role == 1) {
            // Invert Mouse Y: Off / On
            if (!is_value) {
                text = "Invert Mouse Y";
            } else {
                text = input::invertMouseY ? "On" : "Off";
            }
            return true;
        } else if (role == 2) {
            // View Controls
            if (!is_value) {
#if defined(__linux__) || defined(XBE_VK_TARGET)
                text = "View / Edit Controls";
#else
                text = "View Controls";
#endif
            } else {
                text = ViewControlsPrompt();
            }
            return true;
        }
    }
    return false;
}

GraphicsMenuRows GraphicsMenu_CompactRows() {
    switch (GetCurrentMenuState()) {
    case GameMenuState::MainMenu:
        if (s_exit_confirming) return {3, 1 + s_exit_confirm_row, 0};
        break;
    case GameMenuState::PcPortSettingsMenu:
        if (s_confirming) return {4, 2 + s_confirm_selection, 1};
        switch (s_pc_page) {
        case PcPortPage::Root: return {4, s_pc_nav_index, 1};
        case PcPortPage::Display: return {6, s_pc_nav_index, 1.5f, 0.90f};
        case PcPortPage::Graphics: return {4, s_pc_nav_index, 1};
        case PcPortPage::Cinematics: return {3, s_pc_nav_index, 1};
        case PcPortPage::Gameplay: return {3, s_pc_nav_index, 1};
        }
        break;
    case GameMenuState::ControlsMenu:
        if (s_controls_page) return {kControllerReferenceRows, s_controls_nav_index, 1};
        break;
    case GameMenuState::KeyboardMouseMenu:
#if defined(__linux__) || defined(XBE_VK_TARGET)
        if (s_kbm_page >= kFirstBindingPage) return {BindingPageRows(), s_kbm_nav_index, 2};
#endif
        if (s_kbm_page == 1) return {kKeyboardReferenceRows, s_kbm_nav_index, 2};
        break;
    default: break;
    }
    return {};
}

std::string GraphicsMenu_CompactRowText(int row, bool value) {
    switch (GetCurrentMenuState()) {
    case GameMenuState::MainMenu: {
        if (!s_exit_confirming || value) return {};
        static constexpr const char* kExitConfirmRows[] = {
            "Are you sure you want to exit the game?",
            "No",
            "Yes, Exit Game"
        };
        return (row >= 0 && row < 3) ? kExitConfirmRows[row] : std::string{};
    }
    case GameMenuState::PcPortSettingsMenu: {
        if (s_confirming) {
            const int seconds = std::max(0, int(std::chrono::duration_cast<std::chrono::seconds>(
                s_confirm_deadline - std::chrono::steady_clock::now()).count()) + 1);
            const auto& cur = app::Get();
            const bool high_fps = (cur.fps_cap > 60);
            const std::string labels[] = {
                high_fps ? "Frame Rate" : "Resolution",
                high_fps ? "Higher frame rates may affect gameplay." : "Window Mode",
                "Keep Changes",
                "Revert"
            };
            const std::string values[] = {
                high_fps ? (std::to_string(cur.fps_cap) + " FPS")
                         : (cur.width > 0 && cur.height > 0 ? std::to_string(cur.width) + "x" + std::to_string(cur.height) : "Auto"),
                high_fps ? "" : kDisplayModeNames[int(cur.display_mode)],
                std::to_string(seconds) + " sec",
                ""
            };
            return (row >= 0 && row < 4) ? (value ? values[row] : labels[row]) : std::string{};
        }
        const auto& settings = app::Get();
        switch (s_pc_page) {
        case PcPortPage::Root: {
            static constexpr const char* kRootLabels[] = {"Display", "Graphics", "Cinematics", "Gameplay"};
            if (value) return ">";
            return (row >= 0 && row < 4) ? kRootLabels[row] : std::string{};
        }
        case PcPortPage::Display: {
            static constexpr const char* kDisplayLabels[] = {
                "Resolution", "Window Mode", "Frame Rate Lock", "V-Sync", "Aspect Ratio", "Apply Changes"
            };
            const std::string values[] = {
                PendingResolutionLabel(),
                kDisplayModeNames[int(s_pending_mode)],
                kFpsPresets[s_pending_fps_idx].label,
                s_pending_vsync ? "On" : "Off",
                kAspectOptions[s_pending_aspect_idx],
                s_display_apply_failed ? "Mode unavailable" : (HasPendingChanges() ? "Ready" : "--")
            };
            return (row >= 0 && row < 6) ? (value ? values[row] : kDisplayLabels[row]) : std::string{};
        }
        case PcPortPage::Graphics: {
            static constexpr const char* kGraphicsLabels[] = {
                "Render Scale", "Texture Filtering", "Sharpening (CAS)", "Anti-Aliasing"
            };
            const std::string values[] = {
                std::to_string(settings.render_percent) + "%",
                settings.aniso ? std::to_string(settings.aniso) + "x Anisotropic" : "Default",
                std::to_string(settings.sharpening_percent) + "%",
                settings.smaa ? "SMAA" : "Off"
            };
            return (row >= 0 && row < 4) ? (value ? values[row] : kGraphicsLabels[row]) : std::string{};
        }
        case PcPortPage::Cinematics: {
            static constexpr const char* kCinematicsLabels[] = {
                "Skip Intro Movies", "FMV Aspect Ratio", "Cinematic Black Borders"
            };
            const std::string values[] = {
                settings.skip_intro_movies ? "On" : "Off",
                settings.fmv_aspect == app::FmvAspect::Fill ? "Fill" : "Original",
                settings.cinematic_black_borders ? "On" : "Off"
            };
            return (row >= 0 && row < 3) ? (value ? values[row] : kCinematicsLabels[row]) : std::string{};
        }
        case PcPortPage::Gameplay: {
            static constexpr const char* kGameplayLabels[] = {
                "Field of View", "Hide HUD", "Corpse Duration"
            };
            const std::string values[] = {
                std::to_string(settings.fov_percent) + "%",
                settings.hide_hud ? "On" : "Off",
                settings.extended_corpse_duration ? "Extended" : "Default"
            };
            return (row >= 0 && row < 3) ? (value ? values[row] : kGameplayLabels[row]) : std::string{};
        }
        }
        return {};
    }
    case GameMenuState::ControlsMenu: {
        const char* labels[] = {"Move / Camera", "Crouch / Fire", "Reload / Cover", "Jump / Evade",
                                "Hostage / Grab", "Weapon Inventory", "Dual Wield / Counter-Kill"};
        const char* values[] = {"LS / RS", InputSystem_GetL3Crouch() ? "LT (L3) / RT" : "LT / RT",
                                "X", "A / Y", "B", "RB", "Y / X"};
        const char* playStation[] = {"LS / RS", InputSystem_GetL3Crouch() ? "L2 (L3) / R2" : "L2 / R2",
                                    "Square", "Cross / Triangle", "Circle", "R1", "Triangle / Square"};
        if (value && InputSystem_GetPlayStationIcons() && controller_icons::Available()) return playStation[row];
        return value ? values[row] : labels[row];
    }
    case GameMenuState::KeyboardMouseMenu:
#if defined(__linux__) || defined(XBE_VK_TARGET)
        if (s_kbm_page >= kFirstBindingPage) {
            const int action = BindingPageStart() + row;
            if (action == kBindingCount) return value ? "" : "Reset to Defaults";
            if (action == kBindingCount + 1) return value ? "" : "View Other Controls";
            if (value) return input::DesktopBindingName(static_cast<input::DesktopAction>(action));
            return kBindingActions[action];
        } else {
            const char* labels[] = {"Context Action", "Look", "Pause", "Weapon Inventory", "Cycle Weapons", "Release to Confirm"};
            const std::string values[] = {"E", "Mouse", "Esc", input::DesktopBindingName(input::DesktopAction::Inventory), "Mouse Wheel", ""};
            return value ? values[row] : labels[row];
        }
#else
        {
            const char* labels[] = {"Move / Look", "Fire / Aim", "Reload / Cover", "Jump / Crouch", "Action / Grab", "Weapons / Pause"};
            const char* values[] = {"WASD / Mouse", "LMB / RMB", "R / Space", "Space / C", "E / F", "1-4, Wheel / Esc"};
            return value ? values[row] : labels[row];
        }
#endif
    default: return {};
    }
}

// controllers through SDL: Xbox, PlayStation and Switch pads read into the console controller's report
#include "core/input.h"
#include "core/desktop_input.h"
#include "core/input_movie.h"

#include <algorithm>
#include <iterator>
#include <mutex>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "core/log.h"

namespace input {

namespace {

// a controller takes the lowest free port when it is plugged in and keeps it until it is unplugged
std::mutex g_lock;
bool g_sdl = false;
SDL_Gamepad* g_pads[4] = {};

void AddPad(SDL_JoystickID id) {
    for (SDL_Gamepad* pad : g_pads)
        if (pad && SDL_GetGamepadID(pad) == id) return;
    SDL_Gamepad** slot = std::find(std::begin(g_pads), std::end(g_pads), nullptr);
    if (slot == std::end(g_pads)) return;
    *slot = SDL_OpenGamepad(id);
    const char* name = *slot ? SDL_GetGamepadName(*slot) : SDL_GetError();
    LOGI("input: controller %d %s: %s", int(slot - g_pads) + 1, *slot ? "plugged in" : "failed to open", name ? name : "");
}

void RemovePad(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_pads[i] || SDL_GetGamepadID(g_pads[i]) != id) continue;
        SDL_CloseGamepad(g_pads[i]);
        g_pads[i] = nullptr;
        LOGI("input: controller %d unplugged", i + 1);
    }
}

}  // namespace

void Init() {
    // WGI reads the triggers apart and HIDAPI takes PlayStation and Switch pads. Reads come from the guest's threads,
    // so SDL's own thread takes the device notices.
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOGE("input: SDL failed to start, no controllers: %s", SDL_GetError());
        return;
    }
    int v = SDL_GetVersion();
    LOGI("input: SDL %d.%d.%d", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    std::lock_guard lock(g_lock);
    g_sdl = true;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++) AddPad(ids[i]);
        SDL_free(ids);
    }
}

// Called by the SDL window event loop. Guest polling must never pump or consume
// window events: SDL video event processing belongs to the main thread.
void DeviceChanged(uint32_t id, bool added) {
    std::lock_guard lock(g_lock);
    if (!g_sdl) return;
    if (added) AddPad(SDL_JoystickID(id));
    else RemovePad(SDL_JoystickID(id));
}

static unsigned LivePorts() {
    std::lock_guard lock(g_lock);
    unsigned ports = 1; // desktop virtual pad
    for (unsigned port = 1; port < 4; ++port)
        if (g_pads[port]) ports |= 1u << port;
    return ports;
}

bool InitRecording() { return movie::Init(LivePorts()); }

void AdvanceFrame() {
    if (movie::IsRecording()) movie::AdvanceFrame(LivePorts());
    else if (movie::IsReplaying()) movie::AdvanceFrame(0);
}

bool AnyController() {
    std::lock_guard lock(g_lock);
    if (!g_sdl) return false;
    for (SDL_Gamepad* pad : g_pads)
        if (pad) return true;
    return SDL_HasGamepad();
}

bool Connected(int port) {
    if (movie::IsReplaying()) return port >= 0 && port < 4 && movie::ReplayConnected(port);
    std::lock_guard lock(g_lock);
    return port == 0 || (port>=0 && port<4 && g_pads[port]!=nullptr);
}

static movie::PadSample PollLive(int port) {
    Pad p;
    {
        std::lock_guard lock(g_lock);
        if (SDL_Gamepad* pad = port >= 0 && port < 4 ? g_pads[port] : nullptr) {
            p.connected = true;
            constexpr SDL_GamepadButton kButtons[] = {
                SDL_GAMEPAD_BUTTON_DPAD_UP,   SDL_GAMEPAD_BUTTON_DPAD_DOWN,  SDL_GAMEPAD_BUTTON_DPAD_LEFT,
                SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,
                SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
            for (int i = 0; i < 8; i++) p.buttons |= uint16_t(SDL_GetGamepadButton(pad, kButtons[i]) << i);
            // A B X Y black white
            constexpr SDL_GamepadButton kAnalog[] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                                                     SDL_GAMEPAD_BUTTON_WEST,  SDL_GAMEPAD_BUTTON_NORTH,
                                                     SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER};
            for (int i = 0; i < 6; i++) p.analog[i] = SDL_GetGamepadButton(pad, kAnalog[i]) ? 0xFF : 0;
            auto axis = [&](SDL_GamepadAxis a) { return int(SDL_GetGamepadAxis(pad, a)); };
            // 0 to 32767 into 0 to 255
            p.analog[6] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0) >> 7);
            p.analog[7] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0) >> 7);
            // SDL's sticks have y down
            // not plain negation: -32768 has no positive
            p.lx = int16_t(axis(SDL_GAMEPAD_AXIS_LEFTX));
            p.ly = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_LEFTY));
            p.rx = int16_t(axis(SDL_GAMEPAD_AXIS_RIGHTX));
            p.ry = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_RIGHTY));
        }
    }
    auto cancel = p.analog[1] > 128 ? ControllerCancel::Forwarded : ControllerCancel::Released;
    if (port == 0) {
        const bool active = p.buttons || std::any_of(std::begin(p.analog), std::end(p.analog),
            [](uint8_t value) { return value > 24; }) ||
            std::abs(int(p.lx)) > 7500 || std::abs(int(p.ly)) > 7500 ||
            std::abs(int(p.rx)) > 7500 || std::abs(int(p.ry)) > 7500;
        const auto rx = int64_t(p.rx);
        const auto ry = int64_t(p.ry);
        constexpr double deadzone = 0.30 * 32767;
        UpdateControllerActivity(active, rx * rx + ry * ry > deadzone * deadzone);
        const Pad desktop = DesktopPad();
        if (!p.connected || desktop.buttons || desktop.lx || desktop.ly ||
            std::any_of(std::begin(desktop.analog), std::end(desktop.analog),
                        [](uint8_t value) { return value != 0; })) {
            p = desktop;
            if (cancel == ControllerCancel::Forwarded) cancel = ControllerCancel::Held;
        }
    }
    return {p, cancel, {}};
}

Pad Poll(int port) {
    auto sample = movie::IsReplaying()
        ? (port >= 0 && port < 4 ? movie::ReplayPad(port) : movie::PadSample{})
        : PollLive(port);
    if (movie::IsRecording() && port >= 0 && port < 4) {
        if (port == 0) sample.desktop = CaptureMovieDesktopState();
        movie::RecordPad(port, sample);
    }
    if (app::kGame.pad) app::kGame.pad(port, sample.pad, sample.cancel);
    return sample.pad;
}

// the motors run until set again
void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    std::lock_guard lock(g_lock);
    if (port >= 0 && port < 4 && g_pads[port]) SDL_RumbleGamepad(g_pads[port], left, right, 0);
}

}  // namespace input

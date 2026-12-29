#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gpu { struct TextureDesc; }

namespace input {
struct Pad;
enum class ControllerCancel;
}

// the host side: window, settings
namespace app {

enum class DisplayMode : uint32_t { Fullscreen, Borderless, Windowed };
enum class FmvAspect { Original, Fill };


struct Settings {
    DisplayMode display_mode = DisplayMode::Borderless;
    uint32_t width = 0, height = 0;  // 0 is the desktop mode
    uint32_t render_percent = 100;   // of the output height
    uint32_t fps_cap = 60;           // 0 unlimited
    uint32_t colour_blind = 0;          // 0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia
    bool pause_on_focus_loss = false;   // pause guest, clock and audio when unfocused (except active net session)
    bool vsync = true;
    uint32_t sharpening_percent = 0;
    bool smaa = false;               // SMAA 1x (preset High) on the 3D scene before sharpening
    uint32_t aniso = 0;              // 0 as the game asks
    // the shape the frame is drawn and shown at: auto is the real output aspect, else 4:3, 16:9, 16:10 or 21:9
    std::string aspect_ratio = "auto";
    bool ultrawide = true;  // allow automatic ultrawide detection
    std::string join_ip;                   // co-op: a host past the LAN the system link search also asks
    // HDR output (gpu/d3d12.cpp): off never, auto when the window's display is in HDR in Windows, on always
    std::string hdr = "off";
    uint32_t hdr_paper_white = 200;  // nits the game's white is shown at in HDR
    uint32_t hdr_peak = 0;           // nits nothing goes past in HDR, 0 the display's own maximum
    bool skip_intro_movies = false;
    FmvAspect fmv_aspect = FmvAspect::Original;
    bool cinematic_black_borders = true;
    uint32_t fov_percent = 100;
    bool hide_hud = false;
    bool extended_corpse_duration = false;
};

Settings& Get();
void Load();
void Save();
void LogSettings();  // every setting, as the settings file has them
void LogSystem();    // the machine and the settings, at a run's start
void ApplyDisplay();  // any thread
enum class DisplayApplyResult { Applied, Pending, Failed };
DisplayApplyResult LastDisplayApply();
void RequestQuit(const char* reason = nullptr);    // any thread
struct Mode {
    uint32_t width, height;
};
Mode Desktop();
Mode Output();

constexpr uint32_t UltrawideWidth(uint32_t height) {
    switch (height) {
        case 1080: return 2560;
        case 1440: return 3440;
        case 2160: return 5120;
        default: return 0;
    }
}

// Width of a standard resolution level for the selected picture shape.
// Preserve custom sizes and the zero pair representing Auto.
constexpr Mode ResolutionForAspect(Mode mode, std::string_view aspect) {
    switch (mode.height) {
        case 720: case 1080: case 1440: case 2160: {
            const uint32_t wide = mode.height * 16 / 9;
            const uint32_t standard = mode.height * 4 / 3;
            const auto ultra = UltrawideWidth(mode.height);
            if (mode.width == wide || mode.width == standard || (ultra && mode.width == ultra)) {
                if (aspect == "21:9") return ultra ? Mode{ultra, mode.height} : Mode{2560, 1080};
                if (aspect == "4:3") mode.width = standard;
                else if (aspect == "16:9") mode.width = wide;
            }
            break;
        }
    }
    return mode;
}
float RenderScale(uint32_t guest_height);
// the output is 3:2 or wider: the console reports a widescreen TV and the frame is shown 16:9, else 4:3 as on a 4:3 TV
bool Widescreen();
// Horizontal camera extent relative to the 16:9 frustum.
float AspectWiden();
// the aspect the frame is presented at: the widened 16:9 on a widescreen output, else 4:3
float TargetAspect();
float PresentationAspect();

// HDR output: the settings read each present, so a change shows at once without app::ApplyDisplay
enum class HdrMode { Off, Auto, On };
HdrMode HdrWanted();        // the setting, parsed: anything but "auto" and "on" is off
uint32_t PaperWhiteNits();  // the setting, clamped to 80-480 nits, the range Windows offers SDR content in HDR
uint32_t PeakNits();        // the setting, 0 means the display decides, else clamped to 80-10000 nits
// set by the renderer each time the swap chain is made or the window's display changes, read by the UI
struct HdrStatus {
    bool active;                // the swap chain is FP16 scRGB
    bool display_capable;       // the window's display is in HDR in Windows: DXGI reports it in PQ
    uint32_t display_max_nits;  // that display's peak as it reports it, also when HDR is off; 0 unknown
    // never null, lowercase without a full stop: why HDR is off, or, active on a display Windows runs in SDR, why
    // the picture stays at SDR brightness; "" when active on an HDR display
    const char* why;
};
HdrStatus Hdr();
void SetHdr(const HdrStatus&);

std::filesystem::path ExeDir();
std::filesystem::path UserdataDir();
bool EnsureUserdataWritable();
void MigrateUserdata();
// the game in assets (game_files.cpp): its folder and this executable's xbe, from the extracted files or a disc
// image (.iso), which it mounts as D:; false after telling the player what is missing
struct GameFiles {
    std::filesystem::path dir;
    std::vector<uint8_t> xbe;
#ifdef XBE_PORTABLE_GUEST
    std::string disc_error;
#endif
};
#ifdef XBE_PORTABLE_GUEST
bool PreparePortableGuest(GameFiles& game);
#endif
bool FindGame(GameFiles& game);
int Instance();  // --instance N on the command line, 0 without: a second copy on this PC for system link tests
void* Window();  // HWND
// boot splash: GameInfo::splash .bmp or .png beside the exe, up before the game window
bool OpenSplash();        // window thread, at launch; false without one, and the game window opens at once
void SplashFirstFrame();  // the game's first Swap: waits out the splash's minimum, then opens the game window
void CloseSplash();       // window thread
void OpenGameWindow(bool apply = true);  // any thread but the window thread's; returns once the window is up
// relaunched: the previous instance keeps its window up until this one has shown its first frames (handover.cpp)
bool StartHandover();   // window thread, at launch; true: the game window starts hidden
bool HandingOver();
void FinishHandover();  // any thread but the window thread's: opens the game window, lets the old instance go

// held around ImGui: the window thread's messages and the renderer's frame
std::recursive_mutex& UiLock();

// what the game repo defines once
struct Option {  // a setting in the settings file, flag or value
    const char* key;
    bool* flag;
    uint32_t* value;
};
struct IndexedTextureOverlay {
    bool (*matches)(uint32_t width, uint32_t height, const uint8_t* indices, const uint32_t* palette);
    uint32_t (*variant)();  // 0 = original atlas, non-zero = overlay variant to apply
    void (*apply)(uint8_t* bgra, uint32_t pitch);
    // Optional variant-aware replacement. Scales 1, 2 and 4 are supported.
    void (*apply_variant)(uint8_t* bgra, uint32_t pitch, uint32_t variant) = nullptr;
    uint32_t (*scale)(uint32_t variant) = nullptr;
    // Optional palette adjustment for one indexed texture, shared by its mip levels.
    void (*map_palette)(const gpu::TextureDesc&, const uint8_t* indices, uint32_t* palette) = nullptr;
};
struct ButtonPrompt {
    std::string binding;
    float x, y, width, height; // normalized guest framebuffer rectangle
};

struct GameInfo {
    const wchar_t* title;        // window and splash
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings;        // settings file beside the exe
    const wchar_t* splash;       // .bmp or .png beside the exe
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xbe file name, executable name
    std::vector<Option> options;
    // the settings file's toml::table, for what options cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    std::vector<ButtonPrompt> (*take_button_prompts)();
    void (*draw_button_prompts)(std::span<const ButtonPrompt>);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad, input::ControllerCancel cancel);
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    // The rows of the console's frame that hold picture. A TV overscanned the 480-line signal, so a
    // title could draw a shorter picture inside the frame and no console ever showed the dead rows;
    // a PC window has no overscan and shows them as black bars at the top and bottom. The host
    // presents these rows alone, scaled to the output. Height 0 presents the whole frame.
    uint32_t picture_top = 0, picture_height = 0;
    const IndexedTextureOverlay* indexed_texture_overlay = nullptr;
    // Optional guest return address for a CopyRects that must finish before CPU writes resume.
    uint32_t ordered_copy_caller = 0;
    // Guest extent of dedicated offscreen D16 shadow maps to leave unscaled on Vulkan.
    std::pair<uint32_t, uint32_t> native_offscreen_d16_extent{};
    // Optional title hook for host Hor+ widening aspect (0 = preserve guest aspect) and WVP row0 constant.
    float (*host_aspect)() = nullptr;
    int hor_plus_vsc_row = -1;
    // The title handles viewport projection itself. Leave its uploaded shader constants intact.
    bool preserve_guest_vs_constants = false;
    // Run SMAA / FidelityFX CAS on the swap surface right before Present when enabled.
    bool post_process_on_swap = false;
    // Optional 3x3 linear-space colour matrix on presented frame; null uses Settings::colour_blind.
    bool (*frame_colour)(float m[9]) = nullptr;
    // Optional console language callback (XC_LANGUAGE id); null uses default English.
    uint32_t (*language)() = nullptr;
    // Optional hard disk folder override; null uses default.
    const wchar_t* hdd = nullptr;
    // Optional portable preparation UI branding; null or empty uses SDK defaults.
    const char* preparation_header = nullptr;
    const char* preparation_title = nullptr;
};
extern const GameInfo kGame;

// Pauses guest execution, clock and audio when Settings::pause_on_focus_loss is enabled and window is unfocused.
void WaitForFocus();

// sleeps out the rest of the frame for the fps cap
void Pace();

}  // namespace app

#include "xdk/hle.h"
#include "kernel/memory.h"
#include "native_menu_state.h"
#include "graphics_menu.h"
#if defined(__linux__) || defined(XBE_VK_TARGET)
#include "app/app.h"
#include "native_audio_settings.h"
#include "prompt_bindings.h"
#include "controller_icons.h"
#include "linux_gameplay_prompts.h"
#include "core/desktop_input.h"
#endif
#include <unordered_map>
#include <string>
#include <string_view>
#include <cstring>
#include <bit>
using kernel::R32;
X86_EXTERN_FUNC(__imp__sub_00053680);
X86_EXTERN_FUNC(__imp__sub_00049F00);
X86_EXTERN_FUNC(__imp__sub_0004A220);
X86_EXTERN_FUNC(__imp__sub_000FB700);
#if defined(__linux__) || defined(XBE_VK_TARGET)
X86_EXTERN_FUNC(__imp__sub_00025850);
X86_FUNC(sub_00025850) {
    constexpr uint32_t activeSettings = 0x323464;
    bool changed = false;
    if (ctx.ecx == activeSettings) {
        const auto caller = R32(ctx.esp);
        const auto group = R32(ctx.esp + 4);
        // Slider callbacks hold the current menu event in ESI.
        const auto event = group == 3 && native_audio::IsSlider(caller) ? R32(ctx.esi) : 0;
        changed = native_audio::Sync(base + activeSettings, group, caller, event);
    }
    __imp__sub_00025850(ctx, base);
    if (changed) app::Save();
}

X86_EXTERN_FUNC(__imp__sub_00051B40);
X86_EXTERN_FUNC(__imp__sub_000FB270);
X86_EXTERN_FUNC(__imp__sub_000FBAE0);
X86_EXTERN_FUNC(__imp__sub_00123900);
#endif
namespace {
struct Role { int row; bool value; uint32_t style; };
std::unordered_map<uint32_t,Role> roles;
std::unordered_map<uint32_t,uint32_t> strings;
thread_local uint32_t text_node=0;
int last_label=-1;
uint32_t previous_controller=0;
float menu_row_spacing = 0;
bool compact_highlight = false;
uint32_t Read(uint32_t a){return R32(a);}
#if defined(__linux__) || defined(XBE_VK_TARGET)
thread_local uint32_t keyboardFont = 0;
thread_local bool keyboardShadow = false;
thread_local std::string_view keyboardCaption;
thread_local std::string_view keyboardCaptionSecond;
enum class PdaButton { Confirm, Back, Secondary, Tertiary };
struct PdaCaption {
    PdaButton button;
    uint32_t style;
};
std::unordered_map<uint32_t, PdaCaption> pdaCaptions;

const PdaCaption* FindPdaCaption(uint32_t node) {
    const auto found = pdaCaptions.find(node);
    if (found == pdaCaptions.end() || found->second.style != R32(node + 0xDC)) return nullptr;
    return &found->second;
}

void DiscoverHostCaption(uint32_t descriptor, uint32_t node, const PdaCaption& caption) {
    if (descriptor == 0x00332B14 && (caption.button == PdaButton::Confirm || caption.button == PdaButton::Back)) {
        roles.insert_or_assign(node, Role{caption.button == PdaButton::Confirm ? 5 : 6, false, caption.style});
    } else if (descriptor == 0x003329AC || descriptor == GraphicsMenu_KeyboardDescriptor() || descriptor == GraphicsMenu_PcPortDescriptor()) {
        if (caption.button == PdaButton::Confirm || caption.button == PdaButton::Back) {
            roles.insert_or_assign(node, Role{caption.button == PdaButton::Confirm ? 11 : 12, false, caption.style});
        }
    }
}

bool AddPdaKey(X86Context& ctx, uint8_t* base, uint32_t descriptor, PdaButton button, uint32_t raw,
               uint32_t localized, bool hasReplacement, std::string& text) {
    if (controller_icons::ShowingKeyboard()) return false;
    using prompts::Context;
    using prompts::Control;
    auto context = Context::Menu;
    switch (descriptor) {
    case native_menu::CodesTextEntry: context = Context::PdaTextEntry; break;
    case native_menu::PdaMessages: context = Context::PdaMessages; break;
    case native_menu::PdaMusicList: context = Context::PdaMusicList; break;
    default: break;
    }
    Control control = Control::A;
    switch (button) {
    case PdaButton::Confirm:
        if (hasReplacement && text == "Adjust" &&
            (descriptor == GraphicsMenu_KeyboardDescriptor() || descriptor == GraphicsMenu_PcPortDescriptor()))
            control = Control::Adjust;
        break;
    case PdaButton::Back: control = Control::B; break;
    case PdaButton::Secondary: control = Control::X; break;
    case PdaButton::Tertiary: control = Control::Y; break;
    }
    const auto binding = prompts::KeyboardLabel({context, control});
    if (binding.empty()) return false;

    if (!hasReplacement) {
        const auto saved = ctx;
        const auto stringManager = R32(0x0032304C);
        if (localized) {
            ctx.ecx = stringManager;
            raw = kernel::CallGuest(ctx, 0x000F8870, {localized});
            ctx = saved;
        }
        if (raw) {
            const auto* caption = reinterpret_cast<const char*>(base + raw);
            const auto* end = static_cast<const char*>(std::memchr(caption, 0, 128));
            if (end) text.assign(caption, end);
        }
        if (localized) {
            ctx.ecx = stringManager;
            kernel::CallGuest(ctx, 0x000F8230, {localized});
            ctx = saved;
        }
    }
    if (text.empty()) return false;
    text += " (" + binding + ")";
    return true;
}
#endif

bool Active(){
    const uint32_t pagerState = Read(0x00329A10);
    if (pagerState != 1 && pagerState != 2) return false;
    const auto desc = native_menu::Descriptor(Read);
    return desc == native_menu::MainMenuDescriptor || desc == 0x00332B14 || desc == 0x003329AC ||
           (desc && (desc == GraphicsMenu_KeyboardDescriptor() || desc == GraphicsMenu_PcPortDescriptor())) ||
           desc == 0x003328F8 || desc == 0x00332844;
}
uint32_t FindWidget(X86Context& ctx, uint32_t controller, int index) {
    const auto saved = ctx;
    ctx.ecx = R32(controller + 8);
    const auto name = R32(R32(controller + 12) + 0x28 + index * 4);
    const auto widget = kernel::CallGuest(ctx, 0x000495C0, {name});
    ctx = saved;
    return widget;
}

float MenuRowSpacing(X86Context& ctx, uint32_t controller, int index) {
    const auto current = FindWidget(ctx, controller, index);
    const auto previous = FindWidget(ctx, controller, index - 1);
    if (!current || !previous) return 0;
    // 489D0 uses the widget's scene node position to place the highlight.
    const auto currentNode = R32(current + 4);
    const auto previousNode = R32(previous + 4);
    if (!currentNode || !previousNode) return 0;
    return std::bit_cast<float>(R32(currentNode + 8)) -
           std::bit_cast<float>(R32(previousNode + 8));
}

void SyncMenuLayout(X86Context& ctx, uint32_t descriptor) {
    const auto controller = native_menu::Controller(Read);
    if (controller == previous_controller) return;
    roles.clear();
    last_label = -1;
    previous_controller = controller;
    compact_highlight = false;
    const int row = descriptor == native_menu::MainMenuDescriptor ? native_menu::ExitGameRow - 1
                  : native_menu::IsOptions(descriptor) ? native_menu::OptionsKeyboardRow : 1;
    menu_row_spacing = MenuRowSpacing(ctx, controller, row);
}

void DiscoverPagerTemplateRole(X86Context& ctx, uint8_t* base, uint32_t node) {
    const auto style = R32(node + 0xDC);
    if (const auto it = roles.find(node); it != roles.end() && it->second.style == style) return;

    // Identify the template text before the first draw submits its glyphs.
    const auto saved = ctx;
    const auto localized = R32(node + 0xB4);
    const auto manager = R32(0x0032304C);
    auto address = R32(node + 0xB0);
    if (localized) {
        ctx.ecx = manager;
        address = kernel::CallGuest(ctx, 0x000F8870, {localized});
        ctx = saved;
    }

    const std::string_view text = address ? reinterpret_cast<const char*>(base + address) : "";
    constexpr std::string_view labels[] = {"Ring Mode", "Wallpaper", "Default"};
    int role = -1;
    bool value = false;
    if (text == "Customize Pager") role = 10;
    else if (text == "Select" || text == "Change" || text == "Toggle On/Off" || text == "Toggle") role = 11;
    else if (text == "Back") role = 12;
    else if (!text.empty()) {
        // Both the Wallpaper value and the reset action can read "Default".
        for (int i = 0; i < 3; ++i) {
            if (text != labels[i] || (i == 2 && last_label == 1)) continue;
            role = i;
            last_label = i;
            break;
        }
        if (role < 0 && last_label >= 0 && last_label < 2) {
            role = last_label;
            value = true;
            last_label = -1;
        }
    }
    if (role >= 0) roles.insert_or_assign(node, Role{role, value, style});

    if (localized) {
        ctx.ecx = manager;
        kernel::CallGuest(ctx, 0x000F8230, {localized});
        ctx = saved;
    }
}

void Select(X86Context& ctx, const GraphicsMenuRows& rows) {
    int index = GraphicsMenu_TakeNativeSelection();
    if (compact_highlight != (rows.count != 0)) {
        compact_highlight = rows.count != 0;
        if (index < 0) index = 0;
    }
    if(index<0)return;
    const auto controller=native_menu::Controller(Read);
    if(!controller)return;
    const auto saved=ctx;
    const auto widget = FindWidget(ctx, controller, index);
    if (widget) {
        ctx.ecx = controller;
        const auto descriptor = R32(controller + 12);
        const int shift = (descriptor == native_menu::MainMenuDescriptor && MainMenu_ExitSelected())
            ? 1 : (native_menu::IsOptions(descriptor) ? OptionsMenu_HighlightOffset() : 0);
        const float offset = rows.count ? (rows.selected * rows.row_scale - rows.top_margin_rows) : float(shift);
        const auto node = R32(widget + 4);
        if (offset != 0.0f && node) {
            // The native selection routine positions the existing highlight.
            const auto y = node + 8;
            const auto original = R32(y);
            kernel::W32(y, std::bit_cast<uint32_t>(std::bit_cast<float>(original) + offset * menu_row_spacing));
            kernel::CallGuest(ctx, 0x00049220, {widget, 1});
            kernel::W32(y, original);
        } else {
            kernel::CallGuest(ctx, 0x00049220, {widget, 1});
        }
    }
    ctx=saved;
}
void PlayPendingSounds(X86Context& ctx) {
    const auto sounds = GraphicsMenu_TakePendingSounds();
    if (sounds.empty()) return;
    constexpr uint32_t manager = 0x0032A170;
    const auto saved = ctx;
    for (int id : sounds) {
        if (id < 0 || id > 8) continue;
        ctx.ecx = manager;
        kernel::CallGuest(ctx, 0x00048BC0, {static_cast<uint32_t>(id), 0x3F800000u});
        ctx = saved;
    }
}

void PushHostPagerSubmenu(X86Context& ctx, uint8_t* base, uint32_t descriptorOut, uint32_t controllerOut,
                          void (*setDescriptor)(uint32_t)) {
    constexpr uint32_t manager = native_menu::PagerManager;
    constexpr uint32_t pagerDescriptor = 0x00332BC8;
    const auto parent = native_menu::Controller(Read);
    const auto active = native_menu::Descriptor(Read);
    if (!parent || !native_menu::IsOptions(active) ||
        R32(manager + 0xC) >= R32(manager + 0x10)) return;

    // Resolve the scene's pager template exactly as the original open-widget
    // handler 4A220 does, without activating the Customize widget.
    const auto saved = ctx;
    ctx.ecx = R32(parent + 8);
    const auto widget = kernel::CallGuest(ctx, 0x000495C0, {R32(active + 0x34)});
    ctx = saved;
    if (!widget) return;
    const auto registryEntry = R32(widget + 0x1C);
    const auto widgetManager = R32(widget + 0xC);
    if (!registryEntry || widgetManager != manager) return;
    ctx.ecx = manager;
    const auto original = kernel::CallGuest(ctx, 0x00049610, {registryEntry + 0xC4});
    ctx = saved;
    if (!original || R32(original + 0xC) != pagerDescriptor) return;

    std::memcpy(base + descriptorOut, base + pagerDescriptor, 0xAC);
    std::memcpy(base + controllerOut, base + original, 0x18);
    kernel::W32(controllerOut + 4, R32(original));
    kernel::W32(controllerOut + 0xC, descriptorOut);
    // Settings actions belong to the host. The original pager callbacks
    // remain on its own controller, including wallpaper and ring mode.
    kernel::W32(controllerOut + 0x10, 0);
    kernel::W32(controllerOut + 0x14, 0);
    setDescriptor(descriptorOut);
    ctx.ecx = manager;
    kernel::CallGuest(ctx, 0x00049F20, {controllerOut});
    ctx = saved;
    // The highlight can draw before the first TextNode. Position it while
    // entering the host scene, using its layout instead of the Options row.
    GraphicsMenu_TakeNativeSelection();
    SyncMenuLayout(ctx, descriptorOut);
    Select(ctx, GraphicsMenu_CompactRows());
}

bool SubmenuTransition(X86Context& ctx, uint8_t* base) {
    constexpr uint32_t manager = native_menu::PagerManager;
    const auto active = native_menu::Descriptor(Read);
    auto handle = [&](int transition, uint32_t currentDesc, void (*setDesc)(uint32_t),
                      uint32_t& descStorage, uint32_t& ctrlStorage) {
        if (transition < 0 && active && active == currentDesc) {
            const auto saved = ctx;
            ctx.ecx = manager;
            kernel::CallGuest(ctx, 0x00049FC0, {});
            ctx = saved;
            return true;
        }
        if (transition != 1 || !native_menu::IsOptions(active)) return false;
        if (!descStorage) descStorage = mem::AllocSystem(0xAC, 16);
        if (!ctrlStorage) ctrlStorage = mem::AllocSystem(0x18, 16);
        if (descStorage && ctrlStorage) {
            PushHostPagerSubmenu(ctx, base, descStorage, ctrlStorage, setDesc);
        }
        return true;
    };
    static uint32_t kbmDesc = 0, kbmCtrl = 0;
    static uint32_t pcDesc = 0, pcCtrl = 0;
    const int keyboard = GraphicsMenu_TakeKeyboardTransition();
    const int pcPort = GraphicsMenu_TakePcPortTransition();
    return handle(keyboard, GraphicsMenu_KeyboardDescriptor(), GraphicsMenu_SetKeyboardDescriptor, kbmDesc, kbmCtrl) ||
           handle(pcPort, GraphicsMenu_PcPortDescriptor(), GraphicsMenu_SetPcPortDescriptor, pcDesc, pcCtrl);
}

bool ResumePauseMenu(X86Context& ctx) {
    const auto controller = native_menu::Controller(Read);
    const auto widget = FindWidget(ctx, controller, 0); // Continue
    const auto vtable = widget ? R32(widget) : 0;
    const auto dispatch = vtable ? R32(vtable + 8) : 0;
    if (!dispatch) return false;

    // Invoke the same widget action as native menu dispatch (49D6E), with
    // only its confirm bit. No synthetic A reaches the guest controller.
    const auto saved = ctx;
    ctx.esp -= 4;
    const auto event = ctx.esp;
    kernel::W32(event, 0x10);
    ctx.ecx = widget;
    kernel::CallGuest(ctx, dispatch, {event});
    ctx = saved;
    return true;
}

}

X86_FUNC(sub_00049F00) {
    if (ctx.ecx == native_menu::PagerManager) {
        // Both title and pause PDA enter here before the native menu reads
        // cached button edges. The transition owns that update's input.
        const auto descriptor = native_menu::Descriptor(Read);
        if ((GraphicsMenu_TakeResumeRequest() && native_menu::CanResumeWithCancel(descriptor, Read) &&
             ResumePauseMenu(ctx)) ||
            SubmenuTransition(ctx, base) ||
            (descriptor && (descriptor == GraphicsMenu_PcPortDescriptor() ||
                            descriptor == GraphicsMenu_KeyboardDescriptor()))) {
            ctx.esp += 4;
            return;
        }
        if (native_menu::IsOptions(descriptor)) {
            // Confirm the current logical row even if navigation and confirm
            // arrive before the next text draw positions the highlight.
            SyncMenuLayout(ctx, descriptor);
            Select(ctx, {});
        }
    }
    __imp__sub_00049F00(ctx, base);
}

X86_FUNC(sub_0004A220) {
    // The host rows share Options widgets for their highlight. A native
    // confirmation edge must never open the scene attached to those widgets.
    if (R32(ctx.ecx + 0xC) == native_menu::PagerManager &&
        native_menu::IsOptions(native_menu::Descriptor(Read))) {
        const auto event = R32(ctx.esp + 4);
        const auto actions = R32(event);
        const auto nativeActions = native_menu::OptionsNativeWidgetActions(OptionsMenu_SelectedRow(), actions);
        if (nativeActions != actions) {
            kernel::W32(event, nativeActions);
        }
    }
    __imp__sub_0004A220(ctx, base);
}

#if defined(__linux__) || defined(XBE_VK_TARGET)
X86_FUNC(sub_00051B40) {
    // Localized caption setters in the master PDA (1E850) and other PDA scenes (56290).
    const auto node = ctx.ecx;
    PdaButton button;
    switch (R32(ctx.esp)) {
        case 0x1E8A1: case 0x562FF: button = PdaButton::Back; break;
        case 0x1E929: case 0x56347: button = PdaButton::Confirm; break;
        case 0x1E9AC: case 0x5639D: button = PdaButton::Secondary; break;
        case 0x1EA2F: case 0x563FA: button = PdaButton::Tertiary; break;
        default:
            __imp__sub_00051B40(ctx, base);
            return;
    }
    pdaCaptions.insert_or_assign(node, PdaCaption{button, R32(node + 0xDC)});
    __imp__sub_00051B40(ctx, base);
}
#endif

// The expanded lists replay the first native label/value TextNodes at the
// original row stride. No scene nodes are inserted into the guest controller.
bool DrawCompactRows(X86Context& ctx, uint8_t* base, uint32_t node, const Role& role, const GraphicsMenuRows& rows, uint32_t descriptor) {
    const int nativeRows = (descriptor == GraphicsMenu_KeyboardDescriptor() || descriptor == GraphicsMenu_PcPortDescriptor()) ? 3 : 4;
    if (!rows.count || role.row < 0 || role.row >= nativeRows || !menu_row_spacing) return false;
    if (role.row != 0) return true;

    auto& address = strings[node];
    if (!address) address = mem::AllocSystem(256, 16);
    if (!address) return false;
    const auto saved = ctx;
    const uint32_t raw = R32(node + 0xB0), localized = R32(node + 0xB4);
    const uint32_t width = R32(node + 0xC0), y = R32(node + 0x44);
    for (int row = 0; row < rows.count; ++row) {
        auto text = GraphicsMenu_CompactRowText(row, role.value);
#if defined(__linux__) || defined(XBE_VK_TARGET)
        const auto previousCaption = keyboardCaption;
        const auto previousSecond = keyboardCaptionSecond;
        std::string binding;
        if (role.value && descriptor == GraphicsMenu_KeyboardDescriptor() &&
            controller_icons::ShowingKeyboard() && !text.empty() && text != "Mouse") {
            binding = text == "Mouse Wheel" ? "Wheel Up" : text;
            keyboardCaption = binding;
            keyboardCaptionSecond = text == "Mouse Wheel" ? "Wheel Down" : "";
            text = keyboardCaptionSecond.empty() ? "\x01" : "\x01 \x04";
        }
#endif
        if (text.empty() || text.size() >= 256) continue;
        std::memcpy(base + address, text.c_str(), text.size() + 1);
        kernel::CallGuest(ctx, 0x00051A80, {address});
        ctx = saved;
        const float position = std::bit_cast<float>(y) + (row * rows.row_scale - rows.top_margin_rows) * menu_row_spacing;
        kernel::W32(node + 0x44, std::bit_cast<uint32_t>(position));
        __imp__sub_00053680(ctx, base);
#if defined(__linux__) || defined(XBE_VK_TARGET)
        keyboardCaption = previousCaption;
        keyboardCaptionSecond = previousSecond;
#endif
        ctx = saved;
    }
    kernel::W32(node + 0xB0, raw);
    kernel::W32(node + 0xB4, localized);
    kernel::W32(node + 0xC0, width);
    kernel::W32(node + 0x44, y);
    return true;
}

X86_FUNC(sub_00053680) {
#if defined(__linux__) || defined(XBE_VK_TARGET)
    SyncPagerPrompt(ctx, base);
#endif
    PlayPendingSounds(ctx);
    const auto node=ctx.ecx;
    const auto descriptor = native_menu::Descriptor(Read);
    const bool active=Active();
    const auto compact = GraphicsMenu_CompactRows();
#if defined(__linux__) || defined(XBE_VK_TARGET)
    const auto* pdaCaption = FindPdaCaption(node);
#endif
    if(active) {
        SyncMenuLayout(ctx, descriptor);
        Select(ctx, compact);
#if defined(__linux__) || defined(XBE_VK_TARGET)
        if (pdaCaption) DiscoverHostCaption(descriptor, node, *pdaCaption);
#endif
        if (descriptor == GraphicsMenu_PcPortDescriptor() || descriptor == GraphicsMenu_KeyboardDescriptor()) {
            DiscoverPagerTemplateRole(ctx, base, node);
        }
    } else previous_controller=0;
    if (const auto it = roles.find(node); active && it != roles.end() && it->second.style == R32(node + 0xDC) &&
        DrawCompactRows(ctx, base, node, it->second, compact, descriptor)) {
        // The repeated draws restore their entry context. Consume the guest
        // return address once for the intercepted TextNode call (53B5A).
        ctx.esp += 4;
        return;
    }
    const auto old_node=text_node;text_node=active?node:0;
    const uint32_t raw=R32(node+0xB0),localized=R32(node+0xB4),width=R32(node+0xC0);
    bool replaced=false;
    std::string value;
    bool has_replacement = false;
    if(active) if(auto it=roles.find(node);it!=roles.end() && it->second.style==R32(node+0xDC)) {
        const auto desc = native_menu::Descriptor(Read);
        if (desc == 0x00332B14) {
            has_replacement = GraphicsMenu_NativeText(it->second.row, it->second.value, value);
        } else if (desc == 0x003329AC) {
            has_replacement = ControlsMenu_NativeText(it->second.row, it->second.value, value);
        } else if ((desc && desc == GraphicsMenu_KeyboardDescriptor())) {
            has_replacement = KeyboardMouseMenu_NativeText(it->second.row, it->second.value, value);
        } else if ((desc && desc == GraphicsMenu_PcPortDescriptor())) {
            has_replacement = PcPortMenu_NativeText(it->second.row, it->second.value, value);
        } else if (desc == 0x003328F8 || desc == 0x00332844) {
            const int physicalRow = it->second.row - 20;
            if (physicalRow >= 0 && physicalRow < 6) {
                const int row = physicalRow >= 3 ? physicalRow + 2
                              : (physicalRow >= 1 ? physicalRow + 1 : 0);
                if (const char* label = native_menu::OptionsLabel(desc == 0x00332844, row)) {
                    value = label;
                    has_replacement = true;
                }
            }
        }
    }
#if defined(__linux__) || defined(XBE_VK_TARGET)
    if (pdaCaption && AddPdaKey(ctx, base, descriptor, pdaCaption->button, raw, localized, has_replacement, value)) {
        has_replacement = true;
    }
    if (!has_replacement && GameplayPromptText(node, localized, value)) {
        has_replacement = true;
    }
    if (!has_replacement && raw) {
        const char* str = reinterpret_cast<const char*>(base + raw);
        if (raw == 0x002C0D30 || std::strcmp(str, "Press Start") == 0 || std::strcmp(str, "Press Enter") == 0) {
            value = input::DesktopUsesKeyboardPrompts() ? "Press Enter" : "Press Start";
            std::memcpy(base + 0x002C0D30, value.c_str(), 12);
            has_replacement = true;
        }
    }
    const uint32_t pagerLabel = R32(0x003306C0);
    if (!has_replacement && pagerLabel && node == pagerLabel && PagerUnreadActive()) {
        if (input::DesktopUsesKeyboardPrompts() && !controller_icons::ShowingKeyboard()) {
            value = "[Esc]";
            has_replacement = true;
        }
    }
#endif
    if (has_replacement) {
        auto& address = strings[node];
        if (!address) address = mem::AllocSystem(256, 16);
        if (address && value.size() < 256) {
            std::memcpy(base + address, value.c_str(), value.size() + 1);
            const auto saved = ctx;
            ctx.ecx = node;
            // 51A80 is the original raw-text setter and measures the new width.
            kernel::CallGuest(ctx, 0x00051A80, {address});
            ctx = saved;
            replaced = true;
        }
    }
    const auto role = active ? roles.find(node) : roles.end();
    const int row = role == roles.end() ? -1 : role->second.row;
    const bool options = native_menu::IsOptions(descriptor);
    const char* extraLabel = nullptr;
    float extraOffset = 0;
    float realOffset = 0;
    if (options && row == 21) {
        extraLabel = native_menu::OptionsLabel(false, native_menu::OptionsKeyboardRow);
        realOffset = menu_row_spacing;
    } else if (options && row == 22) {
        realOffset = menu_row_spacing;
    } else if (options && row == 23) {
        extraLabel = native_menu::OptionsLabel(false, native_menu::OptionsPcPortRow);
        extraOffset = menu_row_spacing;
        realOffset = 2.0f * menu_row_spacing;
    } else if (options && (row == 24 || row == 25)) {
        realOffset = 2.0f * menu_row_spacing;
    } else if (descriptor == native_menu::MainMenuDescriptor && row == native_menu::ExitGameRow - 1) {
        extraLabel = native_menu::MainMenuLabel(native_menu::ExitGameRow);
        extraOffset = menu_row_spacing;
    }
    const auto y = R32(node + 0x44);
    const auto setY = [&](float offset) {
        kernel::W32(node + 0x44, std::bit_cast<uint32_t>(std::bit_cast<float>(y) + offset));
    };
    if (extraLabel && menu_row_spacing != 0) {
        static const uint32_t label = mem::AllocSystem(sizeof("Keyboard & Mouse"), 16);
        if (label) {
            std::memcpy(base + label, extraLabel, std::strlen(extraLabel) + 1);
            const auto draw = ctx;
            const auto currentRaw = R32(node + 0xB0);
            const auto currentLocalized = R32(node + 0xB4);
            const auto currentWidth = R32(node + 0xC0);
            kernel::CallGuest(ctx, 0x00051A80, {label});
            ctx = draw;
            setY(extraOffset);
            __imp__sub_00053680(ctx, base);
            kernel::W32(node + 0xB0, currentRaw);
            kernel::W32(node + 0xB4, currentLocalized);
            kernel::W32(node + 0xC0, currentWidth);
            ctx = draw;
        }
    }
    // 52D80 assembles the text transform using the local Y translation.
    const bool shift = realOffset != 0.0f || extraOffset != 0.0f;
    if (realOffset != 0.0f) setY(realOffset);
    else if (shift) kernel::W32(node + 0x44, y);
    __imp__sub_00053680(ctx,base);
    if (shift) kernel::W32(node + 0x44, y);
    if(replaced){kernel::W32(node+0xB0,raw);kernel::W32(node+0xB4,localized);kernel::W32(node+0xC0,width);}
    text_node=old_node;
}
// Discover TextNode roles from actual localized labels, not allocation addresses.
// Subsequent draws replace their raw-text property before the original renderer.
X86_FUNC(sub_000FB700) {
    if (text_node && !roles.contains(text_node) && Active()) {
        const auto address=R32(ctx.esp+16);
        if(address) {
            const char* value=reinterpret_cast<const char*>(base+address);
            const auto desc=native_menu::Descriptor(Read);
            if (desc == 0x00332844 &&
                (std::strcmp(value, "Enable Autosave") == 0 ||
                 std::strcmp(value, "Disable Autosave") == 0 ||
                 std::strcmp(value, "Autosave") == 0)) {
                roles.try_emplace(text_node, Role{25, false, R32(text_node+0xDC)});

            } else if (desc==0x00332B14) {
                // Audio/Video
                const char* labels[]={"Sound Effect Volume","Voice-Over Volume","Music Volume","Default"};
                int role=-1;bool is_value=false;
                for(int i=0;i<4;++i)if(std::strcmp(value,labels[i])==0){role=i;last_label=i;break;}
                if(std::strcmp(value,"Audio/Video")==0)role=4;
                if(std::strcmp(value,"Toggle On/Off")==0)role=5;
                if(std::strcmp(value,"Back")==0)role=6;
                const bool numeric=*value && std::strspn(value,"0123456789")==std::strlen(value);
                if(role<0 && numeric && last_label>=0 && last_label<3){role=last_label;is_value=true;}
                if(role>=0)roles[text_node]={role,is_value,R32(text_node+0xDC)};
            } else if (desc==0x003329AC) {
                // Controls Submenu
                const char* labels[]={"Dynamic HUD","Vibration","Crouch Mode","Game Hints","Default"};
                int role=-1;bool is_value=false;
                for(int i=0;i<5;++i)if(std::strcmp(value,labels[i])==0){role=i;last_label=i;break;}
                if(std::strcmp(value,"Game")==0)role=10; // Submenu title
                if(std::strcmp(value,"Toggle On/Off")==0)role=11; // (A) hint
                if(std::strcmp(value,"Back")==0)role=12; // (B) hint
                if(role<0 && last_label>=0 && last_label<=3 &&
                   (std::strcmp(value,"On")==0 || std::strcmp(value,"Off")==0 ||
                    std::strcmp(value,"Toggle")==0 || std::strcmp(value,"Hold")==0)) {
                    role=last_label;is_value=true;last_label=-1;
                }
                if(role>=0)roles[text_node]={role,is_value,R32(text_node+0xDC)};
            } else if (desc == native_menu::MainMenuDescriptor) {
                for (int row = 0; row < native_menu::ExitGameRow; ++row) {
                    if (std::strcmp(value, native_menu::MainMenuLabel(row)) == 0) {
                        roles[text_node] = {row, false, R32(text_node+0xDC)};
                        break;
                    }
                }
            } else if (desc==0x003328F8 || desc==0x00332844) {
                // Options Menu (Main Menu Options & Pause Menu Options)
                if(std::strcmp(value,"Game")==0) {
                    roles[text_node]={20,false,R32(text_node+0xDC)};
                } else if(std::strcmp(value,"Camera")==0) {
                    roles[text_node]={21,false,R32(text_node+0xDC)};
                } else if(std::strcmp(value,"Audio")==0 || std::strcmp(value,"Audio/Video")==0) {
                    roles[text_node]={22,false,R32(text_node+0xDC)};
                } else if(std::strcmp(value,"Customize Pager")==0 || std::strcmp(value,"Customize")==0) {
                    roles[text_node]={23,false,R32(text_node+0xDC)};
                } else if(std::strcmp(value,"Credits")==0 || std::strcmp(value,"Codes")==0) {
                    roles[text_node]={24,false,R32(text_node+0xDC)};
                }
            }
        }
    }
#if defined(__linux__) || defined(XBE_VK_TARGET)
    const auto previousFont = keyboardFont;
    const auto previousShadow = keyboardShadow;
    keyboardFont = controller_icons::ShowingKeyboard() ? ctx.ecx : 0;
    keyboardShadow = keyboardFont != 0 && R32(ctx.esp) == 0x00053A95u;
#endif
    __imp__sub_000FB700(ctx,base);
#if defined(__linux__) || defined(XBE_VK_TARGET)
    keyboardFont = previousFont;
    keyboardShadow = previousShadow;
#endif
}

#if defined(__linux__) || defined(XBE_VK_TARGET)
X86_FUNC(sub_000FBAE0) {
    // TextBox (0x000551C0) draws wrapped PDA/tutorial text in two passes:
    // shadow first (0x000554C7) and foreground second (0x00055550).
    const auto previousShadow = keyboardShadow;
    keyboardShadow = controller_icons::ShowingKeyboard() && R32(ctx.esp) == 0x000554C7u;
    __imp__sub_000FBAE0(ctx, base);
    keyboardShadow = previousShadow;
}

X86_FUNC(sub_000FB270) {
    // Wrapped line renderer used by sub_000FBAE0; ECX holds the active font.
    const auto previousFont = keyboardFont;
    keyboardFont = controller_icons::ShowingKeyboard() ? ctx.ecx : 0;
    __imp__sub_000FB270(ctx, base);
    keyboardFont = previousFont;
}

X86_FUNC(sub_00123900) {
    // FB700 and FB270 draw special characters through this sprite call. The
    // queued character record retains the original font table entry.
    const uint32_t caller = R32(ctx.esp);
    if (keyboardFont && (caller == 0x000FBA98u || caller == 0x000FB56Fu)) {
        const auto entry = R32(ctx.esi + 4);
        const auto index = (entry - keyboardFont) / 12;
        if (index >= 1 && index <= 9 && (entry - keyboardFont) % 12 == 0) {
            if (keyboardShadow) {
                // Suppress the drop-shadow pass (53A95 / 554C7) so keyboard icons are drawn once.
                ctx.esp += 4;
                return;
            }
            if (caller == 0x000FBA98u) {
                std::string label;
                if (index == 1 && !keyboardCaption.empty()) label = keyboardCaption;
                else if (index == 4 && !keyboardCaptionSecond.empty()) label = keyboardCaptionSecond;
                else if (auto control = prompts::ControlFromGlyph(static_cast<char>(index)))
                    label = prompts::KeyboardLabel({prompts::Context::Gameplay, *control});
                const auto arg = [&](uint32_t offset) { return uint16_t(R32(ctx.esp + offset)); };
                if (controller_icons::QueueKeyboardIcon(label, int16_t(arg(4)), int16_t(arg(8)), arg(16), arg(20))) {
                    ctx.esp += 4;
                    return;
                }
            }
        }
    }
    __imp__sub_00123900(ctx, base);
}
#endif

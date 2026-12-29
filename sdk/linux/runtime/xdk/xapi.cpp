// XAPI functions that talk to hardware: controller ports and the hard disk cache partition
#include <chrono>

#include "core/input.h"
#include "xdk/hle.h"
#include "xdk/layout.h"

using namespace kernel;

namespace {

// XPP device type records: CurrentConnected, ChangeConnected, PreviousConnected
constexpr uint32_t kGamepadType = SYM(XPP_GamepadType);
constexpr uint32_t kMemoryUnitType = SYM(XPP_MemoryUnitType);

std::mutex g_ports_lock;
bool g_poller = false;

void UpdatePorts() {
    std::lock_guard<std::mutex> lock(g_ports_lock);
    uint32_t cur = 0;
    for (int p = 0; p < 4; p++)
        if (input::Connected(p)) cur |= 1u << p;
    uint32_t old = R32(kGamepadType + XDK_XPP_Current);
    if (cur != old) {
        W32(kGamepadType + XDK_XPP_Changed, R32(kGamepadType + XDK_XPP_Changed) | (cur ^ old));
        W32(kGamepadType + XDK_XPP_Current, cur);
        LOGI("xapi: controller ports now %X", cur);
    }
}

struct Handle {
    uint32_t port;
    uint32_t packet;
    uint64_t generation;
    input::Pad last;
};
uint64_t g_generation = 0;
std::unordered_map<uint32_t, Handle> g_handles;

}  // namespace

HLE_STDCALL(XMountUtilityDrive, 1) {
    CreateSymbolicLink("\\??\\Z:", "\\Device\\Harddisk0\\Partition5");
    return 1;
}

HLE_STDCALL(XInitDevices, 2) {
    XDK_REQUIRE("xapi", XDK_KEY(XPP_Current), XDK_KEY(XPP_Changed), XDK_KEY(XPP_Previous), XDK_DATA(XPP_GamepadType));
    W32(kGamepadType + XDK_XPP_Current, 0);
    W32(kGamepadType + XDK_XPP_Changed, 0);
    W32(kGamepadType + XDK_XPP_Previous, 0);
    if constexpr (HAS_XPP_MemoryUnitType != 0) {  // titles without memory unit support have no record
        W32(kMemoryUnitType + XDK_XPP_Current, 0);
        W32(kMemoryUnitType + XDK_XPP_Changed, 0);
        W32(kMemoryUnitType + XDK_XPP_Previous, 0);
    }
    UpdatePorts();
    if (!g_poller) {
        g_poller = true;
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                UpdatePorts();
            }
        }).detach();
    }
    return 0;
}

HLE_STDCALL(XInputOpen, 4) {
    uint32_t type = a[0], port = a[1];
    if (type != kGamepadType || port > 3) {
        LOGI("xapi: XInputOpen rejected type=0x%X (want 0x%X) port=%u", type, kGamepadType, port);
        return 0;
    }
    uint32_t h = mem::AllocSystem(16);
    if (!h) return 0;
    std::lock_guard<std::mutex> lock(g_ports_lock);
    g_handles[h] = {port, 0, ++g_generation, {}};
    LOGI("xapi: XInputOpen port=%u handle=0x%X", port, h);
    return h;
}

HLE_STDCALL(XInputClose, 1) {
    std::lock_guard<std::mutex> lock(g_ports_lock);
    if (g_handles.erase(a[0])) mem::FreeSystem(a[0]);
    return 0;
}

HLE_STDCALL(XInputGetCapabilities, 2) {
    uint32_t port;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(g_ports_lock);
        auto it = g_handles.find(a[0]);
        if (it == g_handles.end()) return 6;
        port = it->second.port;
        generation = it->second.generation;
    }
    const bool connected = input::Connected(int(port));
    std::lock_guard<std::mutex> lock(g_ports_lock);
    auto it = g_handles.find(a[0]);
    if (it == g_handles.end() || it->second.generation != generation) return 6;
    if (!connected) return 1167;
    // Packed XINPUT_CAPABILITIES for the virtual standard Xbox gamepad.
    const uint32_t out = a[1];
    g_base[out] = 1;     // subtype
    W16(out + 1, 0);     // reserved
    W16(out + 3, 0xff);  // D-pad, Start, Back and thumb clicks
    std::memset(HostPtr(out + 5), 0xff, 20);  // eight analog buttons, four axes and two motors
    return 0;
}

HLE_STDCALL(XInputGetState, 2) {
    uint32_t port;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(g_ports_lock);
        auto it = g_handles.find(a[0]);
        if (it == g_handles.end()) return 6;  // ERROR_INVALID_HANDLE
        port = it->second.port;
        generation = it->second.generation;
    }
    input::Pad p = input::Poll(int(port));
    if (!p.connected) {
        LOG_FIRST(4, "xapi: XInputGetState port=%u not connected", port);
        return 1167;  // ERROR_DEVICE_NOT_CONNECTED
    }
    std::lock_guard<std::mutex> lock(g_ports_lock);
    // Poll may call title code. Do not resurrect a closed or recycled handle.
    auto it = g_handles.find(a[0]);
    if (it == g_handles.end() || it->second.generation != generation) return 6;
    Handle& h = it->second;
    const bool buttons_changed = p.buttons != h.last.buttons || std::memcmp(p.analog, h.last.analog, 8) != 0;
    if (p != h.last) h.packet++;
    h.last = p;
    if (buttons_changed)
        LOGI("xapi: XInputGetState port=%u packet=%u wButtons=0x%04X analog=%02X %02X %02X %02X %02X %02X %02X %02X", port,
             h.packet, p.buttons, p.analog[0], p.analog[1], p.analog[2], p.analog[3], p.analog[4], p.analog[5], p.analog[6],
             p.analog[7]);
    else
        LOG_FIRST(2, "xapi: XInputGetState port=%u first state packet=%u wButtons=0x%04X", port, h.packet, p.buttons);
    uint32_t s = a[1];
    W32(s, h.packet);  // XINPUT_STATE: packet, buttons, 8 analog buttons, thumbs
    W16(s + 4, p.buttons);
    std::memcpy(HostPtr(s + 6), p.analog, 8);
    W16(s + 14, uint16_t(p.lx));
    W16(s + 16, uint16_t(p.ly));
    W16(s + 18, uint16_t(p.rx));
    W16(s + 20, uint16_t(p.ry));
    return 0;
}

HLE_STDCALL(XInputSetState, 2) {
    uint32_t port;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(g_ports_lock);
        auto it = g_handles.find(a[0]);
        if (it == g_handles.end()) return 6;
        port = it->second.port;
        generation = it->second.generation;
    }
    uint32_t fb = a[1];
    const bool connected = input::Connected(int(port));
    // Claim feedback for this generation after looking up the port. Never hold
    // the handle lock across Rumble, which may call a title hook.
    {
        std::lock_guard<std::mutex> lock(g_ports_lock);
        auto it = g_handles.find(a[0]);
        if (it == g_handles.end() || it->second.generation != generation) return 6;
    }
    if (!connected) {
        W32(fb, 1167);
        return 1167;
    }
    // XINPUT_FEEDBACK_HEADER is dwStatus, hEvent and 58 reserved bytes, the rumble follows
    input::Rumble(int(port), R16(fb + 66), R16(fb + 68));
    W32(fb, 0);
    if (uint32_t ev = R32(fb + 4))
        if (ObjectRef o = FromHandle(ev)) SetEvent(*o);
    return 997;  // ERROR_IO_PENDING, already complete
}

// A recompiled image launches through the XAPI, then a process restart into its executable; any other
// (the dashboard, updates) is refused and the title stays in its menu.
X86_EXTERN_FUNC(GUEST_ORIG(XLaunchNewImageA));
X86_FUNC(GUEST(XLaunchNewImageA)) {
    std::string path = ReadCString(R32(ctx.esp + 4));
    if (ImageExe(path)) {
        GUEST_ORIG(XLaunchNewImageA)(ctx, base);
        return;
    }
    LOGW("xapi: launch of %s refused, it is not recompiled", path.c_str());
    Return(ctx, 2, 2);  // ERROR_FILE_NOT_FOUND
}

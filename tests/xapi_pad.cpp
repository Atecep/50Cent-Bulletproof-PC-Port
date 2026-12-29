// Exercise HLE callbacks with a port whose handle address is recycled mid-poll.
#include "xdk/xapi.cpp"
#include <cstdlib>

static unsigned frees, rumble;
static bool recycle, recycleFeedback, connected = true;
namespace mem {
uint32_t AllocSystem(uint32_t, uint32_t) { return 0x400; }
void FreeSystem(uint32_t) { ++frees; }
}
namespace kernel {
uint8_t* g_base;
static auto feedback = std::make_shared<Object>(ObjType::Event);
ObjectRef FromHandle(uint32_t h) { return h == 42 ? feedback : nullptr; }
int32_t SetEvent(Object& event) {
    if (&event != feedback.get() || R32(0x300)) std::abort();
    return event.signal++;
}
}
namespace logx { void Write(Level, const char*, ...) {} }

static uint32_t Open() {
    X86Context c{};
    c.esp = 0x100;
    W32(0x104, kGamepadType);
    return hle_XInputOpen(c, Args{c});
}

namespace input {
bool Connected(int) {
    if (recycleFeedback) {
        X86Context c{};
        c.esp = 0x200;
        hle_XInputClose(c, Args{c});
        Open();
    }
    return connected;
}
Pad Poll(int) {
    if (recycle) {
        X86Context c{};
        c.esp = 0x200;
        hle_XInputClose(c, Args{c});
        Open();
    }
    return Pad{connected, 16};
}
void Rumble(int, uint16_t left, uint16_t right) {
    if (left != 123 || right != 456) std::abort();
    ++rumble;
}
}

int main() {
    uint8_t ram[2048]{};
    g_base = ram;
    X86Context c{};
    c.esp = 0x200;
    W32(0x204, Open());
    W32(0x208, 0x300);
    Args args{c};
    ram[0x319] = 0x5a;
    if (hle_XInputGetCapabilities(c, args) || ram[0x300] != 1 || R16(0x301) || R16(0x303) != 0xff ||
        ram[0x319] != 0x5a) std::abort();
    for (unsigned i = 5; i < 25; ++i)
        if (ram[0x300 + i] != 0xff) std::abort();
    W32(0x300, 0);
    recycle = true;
    if (hle_XInputGetState(c, args) != 6 || R32(0x300)) std::abort();
    recycle = false;
    for (int i = 0; i < 2; ++i)
        if (hle_XInputGetState(c, args) || R32(0x300) != 1 || R16(0x304) != 16) std::abort();
    W32(0x304, 42);
    W16(0x342, 123);
    W16(0x344, 456);
    connected = false;
    if (hle_XInputGetCapabilities(c, args) != 1167 || R32(0x300) != 1) std::abort();
    if (hle_XInputGetState(c, args) != 1167 || R32(0x300) != 1) std::abort();
    if (hle_XInputSetState(c, args) != 1167 || R32(0x300) != 1167 || rumble) std::abort();
    connected = true;
    recycleFeedback = true;
    if (hle_XInputSetState(c, args) != 6 || R32(0x300) != 1167 || rumble || feedback->signal) std::abort();
    recycleFeedback = false;
    if (hle_XInputSetState(c, args) != 997 || R32(0x300) || rumble != 1 || feedback->signal != 1) std::abort();
    hle_XInputClose(c, args);
    hle_XInputClose(c, args);
    if (hle_XInputSetState(c, args) != 6 || rumble != 1 || feedback->signal != 1) std::abort();
    if (hle_XInputGetCapabilities(c, args) != 6) std::abort();
    if (frees != 3 || hle_XInputGetState(c, args) != 6) std::abort();
}

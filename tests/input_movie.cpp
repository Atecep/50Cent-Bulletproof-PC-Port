#undef NDEBUG
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include "core/input_movie.h"
#include "core/log.h"

namespace logx { void Write(Level, const char*, ...) {} }

int main(int argc, char** argv) {
    assert(argc == 2);
    namespace movie = input::movie;
    movie::PadSample keyboard;
    keyboard.pad.connected = true;
    keyboard.pad.lx = -32768;
    keyboard.desktop = {false, true, true, true};

    movie::PadSample controller;
    controller.pad.connected = true;
    controller.pad.rx = 32767;
    controller.pad.analog[1] = 255;
    controller.desktop = {true, false, false, false};
    controller.cancel = input::ControllerCancel::Forwarded;
    const movie::MouseDelta motion{true, 0.123456791f, -23.5f};

    std::ostringstream text;
    text << "XBER_INPUT 2\r\n";
    movie::Frame first, second;
    first.ports = 3;
    second.ports = 1;
    second.timestampUs = 16667;
    movie::WriteFrame(text, 0, first);
    movie::WritePad(text, 0, keyboard);
    movie::WritePad(text, 0, controller);
    text << "mouse 1\nmouse 0\n";
    movie::WriteDelta(text, motion);
    text << "wheel -1 9\nmark 12000\n";
    movie::WriteFrame(text, 1, second);
    std::istringstream input(text.str());
    std::vector<movie::Frame> frames;
    assert(movie::Read(input, frames));
    assert(frames.size() == 2 && frames[0].ports == 3 && frames[1].ports == 1);
    assert(frames[1].timestampUs == 16667 && frames[0].marks.at(0) == 12000);
    assert(frames[0].pads[0].size() == 2);
    assert(frames[0].pads[0][0] == keyboard && frames[0].pads[0][1] == controller);
    assert(frames[0].mouseActive[0] && !frames[0].mouseActive[1]);
    assert(frames[0].deltas.at(0) == motion);
    assert((frames[0].wheel.at(0) == movie::WheelSample{-1, 9}));

    for (const auto* invalid : {
        "XBER_INPUT 1\nframe 0 1\n",
        "XBER_INPUT 2\n",
        "XBER_INPUT 2\nframe 2 0 1\n",
        "XBER_INPUT 2\nframe 0 2 1\nframe 1 1 1\n",
        "XBER_INPUT 2\nframe 0 0 16\n",
        "XBER_INPUT 2\nframe 0 0 1\npad 0 1\n",
        "XBER_INPUT 2\nframe 0 0 1\nmouse 2\n",
        "XBER_INPUT 2\nframe 0 0 1\ndelta 1 nan 0\n",
        "XBER_INPUT 2\nframe 0 0 1\nwheel 2 0\n",
        "XBER_INPUT 2\nframe 0 0 1\nmark 1 extra\n",
    }) {
        std::istringstream bad(invalid);
        assert(!movie::Read(bad, frames));
        assert(frames.size() == 2);
    }

    {
        std::ofstream fixture(argv[1]);
        fixture << text.str();
        assert(fixture);
    }
    assert(setenv("XBE_INPUT_RECORD", argv[1], 1) == 0);
    assert(setenv("XBE_INPUT_REPLAY", argv[1], 1) == 0);
    assert(!movie::Init(1));
    assert(unsetenv("XBE_INPUT_RECORD") == 0);
    assert(movie::Init(1) && movie::IsReplaying());
    std::filesystem::remove(argv[1]);
    assert(movie::ReplayConnected(1));
    assert(movie::ReplayPad(0) == keyboard);
    assert(movie::ReplayDesktopState().menuShift);
    assert(movie::TakeReplayMenuEscape() && !movie::TakeReplayMenuEscape());
    assert(movie::ReplayPad(0) == controller);
    const auto extra = movie::ReplayPad(0);
    assert(extra.pad.connected && extra.pad == (input::Pad{true}));
    assert(movie::ReplayMouseActive() && !movie::ReplayMouseActive());
    assert(movie::ReplayMouseDelta() == motion && !movie::ReplayMouseDelta().active);
    assert((movie::ReplayWheel() == movie::WheelSample{-1, 9}));
    movie::AdvanceFrame(0);
    assert(!movie::ReplayConnected(1));
    movie::AdvanceFrame(0);
    assert(movie::ReplayPad(0).pad == (input::Pad{true}));
}

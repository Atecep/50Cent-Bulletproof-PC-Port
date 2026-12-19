#pragma once

#include "core/input.h"

#include <array>
#include <cstddef>
#include <iosfwd>
#include <vector>

namespace input::movie {

struct DesktopState {
    bool gameplay = false;
    bool keyboardPrompts = true;
    bool menuShift = false;
    bool menuEscape = false;
    bool operator==(const DesktopState&) const = default;
};

struct PadSample {
    Pad pad;
    ControllerCancel cancel = ControllerCancel::Released;
    DesktopState desktop;
    bool operator==(const PadSample&) const = default;
};

struct MouseDelta {
    bool active = false;
    float x = 0, y = 0;
    bool operator==(const MouseDelta&) const = default;
};

struct WheelSample {
    int direction = 0;
    uint64_t id = 0;
    bool operator==(const WheelSample&) const = default;
};

struct Frame {
    uint64_t timestampUs = 0;
    unsigned ports = 0;
    std::array<std::vector<PadSample>, 4> pads;
    std::vector<bool> mouseActive;
    std::vector<MouseDelta> deltas;
    std::vector<WheelSample> wheel;
    std::vector<uint64_t> marks;
};

bool Read(std::istream& source, std::vector<Frame>& frames);
void WriteFrame(std::ostream& out, std::size_t index, const Frame& frame);
void WritePad(std::ostream& out, int port, const PadSample& sample);
void WriteDelta(std::ostream& out, MouseDelta delta);

bool Init(unsigned ports);  // on the window thread before guest boot
bool IsRecording();
bool IsReplaying();
void AdvanceFrame(unsigned ports); // guest D3DDevice_Swap, before host presentation
void Mark();
bool ReplayConnected(int port);
PadSample ReplayPad(int port);
void RecordPad(int port, const PadSample& sample);
DesktopState ReplayDesktopState();
bool TakeReplayMenuEscape();

bool ReplayMouseActive();
void RecordMouseActive(bool active);
MouseDelta ReplayMouseDelta();
void RecordMouseDelta(MouseDelta delta);
WheelSample ReplayWheel();
void RecordWheel(WheelSample wheel);

}  // namespace input::movie

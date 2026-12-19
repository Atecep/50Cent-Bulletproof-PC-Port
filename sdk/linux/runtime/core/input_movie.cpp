#include "core/input_movie.h"

#include "core/log.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <mutex>
#include <sstream>
#include <string>

namespace input::movie {
namespace {
constexpr char kHeader[] = "XBER_INPUT 2";
using Clock = std::chrono::steady_clock;

enum class Mode { Off, Record, Replay };
Mode mode = Mode::Off; // initialized before the guest starts
std::mutex lock;
std::ofstream recording;
std::vector<Frame> replay;
size_t frameIndex = 0;
std::array<size_t, 4> padIndex{};
size_t mouseIndex = 0, deltaIndex = 0, wheelIndex = 0;
DesktopState desktop;
Clock::time_point start;

uint64_t ElapsedUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
}

void Flush() {
    if (recording.is_open() && !recording.flush()) {
        LOGE("input: write failed at frame %zu; recording stopped", frameIndex);
        recording.close();
    }
}

template<class T> T Next(const std::vector<T>& samples, size_t& index) {
    return index < samples.size() ? samples[index++] : T{};
}
}

bool Read(std::istream& source, std::vector<Frame>& frames) {
    std::vector<Frame> parsed;
    std::string line;
    if (!std::getline(source, line) || (line != kHeader && line != std::string(kHeader) + '\r'))
        return false;
    while (std::getline(source, line)) {
        std::istringstream row(line);
        row.imbue(std::locale::classic());
        std::string type;
        if (!(row >> type)) return false;
        if (type == "frame") {
            size_t index;
            uint64_t timestamp;
            unsigned ports;
            if (!(row >> index >> timestamp >> ports) || index != parsed.size() || ports > 15 ||
                (!parsed.empty() && timestamp < parsed.back().timestampUs)) return false;
            auto& frame = parsed.emplace_back();
            frame.timestampUs = timestamp;
            frame.ports = ports;
        } else {
            if (parsed.empty()) return false;
            auto& frame = parsed.back();
            if (type == "pad") {
                PadSample sample{};
                unsigned port, cancel, buttons;
                if (!(row >> port >> cancel >> sample.desktop.gameplay >> sample.desktop.keyboardPrompts >>
                      sample.desktop.menuShift >> sample.desktop.menuEscape >> sample.pad.connected >> buttons) ||
                    port >= 4 || cancel > unsigned(ControllerCancel::Forwarded) || buttons > UINT16_MAX)
                    return false;
                sample.cancel = static_cast<ControllerCancel>(cancel);
                sample.pad.buttons = uint16_t(buttons);
                for (auto& value : sample.pad.analog) {
                    unsigned n;
                    if (!(row >> n) || n > UINT8_MAX) return false;
                    value = uint8_t(n);
                }
                if (!(row >> sample.pad.lx >> sample.pad.ly >> sample.pad.rx >> sample.pad.ry)) return false;
                frame.pads[port].push_back(sample);
            } else if (type == "mouse") {
                bool active;
                if (!(row >> active)) return false;
                frame.mouseActive.push_back(active);
            } else if (type == "delta") {
                MouseDelta delta;
                if (!(row >> delta.active >> delta.x >> delta.y) || !std::isfinite(delta.x) ||
                    !std::isfinite(delta.y)) return false;
                frame.deltas.push_back(delta);
            } else if (type == "wheel") {
                WheelSample wheel;
                if (!(row >> wheel.direction >> wheel.id) || wheel.direction < -1 || wheel.direction > 1)
                    return false;
                frame.wheel.push_back(wheel);
            } else if (type == "mark") {
                uint64_t timestamp;
                if (!(row >> timestamp) || timestamp < frame.timestampUs) return false;
                frame.marks.push_back(timestamp);
            } else {
                return false;
            }
        }
        row >> std::ws;
        if (!row.eof()) return false;
    }
    if (!source.eof() || source.bad() || parsed.empty()) return false;
    frames = std::move(parsed);
    return true;
}

void WriteFrame(std::ostream& out, size_t index, const Frame& frame) {
    out << "frame " << index << ' ' << frame.timestampUs << ' ' << frame.ports << '\n';
}

void WritePad(std::ostream& out, int port, const PadSample& sample) {
    const auto& d = sample.desktop;
    const auto& p = sample.pad;
    out << "pad " << port << ' ' << unsigned(sample.cancel) << ' ' << d.gameplay << ' '
        << d.keyboardPrompts << ' ' << d.menuShift << ' ' << d.menuEscape << ' ' << p.connected << ' ' << p.buttons;
    for (auto value : p.analog) out << ' ' << unsigned(value);
    out << ' ' << p.lx << ' ' << p.ly << ' ' << p.rx << ' ' << p.ry << '\n';
}

void WriteDelta(std::ostream& out, MouseDelta delta) {
    out << "delta " << delta.active << ' ' << std::setprecision(std::numeric_limits<float>::max_digits10)
        << delta.x << ' ' << delta.y << '\n';
}

bool Init(unsigned ports) {
    const char* record = std::getenv("XBE_INPUT_RECORD");
    const char* play = std::getenv("XBE_INPUT_REPLAY");
    if (record && !*record) record = nullptr;
    if (play && !*play) play = nullptr;
    if (record && play) {
        LOGE("input: set only one of XBE_INPUT_RECORD and XBE_INPUT_REPLAY");
        return false;
    }
    if (play) {
        std::ifstream file{std::filesystem::path(play)};
        if (!Read(file, replay)) {
            LOGE("input: invalid or unreadable XBER_INPUT 2 replay: %s", play);
            return false;
        }
        mode = Mode::Replay;
        LOGR("input: replaying %zu frames from %s", replay.size(), play);
    } else if (record) {
        recording.open(std::filesystem::path(record));
        if (!recording) {
            LOGE("input: cannot open recording: %s", record);
            return false;
        }
        recording.imbue(std::locale::classic());
        recording << kHeader << '\n';
        start = Clock::now();
        Frame first;
        first.ports = ports;
        WriteFrame(recording, 0, first);
        Flush();
        if (!recording) return false;
        mode = Mode::Record;
        LOGR("input: recording to %s (F4 marks the current frame)", record);
    }
    return true;
}

bool IsRecording() { return mode == Mode::Record; }
bool IsReplaying() { return mode == Mode::Replay; }

void AdvanceFrame(unsigned ports) {
    if (mode == Mode::Off) return;
    std::lock_guard guard(lock);
    if (IsReplaying() && frameIndex < replay.size()) {
        for (const auto mark : replay[frameIndex].marks)
            LOGR("input: replay reached mark at frame %zu (recorded at %llu us)",
                 frameIndex, static_cast<unsigned long long>(mark));
    }
    ++frameIndex;
    if (IsRecording()) {
        if (recording.is_open()) {
            Frame frame;
            frame.ports = ports;
            frame.timestampUs = ElapsedUs();
            WriteFrame(recording, frameIndex, frame);
            Flush();
        }
    } else {
        padIndex.fill(0);
        mouseIndex = deltaIndex = wheelIndex = 0;
        desktop.menuEscape = desktop.menuShift = false;
        if (frameIndex == replay.size())
            LOGR("input: replay ended at frame %zu; returning neutral input", frameIndex);
    }
}

void Mark() {
    if (!IsRecording()) return;
    std::lock_guard guard(lock);
    if (!recording.is_open()) return;
    recording << "mark " << ElapsedUs() << '\n';
    Flush();
    if (recording.is_open()) LOGR("input: marked frame %zu", frameIndex);
}

bool ReplayConnected(int port) {
    std::lock_guard guard(lock);
    const auto& current = frameIndex < replay.size() ? replay[frameIndex] : replay.back();
    return (current.ports & (1u << port)) != 0;
}

PadSample ReplayPad(int port) {
    std::lock_guard guard(lock);
    const auto& current = frameIndex < replay.size() ? replay[frameIndex] : replay.back();
    auto& cursor = padIndex[port];
    const auto& samples = current.pads[port];
    if (frameIndex < replay.size() && cursor < samples.size()) {
        const auto sample = samples[cursor++];
        if (port == 0) desktop = sample.desktop;
        return sample;
    }
    PadSample pad;
    pad.pad.connected = (current.ports & (1u << port)) != 0;
    if (port == 0) desktop.menuEscape = desktop.menuShift = false;
    return pad;
}

void RecordPad(int port, const PadSample& sample) {
    std::lock_guard guard(lock);
    if (recording.is_open()) WritePad(recording, port, sample);
}

DesktopState ReplayDesktopState() {
    std::lock_guard guard(lock);
    return desktop;
}

bool TakeReplayMenuEscape() {
    std::lock_guard guard(lock);
    const bool escape = desktop.menuEscape;
    desktop.menuEscape = false;
    return escape;
}

bool ReplayMouseActive() {
    std::lock_guard guard(lock);
    return frameIndex < replay.size() && Next(replay[frameIndex].mouseActive, mouseIndex);
}

void RecordMouseActive(bool active) {
    std::lock_guard guard(lock);
    if (recording.is_open()) recording << "mouse " << active << '\n';
}

MouseDelta ReplayMouseDelta() {
    std::lock_guard guard(lock);
    return frameIndex < replay.size() ? Next(replay[frameIndex].deltas, deltaIndex) : MouseDelta{};
}

void RecordMouseDelta(MouseDelta delta) {
    std::lock_guard guard(lock);
    if (recording.is_open()) WriteDelta(recording, delta);
}

WheelSample ReplayWheel() {
    std::lock_guard guard(lock);
    return frameIndex < replay.size() ? Next(replay[frameIndex].wheel, wheelIndex) : WheelSample{};
}

void RecordWheel(WheelSample wheel) {
    std::lock_guard guard(lock);
    if (recording.is_open()) recording << "wheel " << wheel.direction << ' ' << wheel.id << '\n';
}
}

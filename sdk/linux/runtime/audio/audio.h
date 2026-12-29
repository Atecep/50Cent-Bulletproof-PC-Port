#pragma once
#include <atomic>
#include <cstdint>
#include <functional>

namespace audio {

constexpr uint32_t kRate = 48000;
// the console's speaker bins: front left, front right, centre, sub, back left, back right
constexpr uint32_t kSurroundChannels = 6;

// the platform output pulls interleaved stereo float frames from render (default contract)
void StartOutput(std::function<void(float* out, uint32_t frames)> render);

// optional 6-channel (5.1) output pull: downmixed to stereo/mono via audio::Downmix when not surround
void StartOutput6(std::function<void(float* out6, uint32_t frames)> render6);

// audio output setting, any thread; a change applies at once.
// Default is kOutputStereo to preserve existing Cross output behavior.
constexpr uint32_t kOutputAuto = 0;
constexpr uint32_t kOutputStereo = 1;
constexpr uint32_t kOutputSurround = 2;
constexpr uint32_t kOutputMono = 3;
void SetOutputMode(uint32_t mode);
uint32_t OutputMode();

// true when the effective device supports 5.1 and output mode permits surround
bool IsSurround();
// true when output mode is mono
bool IsMono();
// pause/resume the output device from any thread
void SetPaused(bool paused);
bool IsPaused();

// for diagnostics: queued ms remaining when last block was requested, and starvation count
inline std::atomic<uint32_t> g_queue_ms{0};
inline std::atomic<uint32_t> g_starved{0};

}  // namespace audio

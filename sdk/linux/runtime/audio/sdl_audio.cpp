// mixer output through SDL3 audio (non-Windows counterpart of xaudio2.cpp)
#if !defined(_WIN32) || defined(XBE_VK_TARGET)

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_error.h>

#include <SDL3/SDL_init.h>
#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>


#include "audio/audio.h"
#include "audio/capture.h"
#include "audio/downmix.h"
#include "audio/pull_timing.h"
#include "audio/sub_filter.h"
#include "core/log.h"

namespace audio {
namespace {

// Mirrors xaudio2.cpp's format: 48 kHz interleaved stereo IEEE float, rendered
// in kRate/100-frame (10 ms, 480-frame) chunks. XAudio2 polls BuffersQueued < 3
// before submitting another 10 ms buffer; here SDL's get-callback is the pull,
// and the stream's own buffer already bounds latency, so each callback is
// satisfied in full. R14: a three-chunk cap under-filled any device period
// above 30 ms (a 2048-frame PipeWire/Pulse quantum is 42.7 ms), leaving SDL to
// pad a gap of silence every period; the cap now only bounds a runaway
// request, at 200 ms, above the largest quantum (8192 frames, 170.7 ms).
constexpr uint32_t kFrames = kRate / 100;         // 480 frames = 10 ms
constexpr uint32_t kChannels = 2;
constexpr int kChunkBytes = int(kFrames * kChannels * sizeof(float));  // 3840
constexpr int kMaxChunksPerCallback = 20;

// Host-side proof counters, same meaning as in xaudio2.cpp: what actually
// reached the device, and the mixed output's peak since the last log line.
std::atomic<uint64_t> g_submitted{0}, g_rendered{0};
std::atomic<float> g_peak{0.0f};
std::atomic<bool> g_started{false};
std::atomic<uint32_t> g_output_mode{kOutputStereo};
std::atomic<bool> g_paused{false};
std::atomic<bool> g_surround{false};
std::atomic<bool> g_device_has_surround{false};
std::mutex g_stream_lock;
SDL_AudioStream* g_active_stream = nullptr;

struct Output {
    std::function<void(float*, uint32_t)> render;
    std::function<void(float*, uint32_t)> render6;
    SDL_AudioStream* stream = nullptr;
    SDL_AudioDeviceID device = 0;
    uint32_t stream_channels = kChannels;
    SubFilter sub_filter;
    // SDL_GetTicksNS() of the last get-callback (or of stream open). The
    // watcher reopens the stream when callbacks stall: that is what a
    // removed/lost playback device looks like from here.
    std::atomic<uint64_t> last_pull_ns{0};
    bool muted = false;
    // the watcher retries a failed open every 500 ms; log the failure once per outage, not per retry
    bool open_failed = false;
    // one chunk's scratch: the callback renders into this, never allocates
    float buf[kFrames * kSurroundChannels];
    float six[kFrames * kSurroundChannels];
};

void SDLCALL OnGet(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount) {
    auto* o = static_cast<Output*>(userdata);
    o->last_pull_ns.store(SDL_GetTicksNS(), std::memory_order_relaxed);
    if (g_paused.load(std::memory_order_relaxed)) return;
    if (additional_amount <= 0) return;
    const uint32_t ch = o->stream_channels;
    const int chunk_bytes = int(kFrames * ch * sizeof(float));
    int chunks = (additional_amount + chunk_bytes - 1) / chunk_bytes;
    if (chunks > kMaxChunksPerCallback) chunks = kMaxChunksPerCallback;
    const int queued_bytes = std::max(total_amount - additional_amount, 0);
    g_queue_ms.store(uint32_t(queued_bytes / int(ch * sizeof(float)) * 1000 / kRate), std::memory_order_relaxed);
    if (queued_bytes == 0) g_starved.fetch_add(1, std::memory_order_relaxed);
    if (audio_capture::Enabled()) audio_capture::Get().Pull(additional_amount, chunks * chunk_bytes);
    PullTiming timing{std::chrono::steady_clock::now(),
        uint32_t(queued_bytes / int(ch * sizeof(float))), 0};
    PullScope pull(timing);
    for (int c = 0; c < chunks; c++) {
        if (o->render6) {
            o->render6(o->six, kFrames);
            const bool mono = IsMono();
            if (ch == kSurroundChannels) {
                for (uint32_t i = 0; i < kFrames; i++) {
                    float* dst = o->buf + i * kSurroundChannels;
                    const float* src = o->six + i * kSurroundChannels;
                    for (uint32_t k = 0; k < kSurroundChannels; k++) dst[k] = src[k];
                    dst[3] = CutAtFullScale(o->sub_filter.Run(dst[3]));
                }
            } else {
                for (uint32_t i = 0; i < kFrames; i++) {
                    const FrontPair p = Downmix(o->six + i * kSurroundChannels, mono);
                    o->buf[i * 2] = p.left;
                    o->buf[i * 2 + 1] = p.right;
                }
            }
        } else {
            o->render(o->buf, kFrames);
            if (IsMono()) {
                for (uint32_t i = 0; i < kFrames; i++) {
                    const float m = CutAtFullScale(0.5f * (o->buf[i * 2] + o->buf[i * 2 + 1]));
                    o->buf[i * 2] = o->buf[i * 2 + 1] = m;
                }
            }
        }
        timing.generated_frames += kFrames;
        if (audio_capture::Enabled()) {
            auto& capture = audio_capture::Get();
            if (ch == 2) capture.Write("stereo", o->buf);
            capture.Advance();
        }
        g_rendered.fetch_add(1, std::memory_order_relaxed);
        float peak = 0.0f;
        for (uint32_t i = 0; i < kFrames * ch; i++) peak = std::max(peak, std::fabs(o->buf[i]));
        float prev = g_peak.load(std::memory_order_relaxed);
        while (peak > prev && !g_peak.compare_exchange_weak(prev, peak, std::memory_order_relaxed)) {
        }
        if (!SDL_PutAudioStreamData(stream, o->buf, chunk_bytes)) {
            LOGE("audio: SDL_PutAudioStreamData failed: %s", SDL_GetError());
            return;
        }
        uint64_t sub = g_submitted.fetch_add(1, std::memory_order_relaxed) + 1;
        if (sub % 500 == 0) {
            float pk = g_peak.exchange(0.0f, std::memory_order_relaxed);
            // no SDL_GetAudioStreamQueued here: the stream lock is already
            // held in this callback, so asking would re-enter it
            LOGI("audio: sdl submitted=%llu rendered=%llu requested=%d ch=%u peak=%.4f", (unsigned long long)sub,
                 (unsigned long long)g_rendered.load(std::memory_order_relaxed), additional_amount, ch, pk);
        }
    }
}

bool DeviceSupportsSurround() {
    SDL_AudioSpec dev{};
    int sample_frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, &sample_frames)) return false;
    return dev.channels >= int(kSurroundChannels);
}

bool OpenStream(Output* o) {
    const bool dev_surround = DeviceSupportsSurround();
    g_device_has_surround.store(dev_surround, std::memory_order_relaxed);
    const uint32_t mode = g_output_mode.load(std::memory_order_relaxed);
    const bool want_surround = o->render6 && dev_surround && (mode == kOutputSurround || mode == kOutputAuto);
    const uint32_t ch = want_surround ? kSurroundChannels : kChannels;

    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_F32;
    spec.channels = int(ch);
    spec.freq = int(kRate);
    // SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK: SDL migrates this logical device
    // when the system default changes; the watcher below handles the cases
    // migration cannot (device removed with nowhere to go, stalled device).
    SDL_AudioStream* stream =
        SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, OnGet, o);
    if (!stream) {
        if (!o->open_failed) LOGE("audio: SDL_OpenAudioDeviceStream failed: %s (retrying quietly)", SDL_GetError());
        o->open_failed = true;
        return false;
    }
    o->stream = stream;
    o->device = SDL_GetAudioStreamDevice(stream);
    o->stream_channels = ch;
    g_surround.store(want_surround, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_stream_lock);
        g_active_stream = stream;
    }
    // XBE_MUTE silences the output for automated runs on the owner's desktop.
    // It turns the stream gain down and nothing else: the mixer still renders
    // every voice, so the guest's sound state and timing are exactly what
    // they are in a normal run. Unset, the game is audible - that is the
    // shipping behaviour and this must never default on.
    if (o->muted && !SDL_SetAudioStreamGain(stream, 0.0f))
        LOGW("audio: SDL_SetAudioStreamGain(0) failed: %s", SDL_GetError());
    o->last_pull_ns.store(SDL_GetTicksNS(), std::memory_order_relaxed);
    if (!g_paused.load(std::memory_order_relaxed) && !SDL_ResumeAudioStreamDevice(stream)) {
        if (!o->open_failed) LOGE("audio: SDL_ResumeAudioStreamDevice failed: %s (retrying quietly)", SDL_GetError());
        o->open_failed = true;
        {
            std::lock_guard<std::mutex> lock(g_stream_lock);
            g_active_stream = nullptr;
        }
        SDL_DestroyAudioStream(stream);
        o->stream = nullptr;
        o->device = 0;
        g_surround.store(false, std::memory_order_relaxed);
        return false;
    }
    o->open_failed = false;
    const char* name = o->device ? SDL_GetAudioDeviceName(o->device) : nullptr;
    LOGI("audio: sdl stream ok, device '%s' %u Hz %u ch F32 (dev_5.1=%d mode=%u)",
         name ? name : "default", kRate, ch, int(dev_surround), mode);
    if (o->muted) LOGI("audio: XBE_MUTE, output silenced");
    return true;
}

void CloseStream(Output* o) {
    if (!o->stream) return;
    {
        std::lock_guard<std::mutex> lock(g_stream_lock);
        g_active_stream = nullptr;
    }
    // Detach the callback first: SDL_SetAudioStreamGetCallback takes the
    // stream lock, so an in-flight OnGet finishes before we destroy, and no
    // new one starts. (Destroying a stream from inside its own callback is
    // forbidden; this runs on the watcher thread, never the callback.)
    SDL_SetAudioStreamGetCallback(o->stream, nullptr, nullptr);
    SDL_PauseAudioStreamDevice(o->stream);
    SDL_DestroyAudioStream(o->stream);
    o->stream = nullptr;
    o->device = 0;
    g_surround.store(false, std::memory_order_relaxed);
}

// Detached for the process lifetime, like the XAudio2 thread: owns the
// stream, retries a failed open (a machine may gain a device later), and
// reopens on device loss. SDL_EVENT_AUDIO_DEVICE_REMOVED is owned by the
// app layer's event pump, so nothing is pulled from the event queue here;
// instead a dead stream is recognised by its pull stopping (below). A
// default-playback stream is migrated by SDL itself when the system
// default changes, so the stall path only fires when there is nowhere
// for it to migrate to.
[[noreturn]] void Watch(Output* o) {
    bool audio_init = false;
    bool init_logged = false;
    for (;;) {
        if (!audio_init) {
            // Refcounted: safe alongside the app layer's own SDL init.
            if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
                audio_init = true;
            } else {
                if (!init_logged) {
                    LOGE("audio: SDL_InitSubSystem(SDL_INIT_AUDIO) failed: %s", SDL_GetError());
                    init_logged = true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
        }
        if (!o->stream && !OpenStream(o)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        // A removed device that SDL could not migrate away from, or a wedged
        // driver, stops pulling: no get-callback for a second while the
        // stream is supposed to be playing means the stream is dead.
        bool reopen = false;
        if (o->stream) {
            const uint32_t mode = g_output_mode.load(std::memory_order_relaxed);
            const bool want_surround = o->render6 && g_device_has_surround.load(std::memory_order_relaxed) &&
                                       (mode == kOutputSurround || mode == kOutputAuto);
            if ((want_surround ? kSurroundChannels : kChannels) != o->stream_channels) {
                reopen = true;
            } else if (!g_paused.load(std::memory_order_relaxed)) {
                uint64_t last = o->last_pull_ns.load(std::memory_order_relaxed);
                if (last && SDL_GetTicksNS() - last > 1'000'000'000ull) {
                    LOGW("audio: no pull from SDL for 1s, reopening stream");
                    reopen = true;
                }
            } else {
                o->last_pull_ns.store(SDL_GetTicksNS(), std::memory_order_relaxed);
            }
        }
        if (reopen) {
            CloseStream(o);
            OpenStream(o);  // failure is retried at the top of the loop
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

}  // namespace

void StartOutput(std::function<void(float*, uint32_t)> render) {
    // dsound guards its own start, but a second stream/callback pair would
    // double-pull the one mixer; keep exactly one output per process.
    if (g_started.exchange(true, std::memory_order_acq_rel)) return;
    auto* o = new Output();  // process-lifetime, owned by the watcher thread
    o->render = std::move(render);
    if (const char* m = std::getenv("XBE_MUTE"); m && m[0] && std::strcmp(m, "0") != 0) o->muted = true;
    std::thread(Watch, o).detach();
}

void StartOutput6(std::function<void(float*, uint32_t)> render6) {
    if (g_started.exchange(true, std::memory_order_acq_rel)) return;
    auto* o = new Output();
    o->render6 = std::move(render6);
    if (const char* m = std::getenv("XBE_MUTE"); m && m[0] && std::strcmp(m, "0") != 0) o->muted = true;
    std::thread(Watch, o).detach();
}

void SetOutputMode(uint32_t mode) {
    if (mode > kOutputMono) return;
    g_output_mode.store(mode, std::memory_order_relaxed);
}

uint32_t OutputMode() { return g_output_mode.load(std::memory_order_relaxed); }
bool IsSurround() { return g_surround.load(std::memory_order_relaxed); }
bool IsMono() { return g_output_mode.load(std::memory_order_relaxed) == kOutputMono; }
bool IsPaused() { return g_paused.load(std::memory_order_relaxed); }

void SetPaused(bool paused) {
    g_paused.store(paused, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_stream_lock);
    if (!g_active_stream) return;
    if (paused) SDL_PauseAudioStreamDevice(g_active_stream);
    else SDL_ResumeAudioStreamDevice(g_active_stream);
}

}  // namespace audio

#endif  // !defined(_WIN32) || defined(XBE_VK_TARGET)

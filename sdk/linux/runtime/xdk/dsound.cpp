#include "audio/dsound_spatial.h"
#include "audio/dsound_voice.h"
// DirectSound (XDK 5849) on a host software mixer. Buffers and streams are read from guest memory as they play.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <numbers>
#include <deque>
#include <map>
#include <optional>
#include <vector>

#include "audio/audio.h"
#include "audio/apu_clock.h"
#include "audio/capture.h"
#include "audio/downmix.h"
#include "audio/pull_timing.h"
#include "core/video_trace.h"
#include "xbe/xbe.h"
#include "xdk/dsp_image.h"
#include "xdk/hle.h"
#include "xdk/hrtf.h"
#include "xdk/layout.h"
#include "xdk/resampler.h"
#include "xdk/voice_envelope.h"
#include "xdk/voice_filter.h"
#include "xdk/voice_lfo.h"

using namespace kernel;

namespace kernel {
extern const xbe::Image* g_image;
}
namespace dispatch {
X86Func* Find(uint32_t guest);
}

// configs written before the SDK knew the name
#ifndef SYM_IDirectSound_SynchPlayback
#define SYM_IDirectSound_SynchPlayback FFFFFF00
#define HAS_IDirectSound_SynchPlayback 0
#endif
#ifndef SYM_IDirectSound_DownloadEffectsImage
#define SYM_IDirectSound_DownloadEffectsImage FFFFFF01
#define HAS_IDirectSound_DownloadEffectsImage 0
#endif
#ifndef SYM_IDirectSound_GetEffectData
#define SYM_IDirectSound_GetEffectData FFFFFF02
#define HAS_IDirectSound_GetEffectData 0
#endif
#ifndef SYM_IDirectSound_CommitEffectData
#define SYM_IDirectSound_CommitEffectData FFFFFF03
#define HAS_IDirectSound_CommitEffectData 0
#endif
#ifndef SYM_IDirectSound_GetOutputLevels
#define SYM_IDirectSound_GetOutputLevels FFFFFF04
#define HAS_IDirectSound_GetOutputLevels 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetPlayRegion
#define SYM_IDirectSoundBuffer_SetPlayRegion FFFFFF05
#define HAS_IDirectSoundBuffer_SetPlayRegion 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetAllParameters
#define SYM_IDirectSoundBuffer_SetAllParameters FFFFFF06
#define HAS_IDirectSoundBuffer_SetAllParameters 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetFormat
#define SYM_IDirectSoundBuffer_SetFormat FFFFFF07
#define HAS_IDirectSoundBuffer_SetFormat 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetOutputBuffer
#define SYM_IDirectSoundBuffer_SetOutputBuffer FFFFFF08
#define HAS_IDirectSoundBuffer_SetOutputBuffer 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetRolloffCurve
#define SYM_IDirectSoundBuffer_SetRolloffCurve FFFFFF09
#define HAS_IDirectSoundBuffer_SetRolloffCurve 0
#endif
#ifndef SYM_IDirectSoundBuffer_StopEx
#define SYM_IDirectSoundBuffer_StopEx FFFFFF0A
#define HAS_IDirectSoundBuffer_StopEx 0
#endif
#ifndef SYM_DirectSoundUseLightHRTF
#define SYM_DirectSoundUseLightHRTF FFFFFF0B
#define HAS_DirectSoundUseLightHRTF 0
#endif
#ifndef SYM_IDirectSoundStream_SetEG
#define SYM_IDirectSoundStream_SetEG FFFFFF0C
#define HAS_IDirectSoundStream_SetEG 0
#endif

#ifndef SYM_IDirectSoundBuffer_PlayEx
#define SYM_IDirectSoundBuffer_PlayEx FFFFFF0D
#define HAS_IDirectSoundBuffer_PlayEx 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetEG
#define SYM_IDirectSoundBuffer_SetEG FFFFFF0E
#define HAS_IDirectSoundBuffer_SetEG 0
#endif
#ifndef SYM_IDirectSound_GetCaps
#define SYM_IDirectSound_GetCaps FFFFFF0F
#define HAS_IDirectSound_GetCaps 0
#endif
#ifndef SYM_DirectSoundGetSampleTime
#define SYM_DirectSoundGetSampleTime FFFFFF10
#define HAS_DirectSoundGetSampleTime 0
#endif
#ifndef SYM_XAudioSetEffectData
#define SYM_XAudioSetEffectData FFFFFF11
#define HAS_XAudioSetEffectData 0
#endif
#ifndef SYM_XGetAudioFlags
#define SYM_XGetAudioFlags FFFFFF12
#define HAS_XGetAudioFlags 0
#endif
#ifndef SYM_IDirectSoundBuffer_Set3DVoiceData
#define SYM_IDirectSoundBuffer_Set3DVoiceData FFFFFF13
#define HAS_IDirectSoundBuffer_Set3DVoiceData 0
#endif
#ifndef SYM_IDirectSoundBuffer_Use3DVoiceData
#define SYM_IDirectSoundBuffer_Use3DVoiceData FFFFFF14
#define HAS_IDirectSoundBuffer_Use3DVoiceData 0
#endif
#ifndef SYM_CDirectSoundStream_Set3DVoiceData
#define SYM_CDirectSoundStream_Set3DVoiceData FFFFFF15
#define HAS_CDirectSoundStream_Set3DVoiceData 0
#endif
#ifndef SYM_CDirectSoundStream_Use3DVoiceData
#define SYM_CDirectSoundStream_Use3DVoiceData FFFFFF16
#define HAS_CDirectSoundStream_Use3DVoiceData 0
#endif
#ifndef SYM_CDirectSoundStream_PauseEx
#define SYM_CDirectSoundStream_PauseEx FFFFFF17
#define HAS_CDirectSoundStream_PauseEx 0
#endif
namespace {

constexpr uint32_t kStreamVtable = SYM(DSound_StreamVtable);  // CDirectSoundStream XMediaObject vtable
constexpr uint32_t kStreamVtable2 = SYM(DSound_StreamVtable2);
constexpr uint32_t kPacketPending = 0x8000000A, kFlushed = 0x80004004;  // E_PENDING, E_ABORT
constexpr uint32_t kInvalidCall = 0x88780032u;                          // DSERR_INVALIDCALL
constexpr uint32_t kFail = 0x80004005u;                                 // E_FAIL
constexpr uint32_t kEarsFlags = 0x200010u;   // DSBCAPS_CTRL3D | XACT listener-placed flag
constexpr uint32_t kMuteMaxFlag = 0x20000u;  // DSBCAPS_MUTE3DATMAXDISTANCE
constexpr uint32_t kFrame = 32;              // internal mixer block size (console voice processor step)

struct Packet {
    uint32_t data, size, completed_ptr, status_ptr, context;
    uint32_t used = 0;
};

namespace spatial = dsound::spatial;

dsound::HrtfTables g_hrtf;

// One history per mix-in. The DSP consumes a pair of ear signals from the
// sum of the inputs, including the end of the previous mixer pull.
struct EarBus {
    static constexpr unsigned reach = dsound::EarFilter::kReach;
    std::vector<float> samples;
    unsigned tail = 0;

    void Begin(uint32_t frames) {
        if (!samples.empty()) {
            std::memmove(samples.data(), samples.data() + samples.size() - reach, reach * sizeof(float));
        }
        samples.resize(reach + frames);
        std::fill(samples.begin() + reach, samples.end(), 0.f);
    }
};

struct Voice {
    uint32_t obj = 0;
    bool stream = false;
    bool guest_stream = false;  // mixer owns one reference to the original XDK object
    int refs = 1;
    // format
    uint16_t tag = 1, channels = 1, bits = 16, align = 2;
    uint32_t rate = 48000;
    // buffer
    // play region in bytes from data, loop region in bytes from the play region
    uint32_t data = 0, bytes = 0, loop_start = 0, loop_len = 0, play_start = 0, play_len = 0;
    uint32_t owned = 0;  // memory the library made for the buffer
    struct Notification { uint32_t offset; ObjectRef event; };
    std::vector<Notification> notifications;
    bool playing = false, looping = false, paused = false;
    bool sync = false;  // held until IDirectSound_SynchPlayback
    bool active = false, ending = false;  // stream: took a packet since it went quiet, quiet again once they run out
    double pos = 0;  // frames (mixer position)
    double last_render_pos = 0;  // frames at last audio render/anchor
    std::chrono::steady_clock::time_point last_render_time{};
    double clock_origin = 0, rendered_since_start = 0, last_render_span = 0;
    uint32_t last_render_rate = 48000;
    uint32_t freq = 0;
    int32_t pitch = 0;      // 1/4096 octaves from 48 kHz
    bool has_pitch = false;
    // stream
    uint32_t max_packets = 1, callback = 0, context = 0;
    bool envelope2 = false;  // stop consuming at release completion until the caller flushes
    bool faded = false;      // stream packets ran out mid-fade; next packet restarts it anew
    std::deque<Packet> packets;
    // levels
    int32_t volume_mb = 0, headroom_mb = 0;
    float volume = 1, headroom = 1;
    uint8_t nbins = 0, bin[8] = {};
    int32_t bin_mb[32] = {};  // by mix bin
    spatial::Settings<spatial::Source> spatial_state;
    uint32_t output = 0;  // submix buffer, if any
    spatial::VoiceMode mode;
    bool ears = false;
    bool mute_past_max = false;
    uint32_t voice_data[14] = {};  // DS3DVOICEDATA, same masked dwords as the guest
    const uint8_t* ear_pair = nullptr;  // rows owned by the loaded XBE
    bool swap_ears = false;
    bool stored_2d = false;
    bool has_front_rear = false;
    EarBus bus;
    // envelope generators: [0] = DSEG_MULTI (pitch/filter), [1] = DSEG_AMPLITUDE (volume/release)
    struct Envelope {
        enum Phase : uint8_t { Off = 0, Delay, Attack, Hold, Decay, Sustain, Release, Done };
        bool active = false;
        uint32_t mode = 0;       // 0 = disabled, 1..6 = DSEG_MODE_*
        uint32_t delay = 0;      // MCPX ticks (512 samples @ 48 kHz each)
        uint32_t attack = 0;
        uint32_t hold = 0;
        uint32_t decay = 0;
        uint32_t release = 0;
        float sustain = 1.0f;
        int8_t pitch_scale = 0;
        int8_t filter_cutoff = 0;
        Phase phase = Off;
        double phase_samples = 0.0;
        float level = 1.0f;
        float release_start = 1.0f;
    } eg[2];
    // DLS2 2-pole Chamberlin SVF filter + Equalizer + I3DL2 one-pole occlusion
    struct Filter {
        bool active = false;
        int16_t fc = 0;      // 4.12 fixed-point log2(2*sin(pi*f/48000))
        float q = 0.707f;    // damping 1/Q
        float low[2] = {};
        float band[2] = {};
    } filter;
    bool equalized = false;
    dsound::Equalizer eq[2];
    uint32_t ear_filter[2] = {};  // [0]=direct, [1]=room one-pole HF coeff
    dsound::OnePole one_pole[2];
    dsound::Lfo lfo[2];
    // dual ADPCM block cache (avoids thrashing across packet/loop boundaries)
    int64_t block[2] = {-1, -1};
    int16_t decoded[2][65 * 8];
    uint8_t last_block = 0;
};

inline void InvalidateAdpcm(Voice& v) {
    v.block[0] = v.block[1] = -1;
}

inline int32_t FrequencyToPitch(uint32_t frequency) {
    if (!frequency) return 0;
    return std::clamp(int32_t(std::lrint(4096.0 * std::log2(double(frequency) / double(audio::kRate)))), -0x7FFF, 0x1FFF);
}

struct Done {
    uint32_t voice, callback, context, packet_context, status;
};

std::recursive_mutex g_lock;
std::map<uint32_t, Voice> g_voices;
spatial::Settings<spatial::Listener> g_listener;
int32_t g_bin_headroom[32] = {};  // mix bin headroom in bits (0..7)
struct EffectSegment {
    uint32_t addr = 0;
    uint32_t size = 0;
};
std::vector<EffectSegment> g_effect_states;

uint32_t EffectState(uint32_t effect, uint32_t offset, uint32_t size) {
    if (effect >= g_effect_states.size()) return 0;
    const auto& s = g_effect_states[effect];
    if (!s.addr || offset > s.size || size > s.size - offset) return 0;
    return s.addr;
}

uint32_t SpeakerSetting() {
    constexpr uint32_t kStereo = 0;
    constexpr uint32_t kMono = 1;
    constexpr uint32_t kSurroundAc3 = 0x2u | 0x10000u;
    if (audio::IsSurround()) return kSurroundAc3;
    if (audio::IsMono()) return kMono;
    return kStereo;
}
// Completed packets' callbacks, run as the XDK runs them: in DirectSoundDoWork on the title's thread, so they never
// overlap the title's own stream code. A stream flushed or released runs its own at once, before it is gone.
std::deque<Done> g_done;
std::condition_variable_any g_done_cv;
thread_local std::vector<Done> t_flushed;  // run by the STREAM call that flushed them, once g_lock is let go
std::atomic<int64_t> g_pumped{0};          // the last DirectSoundDoWork, steady ms
bool g_started = false;
uint32_t g_ds = 0;
// Device initialization constructs private mix buffers without going through NewBuffer.
thread_local unsigned device_init_depth = 0;
struct DeviceInitScope {
    DeviceInitScope() { ++device_init_depth; }
    ~DeviceInitScope() { --device_init_depth; }
};
// Host-side audio proof counters (see docs/audio.md): what the guest asked for,
// what it queued, and what the mixer consumed.
uint64_t g_stat_buffers = 0, g_stat_streams = 0, g_stat_process = 0, g_stat_process_bytes = 0, g_stat_completed = 0,
         g_stat_getstatus = 0, g_stat_plays = 0, g_stat_renders = 0, g_stat_setdata = 0;
float g_stat_peak = 0.0f;


float Db(int32_t hundredths) { return hundredths <= -10000 ? 0.0f : std::pow(10.0f, hundredths / 2000.0f); }

uint32_t FramesOf(const Voice& v, uint32_t bytes) {
    if (v.tag == 0x69) return bytes / (36u * v.channels) * 64;  // WAVE_FORMAT_XBOX_ADPCM
    return bytes / std::max<uint32_t>(v.align, 1);
}
uint32_t BytesOf(const Voice& v, uint32_t frames) {
    if (v.tag == 0x69) return frames / 64 * 36 * v.channels;
    return frames * v.align;
}

const int kIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
const int kStep[89] = {7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
                       31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
                       130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
                       544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
                       2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
                       9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

// one 36 byte per channel IMA block, the voice plays 64 of its 65 frames
void DecodeBlock(const uint8_t* b, int ch, int16_t* out) {
    for (int c = 0; c < ch; c++) {
        int pred = int16_t(b[c * 4] | b[c * 4 + 1] << 8), idx = std::min<int>(b[c * 4 + 2], 88);
        out[c] = int16_t(pred);
        const uint8_t* d = b + ch * 4;
        for (int k = 0; k < 8; k++)
            for (int j = 0; j < 8; j++) {
                int n = (d[(k * ch + c) * 4 + j / 2] >> ((j & 1) * 4)) & 15;
                int step = kStep[idx], diff = step >> 3;
                if (n & 1) diff += step >> 2;
                if (n & 2) diff += step >> 1;
                if (n & 4) diff += step;
                pred = std::clamp(n & 8 ? pred - diff : pred + diff, -32768, 32767);
                idx = std::clamp(idx + kIndex[n], 0, 88);
                out[(1 + k * 8 + j) * ch + c] = int16_t(pred);
            }
    }
}

// sample of channel c at frame f of memory starting at data
float Sample(Voice& v, uint32_t data, uint32_t f, int c) {
    if (!data) return 0.0f;
    c = std::min<int>(c, v.channels - 1);
    const uint8_t* p = static_cast<const uint8_t*>(HostPtr(data));
    if (v.tag == 0x69) {
        int64_t at = int64_t(data) + int64_t(f / 64) * 36 * v.channels;
        int slot = -1;
        if (at == v.block[0]) slot = 0;
        else if (at == v.block[1]) slot = 1;
        else {
            slot = int(v.last_block ^ 1);
            DecodeBlock(static_cast<const uint8_t*>(HostPtr(uint32_t(at))), std::min<int>(v.channels, 8), v.decoded[slot]);
            v.block[slot] = at;
        }
        v.last_block = uint8_t(slot);
        return v.decoded[slot][(f % 64) * v.channels + c] / 32768.0f;
    }
    if (v.bits == 8) return (p[f * v.align + c] - 128) / 128.0f;
    int16_t s;
    std::memcpy(&s, p + f * v.align + c * 2, 2);
    return s / 32768.0f;
}

void Complete(Voice& v, Packet& pk, uint32_t status) {
    g_stat_completed++;
    if (pk.completed_ptr) W32(pk.completed_ptr, status == 0 ? pk.size : pk.used);
    if (pk.status_ptr) W32(pk.status_ptr, status);
    if (v.callback) {
        g_done.push_back({v.obj, v.callback, v.context, pk.context, status});
        g_done_cv.notify_one();
    } else if (pk.context) {
        if (ObjectRef e = FromHandle(pk.context)) SetEvent(*e);
    }
}

// effective slot attenuation in millibels (matches console register summing)
int32_t SlotVolumeMb(const Voice& v, const Voice& route, uint32_t b) {
    return route.bin_mb[b] + v.volume_mb - v.headroom_mb + (&route != &v ? route.volume_mb : 0);
}

// gain of voice channel c on host left and right. A hardware voice holds two channels and owns a run of slots,
// which alternate left and right.
float Levels(const Voice& v, float g[2][2]) {
    static const uint8_t kFront[2] = {0, 1};
    const Voice* route = &v;
    if (auto it = g_voices.find(v.output); v.output && it != g_voices.end() && &it->second != &v)
        route = &it->second;
    const uint8_t* bin = route->nbins ? route->bin : kFront;
    uint32_t n = route->nbins ? route->nbins : 2, voices = (std::max<uint32_t>(v.channels, 1) - 1) / 2 + 1;
    uint32_t per = std::max<uint32_t>(n / voices, 2), step = v.channels == 1 ? 1 : 2;
    bool speakers = false;
    for (uint32_t s = 0; s < n; s++) speakers |= bin[s] < 10 && bin[s] != 3;
    for (uint32_t c = 0; c < 2; c++) {
        g[c][0] = g[c][1] = 0;
        for (uint32_t s = c; c < v.channels && s < per && s < n; s += step) {
            uint32_t b = bin[s];
            if (speakers && (b == 3 || b > 9)) continue;  // sub and effect sends
            int32_t mb = SlotVolumeMb(v, *route, b);
            if (v.mode.use_data && !v.stored_2d) {
                mb += int32_t(v.voice_data[1]) + int32_t(v.voice_data[2]);
                if (b == 2) mb += int32_t(v.voice_data[6]);
                else if (b == 6 || b == 7) mb += int32_t(v.voice_data[5]);
            }
            float x = std::ldexp(Db(mb) * (b == 2 ? 0.707f : 1.0f), -g_bin_headroom[b]);
            if (v.mode.use_data && (b == 8 || b == 9)) x = 0;  // back crosstalk pair is silent on stereo
            // even bins are left, odd right, 2 is the centre
            if (!speakers || b == 2 || !(b & 1)) g[c][0] = std::max(g[c][0], x);
            if (!speakers || b == 2 || (b & 1)) g[c][1] = std::max(g[c][1], x);
        }
    }
    // A non-spatial voice can feed a 3D mix-in buffer. Apply that stage
    // to each input before summing, even when the mix-in has no PCM itself.
    float pitch = 1;
    auto apply = [&](const Voice& stage) {
        if (!stage.mode.UsesSpatialMix()) return;
        const auto& src = stage.spatial_state.current;
        if (stage.mute_past_max && src.mode != 2) {
            const auto d = (src.mode == 1 ? src.position : src.position - g_listener.current.position).Length();
            if (d > src.maximum) {
                for (int c = 0; c < 2; ++c) g[c][0] = g[c][1] = 0;
                return;
            }
        }
        const auto mix = spatial::Calculate(g_listener.current, src);
        for (int c = 0; c < 2; ++c) {
            g[c][0] *= mix.left;
            g[c][1] *= mix.right;
        }
        pitch *= mix.pitch;
    };
    apply(v);
    if (route != &v) apply(*route);
    return pitch;
}

// a stream goes quiet: the synch hold ends, a started one loses its pause as well
void Deactivate(Voice& v) {
    v.sync = false;
    if (v.active) v.active = v.paused = v.ending = false;
}

void CompletePlayedPackets(Voice& v) {
    while (!v.packets.empty()) {
        const uint32_t frames = FramesOf(v, v.packets.front().size);
        if (v.pos < frames) break;
        Packet pk = v.packets.front();
        v.packets.pop_front();
        v.pos -= frames;
        Complete(v, pk, 0);
    }
}

void FinishStreamEnvelope(Voice& v) {
    // A packet ending exactly at the release boundary is a normal completion.
    CompletePlayedPackets(v);
    if (v.envelope2) {
        // XACT polls ENVELOPECOMPLETE before issuing the final synchronous Flush.
        // Leave the unplayed packets and cursor intact for that call.
        Deactivate(v);
        return;
    }
    // Cancel the unplayed remainder via the usual mixer completion queue.
    if (!v.packets.empty()) v.packets.front().used = BytesOf(v, uint32_t(v.pos));
    for (auto& pk : v.packets) Complete(v, pk, kFlushed);
    v.packets.clear();
    v.pos = 0;
    InvalidateAdpcm(v);
    Deactivate(v);
}

double GetCurrentExtrapolatedPos(const Voice& v, std::chrono::steady_clock::time_point now) {
    if (v.stream || !v.playing || v.paused || v.sync) {
        return v.pos;
    }
    if (v.last_render_time.time_since_epoch().count() == 0) {
        return v.pos;
    }
    auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - v.last_render_time).count();
    // Only interpolate through PCM already read into submitted float chunks.
    // Advancing beyond that boundary authorizes the guest to overwrite unread
    // bytes of its circular buffer (confirmed with Sofdec PCM captures).
    double delta = std::min(v.last_render_span,
        double(std::max<int64_t>(elapsed_ns,0)) * v.last_render_rate / 1e9);
    double pos = v.last_render_pos + delta;

    uint32_t start = v.looping ? FramesOf(v, v.loop_start) : 0;
    uint32_t end = FramesOf(v, v.looping ? v.loop_start + v.loop_len : v.play_len);
    if (end <= start) return 0.0;

    if (v.looping) {
        if (pos >= end) {
            uint32_t loop_size = end - start;
            if (loop_size > 0) {
                pos = start + std::fmod(pos - start, double(loop_size));
            } else {
                pos = start;
            }
        }
    } else {
        if (pos >= end) {
            pos = double(end);
        }
    }
    return pos;
}

void ResetPlaybackClock(Voice& v, std::chrono::steady_clock::time_point now) {
    v.clock_origin = v.last_render_pos = v.pos;
    v.rendered_since_start = v.last_render_span = 0;
    v.last_render_rate = v.freq ? v.freq : v.rate;
    v.last_render_time = now;
}

Voice::Envelope::Phase InitialEnvelopePhase(uint32_t mode) {
    switch (mode) {
    case 1: return Voice::Envelope::Delay;
    case 2: return Voice::Envelope::Attack;
    case 3: return Voice::Envelope::Hold;
    case 4: return Voice::Envelope::Decay;
    case 5: return Voice::Envelope::Release;
    case 6: return Voice::Envelope::Sustain;
    default: return Voice::Envelope::Off;
    }
}

void StartEnvelopePhase(Voice::Envelope& eg, Voice::Envelope::Phase phase) {
    eg.phase = phase;
    eg.phase_samples = 0.0;
    switch (phase) {
    case Voice::Envelope::Delay:
    case Voice::Envelope::Attack:
        eg.level = 0.0f;
        break;
    case Voice::Envelope::Hold:
    case Voice::Envelope::Decay:
        eg.level = 1.0f;
        break;
    case Voice::Envelope::Sustain:
        eg.level = eg.sustain;
        break;
    case Voice::Envelope::Release:
        eg.release_start = eg.level;
        break;
    case Voice::Envelope::Done:
    case Voice::Envelope::Off:
        eg.level = phase == Voice::Envelope::Off ? 1.0f : 0.0f;
        break;
    }
}

void ResetEnvelopeForPlay(Voice& v) {
    for (auto& e : v.eg) {
        if (e.active) StartEnvelopePhase(e, InitialEnvelopePhase(e.mode));
    }
    for (auto& l : v.lfo) l.Start();
    v.filter.low[0] = v.filter.low[1] = 0.0f;
    v.filter.band[0] = v.filter.band[1] = 0.0f;
    for (int c = 0; c < 2; ++c) {
        v.eq[c].Clear();
        v.one_pole[c].Clear();
    }
}

float StepEnvelope(Voice::Envelope& eg) {
    if (!eg.active) return 1.0f;
    const double tick_samples = 512.0 * (double(audio::kRate) / 48000.0);
    for (int guard = 0; guard < 6; ++guard) {
        switch (eg.phase) {
        case Voice::Envelope::Delay: {
            const double dur = eg.delay * tick_samples;
            if (eg.phase_samples < dur) {
                eg.level = 0.0f;
                eg.phase_samples += 1.0;
                return eg.level;
            }
            StartEnvelopePhase(eg, Voice::Envelope::Attack);
            break;
        }
        case Voice::Envelope::Attack: {
            const double dur = eg.attack * tick_samples;
            if (dur > 0.0 && eg.phase_samples < dur) {
                eg.level = float(eg.phase_samples / dur);
                eg.phase_samples += 1.0;
                return eg.level;
            }
            StartEnvelopePhase(eg, Voice::Envelope::Hold);
            break;
        }
        case Voice::Envelope::Hold: {
            const double dur = eg.hold * tick_samples;
            if (eg.phase_samples < dur) {
                eg.level = 1.0f;
                eg.phase_samples += 1.0;
                return eg.level;
            }
            StartEnvelopePhase(eg, Voice::Envelope::Decay);
            break;
        }
        case Voice::Envelope::Decay: {
            const double dur = eg.decay * tick_samples;
            if (dur > 0.0 && eg.phase_samples < dur) {
                const float t = float(eg.phase_samples / dur);
                eg.level = 1.0f + (eg.sustain - 1.0f) * t;
                eg.phase_samples += 1.0;
                return eg.level;
            }
            StartEnvelopePhase(eg, Voice::Envelope::Sustain);
            break;
        }
        case Voice::Envelope::Sustain:
            eg.level = eg.sustain;
            return eg.level;
        case Voice::Envelope::Release: {
            const double dur = eg.release * tick_samples;
            if (dur > 0.0 && eg.phase_samples < dur) {
                const float t = float(eg.phase_samples / dur);
                eg.level = eg.release_start * (1.0f - t);
                eg.phase_samples += 1.0;
                return eg.level;
            }
            StartEnvelopePhase(eg, Voice::Envelope::Done);
            return 0.0f;
        }
        case Voice::Envelope::Done:
            return 0.0f;
        case Voice::Envelope::Off:
        default:
            return 1.0f;
        }
    }
    return eg.level;
}

uint32_t ApplyEnvelopeDesc(Voice& v, uint32_t desc) {
    if (!desc) return 0x80070057u;
    const uint32_t eg_type = R32(desc + 0x00);
    const uint32_t mode = R32(desc + 0x04);
    if (eg_type > 1) return 0x80070057u;
    auto& e = v.eg[eg_type];
    if (mode == 0) {
        e.active = false;
        e.mode = 0;
        e.pitch_scale = 0;
        e.filter_cutoff = 0;
        e.phase = Voice::Envelope::Off;
        e.level = eg_type == 1 ? 1.0f : 0.0f;
        return 0;
    }
    if (mode > 6) return 0x80070057u;
    e.delay = R32(desc + 0x08) & 0xFFFu;
    e.attack = R32(desc + 0x0C) & 0xFFFu;
    e.hold = R32(desc + 0x10) & 0xFFFu;
    e.decay = R32(desc + 0x14) & 0xFFFu;
    e.release = R32(desc + 0x18) & 0xFFFu;
    e.sustain = std::clamp<uint32_t>(R32(desc + 0x1C), 0, 255) / 255.0f;
    e.pitch_scale = eg_type == 0 ? static_cast<int8_t>(R32(desc + 0x20) & 0xFFu) : 0;
    e.filter_cutoff = eg_type == 0 ? static_cast<int8_t>(R32(desc + 0x24) & 0xFFu) : 0;
    e.active = true;
    if (mode == 5) {
        StartEnvelopePhase(e, Voice::Envelope::Release);
    } else {
        e.mode = mode;
        StartEnvelopePhase(e, InitialEnvelopePhase(mode));
    }
    return 0;
}

uint32_t ApplyFilterDesc(Voice& v, uint32_t desc) {
    if (!desc || desc > UINT32_MAX - 11 || !mem::IsCommitted(desc) || !mem::IsCommitted(desc + 11))
        return 0x80070057u;
    const uint32_t mode = R32(desc + 0x00);
    if (mode == 0) {
        v.filter.active = false;
        v.equalized = false;
        for (int c = 0; c < 2; ++c) v.eq[c].Clear();
        return 0;
    }
    if (mode == 2) {
        v.filter.active = false;
        v.equalized = true;
        const uint32_t octaves = R32(desc + 0x04);
        const uint32_t units = R32(desc + 0x08);
        const uint32_t q = (desc <= UINT32_MAX - 15 && mem::IsCommitted(desc + 15)) ? R32(desc + 0x0C) : 0;
        for (int c = 0; c < 2; ++c) {
            v.eq[c].Set(octaves, units, q);
            v.eq[c].Settle();
        }
        return 0;
    }
    if (mode != 1) {
        LOG_FIRST(4, "dsound: unsupported filter mode %u (bypassing)", mode);
        v.filter.active = false;
        v.equalized = false;
        return 0;
    }
    v.equalized = false;
    v.filter.fc = static_cast<int16_t>(R32(desc + 0x04) & 0xFFFFu);
    const uint16_t q_raw = static_cast<uint16_t>(R32(desc + 0x08) & 0xFFFFu);
    v.filter.q = q_raw ? std::clamp(float(q_raw) / 65535.0f, 0.05f, 1.5f) : 0.707f;
    v.filter.active = true;
    if (desc <= UINT32_MAX - 23 && mem::IsCommitted(desc + 23)) {
        v.ear_filter[0] = R32(desc + 16) & 0xFFFFu;
        v.ear_filter[1] = R32(desc + 20) & 0xFFFFu;
    }
    return 0;
}

uint32_t ApplyLfoDesc(Voice& v, uint32_t desc) {
    if (!desc || desc > UINT32_MAX - 23 || !mem::IsCommitted(desc) || !mem::IsCommitted(desc + 23))
        return 0x80070057u;
    uint32_t which = R32(desc);
    if (which > 1) return 0x80070057u;
    uint32_t words[6];
    for (int i = 0; i < 6; ++i) words[i] = R32(desc + i * 4);
    v.lfo[which].Set(words);
    v.lfo[which].Start();
    return 0;
}

float StepSvf(Voice::Filter& flt, int ch, float in, float f_coeff) {
    // 2x oversampled Chamberlin SVF for stability across the full MCPX cutoff range.
    const float fh = std::clamp(f_coeff * 0.5f, 0.0005f, 0.9f);
    for (int sub = 0; sub < 2; ++sub) {
        flt.low[ch] += fh * flt.band[ch];
        const float high = in - flt.low[ch] - flt.q * flt.band[ch];
        flt.band[ch] += fh * high;
    }
    return flt.low[ch];
}

void StopBuffer(Voice& v) {
    if (!v.playing) return;
    v.playing = false;
    v.pos = FramesOf(v, BytesOf(v, uint32_t(v.pos)));
    for (auto& n : v.notifications)
        if (n.offset == UINT32_MAX) SetEvent(*n.event);
}

static bool Fits(uint32_t start, uint32_t length, uint32_t whole) {
    return !length || (start <= whole && length <= whole - start);
}

static uint32_t WriteCursor(const Voice& v, uint32_t play) {
    if (!v.playing) return play;
    // The chip holds the next 32 samples or ADPCM block ahead of play.
    bool in_loop = v.looping && v.loop_len && play >= v.loop_start && play < v.loop_start + v.loop_len;
    uint32_t write = play + (v.tag == 0x69 ? 36u * v.channels : BytesOf(v, 32));
    return in_loop ? v.loop_start + (write - v.loop_start) % v.loop_len : write % std::max(v.bytes, 1u);
}

// Test the half-open interval consumed by this sample. A large pitch step
// may cross the loop boundary. An event needs at most one set per step.
void NotifyPlayback(Voice& v, double step) {
    const double end = FramesOf(v, v.looping ? v.loop_start + v.loop_len : v.play_len);
    const double start = FramesOf(v, v.loop_start);
    for (auto& n : v.notifications) {
        if (n.offset == UINT32_MAX || n.offset < v.play_start) continue;
        const double point = FramesOf(v, n.offset - v.play_start);
        if (point >= end) continue;
        double distance = point - v.pos;
        if (distance < 0 && v.looping && point >= start) distance += end - start;
        if (distance >= 0 && distance < step) SetEvent(*n.event);
    }
}

// Verified stereo XACT layout only. A speaker-only voice or an ordinary
// CTRL3D stage keeps the existing Levels / SendRawBin path.
bool UsesEarBus(const Voice& route) {
    if (!route.mode.use_data || route.stored_2d || !route.ear_pair || route.nbins != 5) return false;
    uint32_t mask = 0;
    for (unsigned i = 0; i < route.nbins; ++i) mask |= 1u << route.bin[i];
    return mask == ((1u << 2) | (15u << 6));
}

// XDK 5849 00271C72 clamps the common term before adding slot-specific
// terms. The upstream voice feeds the mix-in with its common gain only.
int CommonMb(const Voice& v) {
    if (!v.mode.use_data) return 0;
    return int(std::clamp<int64_t>(int64_t(int32_t(v.voice_data[1])) + int32_t(v.voice_data[2]), -10000, 0));
}

float EarSlotGain(const Voice& v, unsigned bin) {
    const auto* w = v.voice_data;
    const int64_t common = int64_t(CommonMb(v)) + int32_t(w[7]);
    const auto gain = [&](unsigned slot, int64_t mb) {
        return std::ldexp(Db(SlotVolumeMb(v, v, slot) + int(std::clamp<int64_t>(mb, -10000, 0))),
                          -g_bin_headroom[slot]);
    };
    const float front = gain(bin, common + int32_t(w[3]) + int32_t(w[bin == 2 ? 6 : 5]));
    if (bin == 2 || !v.has_front_rear || int32_t(w[4]) <= -10000) return front;
    // 26F0BD splits power between the front and rear, 271DE7 applies
    // word 4 to slots 8/9. Stereo has one full-azimuth HRTF pair.
    // Fold their power before filtering, never send a second dry signal.
    return std::hypot(front, gain(bin + 2, common + int32_t(w[4])));
}

void MixEars(Voice& route, uint32_t frames, float* bins, bool crosstalk, float* out, uint32_t stride) {
    const auto* pair = route.ear_pair;
    dsound::EarFilter left(pair + (route.swap_ears ? 32 : 0));
    dsound::EarFilter right(pair + (route.swap_ears ? 0 : 32));
    const float l = EarSlotGain(route, 6), r = EarSlotGain(route, 7), center = EarSlotGain(route, 2);
    auto& bus = route.bus;
    for (uint32_t i = 0; i < frames; ++i) {
        const float* sample = bus.samples.data() + EarBus::reach + i;
        float* dst = bins ? bins + size_t(i) * dsp::kBins : out + size_t(i) * stride;
        dst[crosstalk ? 6 : 0] += left.Run(sample) * l;
        dst[crosstalk ? 7 : 1] += right.Run(sample) * r;
        if (bins || stride == 6) dst[2] += *sample * center;
        else {
            const float c = *sample * center * (std::numbers::sqrt2_v<float> / 2);
            dst[0] += c;
            dst[1] += c;
        }
    }
}

void RenderMix(float* out, uint32_t frames, bool six_ch) {
    const uint32_t out_ch = six_ch ? audio::kSurroundChannels : 2;
    std::memset(out, 0, frames * out_ch * sizeof(float));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const bool use_dsp = dsp::Loaded();
    const bool surround = six_ch && audio::IsSurround();
    thread_local std::vector<float> dsp_bins;
    if (use_dsp) {
        dsp_bins.assign(size_t(frames) * dsp::kBins, 0.0f);
    }
    for (auto& [id, route] : g_voices) {
        if (!route.bus.tail) continue;
        if (surround || !UsesEarBus(route)) route.bus = {};
        else route.bus.Begin(frames);
    }
    auto now = std::chrono::steady_clock::now();
    auto* capture = audio_capture::Enabled() ? &audio_capture::Get() : nullptr;
    if (capture) { capture->count = frames; capture->source.resize(frames*2); }
    for (auto& [obj, v] : g_voices) {
        if (v.paused || v.sync || (v.stream ? !v.active : !v.playing)) continue;
        float g[2][2];
        const float doppler = Levels(v, g);
        Voice* route = &v;
        if (auto it = g_voices.find(v.output); v.output && it != g_voices.end() && &it->second != &v)
            route = &it->second;
        const bool spatialized = v.mode.UsesSpatialMix() || route->mode.UsesSpatialMix();
        EarBus* bus = nullptr;
        if (!surround && !spatialized && !v.stored_2d && route != &v && v.channels == 1 && UsesEarBus(*route)) {
            bus = &route->bus;
            if (!bus->tail) bus->Begin(frames);
            bus->tail = frames + EarBus::reach;
            g[0][0] = g[0][1] = Db(v.volume_mb - v.headroom_mb + CommonMb(v));
        }
        if (capture) { capture->Voice(v,g); std::fill(capture->source.begin(),capture->source.end(),0.f); }
        uint32_t base = v.data + v.play_start;
        const double voice_rate = v.has_pitch
            ? double(audio::kRate) * std::exp2(double(v.pitch) / 4096.0)
            : double(v.freq ? v.freq : v.rate);
        const double base_step = voice_rate * doppler / audio::kRate;
        double last_step = base_step, rendered_samples = 0;
        bool stopped = false;
        for (uint32_t block_start = 0; block_start < frames && !stopped; block_start += kFrame) {
            const uint32_t block_len = std::min(kFrame, frames - block_start);
            // Step both LFOs once per 32-sample block (console voice processor rate).
            float lfo_pitch = 0.0f, lfo_cutoff = 0.0f, lfo_vol_db = 0.0f;
            for (int li = 0; li < 2; ++li) {
                if (!v.lfo[li].Moves()) continue;
                const float lv = v.lfo[li].Next();
                lfo_pitch += float(v.lfo[li].pitch) * 32.0f * lv;
                lfo_cutoff += float(v.lfo[li].cutoff) * 256.0f * lv;
                lfo_vol_db += float(v.lfo[li].volume) * 0.125f * lv;
            }
            const float lfo_gain = lfo_vol_db != 0.0f ? std::pow(10.0f, lfo_vol_db / 20.0f) : 1.0f;
            const double lfo_pitch_mul = lfo_pitch != 0.0f ? std::exp2(double(lfo_pitch) / 4096.0) : 1.0;
            for (uint32_t bi = 0; bi < block_len; bi++) {
                const uint32_t i = block_start + bi;
                const float multi_val = v.eg[0].active ? StepEnvelope(v.eg[0]) : 0.0f;
                const float amp_gain = (v.eg[1].active ? StepEnvelope(v.eg[1]) : 1.0f) * lfo_gain;
                if (v.eg[1].active && v.eg[1].phase == Voice::Envelope::Done) {
                    if (v.stream) {
                        FinishStreamEnvelope(v);
                    } else {
                        StopBuffer(v);
                        v.pos = 0;
                    }
                    stopped = true;
                    break;
                }
                const double pitch_mod = (v.eg[0].active && v.eg[0].pitch_scale != 0)
                    ? std::exp2(double(v.eg[0].pitch_scale) / 128.0 * double(multi_val))
                    : 1.0;
                const double step = base_step * pitch_mod * lfo_pitch_mul;
                uint32_t f = uint32_t(v.pos);
                float a = 0.0f, b = 0.0f;
                const float t = float(v.pos - f);
                if (v.stream) {
                    CompletePlayedPackets(v);
                    f = uint32_t(v.pos);
                    if (v.packets.empty()) {
                        v.pos = 0;
                        if (!v.envelope2 && v.eg[1].active && v.eg[1].phase == Voice::Envelope::Release) v.faded = true;
                        if (v.ending) Deactivate(v);
                        stopped = true;
                        break;
                    }
                    Packet& pk = v.packets.front();
                    const uint32_t pk_frames = FramesOf(v, pk.size);
                    a = Sample(v, pk.data, f, 0);
                    b = Sample(v, pk.data, f, 1);
                    if (t > 0.0f) {
                        float a1, b1;
                        if (f + 1 < pk_frames) {
                            a1 = Sample(v, pk.data, f + 1, 0);
                            b1 = Sample(v, pk.data, f + 1, 1);
                        } else if (v.packets.size() > 1) {
                            a1 = Sample(v, v.packets[1].data, 0, 0);
                            b1 = Sample(v, v.packets[1].data, 0, 1);
                        } else {
                            a1 = a;
                            b1 = b;
                        }
                        a += (a1 - a) * t;
                        b += (b1 - b) * t;
                    }
                } else {
                    uint32_t start = v.looping ? FramesOf(v, v.loop_start) : 0;
                    uint32_t end = FramesOf(v, v.looping ? v.loop_start + v.loop_len : v.play_len);
                    if (f >= end) {
                        if (!v.looping || end <= start) {
                            StopBuffer(v);
                            v.pos = 0;
                            stopped = true;
                            break;
                        }
                        v.pos = start + std::fmod(v.pos - start, double(end - start));
                        f = uint32_t(v.pos);
                    }
                    if (!v.data) {
                        stopped = true;
                        break;
                    }
                    const float frac = float(v.pos - f);
                    if (frac > 0.0f && end >= dsound::Resampler::kPoints) {
                        // 8-point Lagrange curve through the samples around pos (console-measured).
                        float win0[dsound::Resampler::kPoints], win1[dsound::Resampler::kPoints];
                        for (uint32_t k = 0; k < dsound::Resampler::kPoints; ++k) {
                            int64_t idx = int64_t(f) + int64_t(k) - 3;
                            if (v.looping && end > start) {
                                int64_t len = int64_t(end - start);
                                while (idx < int64_t(start)) idx += len;
                                while (idx >= int64_t(end)) idx -= len;
                            } else {
                                idx = std::clamp<int64_t>(idx, 0, int64_t(end) - 1);
                            }
                            win0[k] = Sample(v, base, uint32_t(idx), 0);
                            win1[k] = Sample(v, base, uint32_t(idx), 1);
                        }
                        dsound::Resampler rs(frac);
                        a = rs.Run(win0);
                        b = rs.Run(win1);
                    } else {
                        a = Sample(v, base, f, 0);
                        b = Sample(v, base, f, 1);
                        if (frac > 0.0f) {
                            uint32_t next = f + 1 < end ? f + 1 : v.looping ? start : f;
                            a += (Sample(v, base, next, 0) - a) * frac;
                            b += (Sample(v, base, next, 1) - b) * frac;
                        }
                    }
                }
                if (v.filter.active || (v.eg[0].active && v.eg[0].filter_cutoff != 0) || lfo_cutoff != 0.0f) {
                    const float env_fc = v.eg[0].active ? (float(v.eg[0].filter_cutoff) * 32.0f * multi_val) : 0.0f;
                    const float f_coeff = std::exp2((float(v.filter.fc) + env_fc + lfo_cutoff) / 4096.0f) *
                                          (48000.0f / float(audio::kRate));
                    a = StepSvf(v.filter, 0, a, f_coeff);
                    b = StepSvf(v.filter, 1, b, f_coeff);
                }
                if (v.equalized) {
                    const float part = float(bi + 1) / float(block_len);
                    a = v.eq[0].Run(a, part);
                    b = v.eq[1].Run(b, part);
                }
                if (v.ears && v.ear_filter[0]) {
                    a = v.one_pole[0].Run(a, v.ear_filter[0]);
                    b = v.one_pole[1].Run(b, v.ear_filter[0]);
                }
                a *= amp_gain;
                b *= amp_gain;
                if (capture) { capture->source[i*2]=a; capture->source[i*2+1]=b; }
                const float l = a * g[0][0] + b * g[1][0];
                const float r = a * g[0][1] + b * g[1][1];
                if (bus) {
                    bus->samples[EarBus::reach + i] += l;
                } else if (use_dsp) {
                    float* dst = dsp_bins.data() + size_t(i) * dsp::kBins;
                    dst[0] += l;
                    dst[1] += r;
                    for (uint32_t s = 0; s < route->nbins; ++s) {
                        const uint32_t bin = route->bin[s];
                        if (bin < dsp::kBins && spatial::SendRawBin(bin, spatialized, surround)) {
                            const float sg = std::ldexp(Db(SlotVolumeMb(v, *route, bin)), -g_bin_headroom[bin]);
                            dst[bin] += 0.5f * (a + b) * sg;
                        }
                    }
                } else {
                    out[i * out_ch] += l;
                    out[i * out_ch + 1] += r;
                }
                if (!v.notifications.empty()) NotifyPlayback(v, step);
                v.pos += step;
                rendered_samples += step;
                last_step = step;
            }
        }
        if (v.stream) {
            // Complete the last packet even when the pull ends exactly on its boundary.
            CompletePlayedPackets(v);
            if (v.packets.empty()) {
                v.pos = 0;
                if (!v.envelope2 && v.eg[1].active && v.eg[1].phase == Voice::Envelope::Release) v.faded = true;
                if (v.ending) Deactivate(v);
            }
        } else {
            if (v.playing && !v.looping && v.pos >= FramesOf(v, v.play_len)) {
                StopBuffer(v);
                v.pos = 0;
            }
            v.rendered_since_start += rendered_samples;
            const auto* pull = audio::current_pull;
            const uint32_t queued = pull ? pull->queued_frames + pull->generated_frames : 0;
            const double ahead = std::min(v.rendered_since_start, queued * last_step + rendered_samples);
            v.last_render_pos = v.clock_origin + v.rendered_since_start - ahead;
            v.last_render_span = ahead;
            v.last_render_rate = last_step * audio::kRate;
            v.last_render_time = pull ? pull->time : now;
        }
        if (capture) capture->Write("voice-"+std::to_string(obj),capture->source.data());
    }
    const bool crosstalk = use_dsp && dsp::ReadsFrontCrosstalk();
    for (auto& [id, route] : g_voices) {
        auto& bus = route.bus;
        if (!bus.tail) continue;
        if (capture) capture->Route(id, std::bit_cast<float>(route.voice_data[10]), std::bit_cast<float>(route.voice_data[11]),
                                    EarSlotGain(route, 6), EarSlotGain(route, 7), EarSlotGain(route, 2), crosstalk);
        MixEars(route, frames, use_dsp ? dsp_bins.data() : nullptr, crosstalk, out, out_ch);
        bus.tail -= std::min(frames, bus.tail);
        if (!bus.tail) bus.samples.clear();
    }
    if (use_dsp) {
        dsp::Run(dsp_bins.data(), frames);
        if (six_ch) {
            for (uint32_t i = 0; i < frames; ++i) {
                const float* src = dsp_bins.data() + size_t(i) * dsp::kBins;
                for (uint32_t k = 0; k < audio::kSurroundChannels; ++k)
                    out[i * audio::kSurroundChannels + k] = audio::CutAtFullScale(src[k]);
            }
        } else {
            for (uint32_t i = 0; i < frames; ++i) {
                const audio::FrontPair p = audio::Downmix(dsp_bins.data() + size_t(i) * dsp::kBins, false);
                out[i * 2] = p.left;
                out[i * 2 + 1] = p.right;
            }
        }
    }
    if (capture) capture->Write(six_ch ? "premix6" : "premix", out, out_ch);
    for (uint32_t i = 0; i < frames * out_ch; i++) out[i] = audio::CutAtFullScale(out[i]);
    if (capture) capture->Write(six_ch ? "mixer6" : "mixer", out, out_ch);
    // Mixer-side proof: peak of what was just mixed, plus a throttled census.
    for (uint32_t i = 0; i < frames * out_ch; i++) g_stat_peak = std::max(g_stat_peak, std::fabs(out[i]));
    if (++g_stat_renders % 500 == 0) {
        uint32_t live = 0, playing = 0, queued_pk = 0;
        uint64_t queued_bytes = 0;
        for (auto& [obj, v] : g_voices) {
            live++;
            if (v.stream ? !v.packets.empty() : v.playing) playing++;
            queued_pk += uint32_t(v.packets.size());
            for (auto& pk : v.packets) queued_bytes += pk.size;
        }
        LOGI("dsound: mix renders=%llu voices=%u sounding=%u queued_pk=%u queued_bytes=%llu process=%llu "
             "process_bytes=%llu completed=%llu plays=%llu setdata=%llu getstatus=%llu peak=%.4f",
             (unsigned long long)g_stat_renders, live, playing, queued_pk, (unsigned long long)queued_bytes,
             (unsigned long long)g_stat_process, (unsigned long long)g_stat_process_bytes,
             (unsigned long long)g_stat_completed, (unsigned long long)g_stat_plays,
             (unsigned long long)g_stat_setdata, (unsigned long long)g_stat_getstatus, g_stat_peak);
        g_stat_peak = 0.0f;
    }
}

void Render(float* out, uint32_t frames) { RenderMix(out, frames, false); }
void Render6(float* out, uint32_t frames) { RenderMix(out, frames, true); }

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// A guest callback can flush or release a voice while its older notifications
// are already in a pump snapshot. Keep the uncalled portion visible to FlushStream.
thread_local std::vector<std::vector<Done>*> t_batches;

void Run(X86Context& ctx, std::vector<Done>& done) {
    if (done.empty()) return;
    t_batches.push_back(&done);
    struct PopBatch { ~PopBatch() { t_batches.pop_back(); } } pop;
    for (Done& d : done) {
        const auto fn = d.callback;
        d.callback = 0; // claimed before entering guest code
        if (fn) CallGuest(ctx, fn, {d.context, d.packet_context, d.status});
    }
}

void Start() {
    if (g_started) return;
    g_started = true;
#if HAS_DirectSoundUseFullHRTF && !HAS_DirectSoundUseLightHRTF
    // Bulletproof calls the full selector at 00127AF5. Its guest code
    // installs the XDK callbacks. Only use the matching, verified table.
    if (g_image) g_hrtf.Find(g_image->file);
#endif
    audio::StartOutput6(Render6);
    // for a title that never calls DirectSoundDoWork: its callbacks come from here instead
    StartHostThread("dsound", [](X86Context& ctx) {
        constexpr int64_t kPumpMs = 250;
        for (;;) {
            std::vector<Done> done;
            {
                std::unique_lock<std::recursive_mutex> lock(g_lock);
                g_done_cv.wait_for(lock, std::chrono::milliseconds(50));
                if (NowMs() - g_pumped < kPumpMs) continue;
                done.assign(g_done.begin(), g_done.end());
                g_done.clear();
            }
            Run(ctx, done);
        }
    });
}

// WAVEFORMATEX
void ReadFormat(Voice& v, uint32_t wfx) {
    if (!wfx) return;
    v.tag = R16(wfx);
    v.channels = std::max<uint16_t>(R16(wfx + 2), 1);
    v.rate = R32(wfx + 4);
    v.align = std::max<uint16_t>(R16(wfx + 12), 1);
    v.bits = R16(wfx + 14);
    if (v.tag != 1 && v.tag != 0x69) LOGR_FIRST(8, "dsound: format tag %X not supported", v.tag);
    LOG_FIRST(64, "dsound: format tag=%X ch=%u rate=%u align=%u bits=%u", v.tag, v.channels, v.rate, v.align, v.bits);
}

// DSMIXBINS: the voice's bins and their volumes
void SetBins(Voice& v, uint32_t mixbins) {
    v.nbins = 0;  // none listed: front left and right
    if (!mixbins) return;
    uint32_t n = std::min<uint32_t>(R32(mixbins), 8), pairs = R32(mixbins + 4);
    for (uint32_t i = 0; i < n; i++) {
        v.bin[i] = R32(pairs + i * 8) & 31;
        v.bin_mb[v.bin[i]] = int32_t(R32(pairs + i * 8 + 4));
    }
    v.nbins = uint8_t(n);
}
// volumes only, the bins stay
void SetBinVolumes(Voice& v, uint32_t mixbins) {
    if (!mixbins) return;
    uint32_t n = std::min<uint32_t>(R32(mixbins), 32), pairs = R32(mixbins + 4);
    for (uint32_t i = 0; i < n; i++) v.bin_mb[R32(pairs + i * 8) & 31] = int32_t(R32(pairs + i * 8 + 4));
}
// 600 mB unless 3D or a mix in or effect in buffer
int32_t DefaultHeadroomMb(uint32_t flags) { return flags & 0x382010 ? 0 : 600; }
float DefaultHeadroom(uint32_t flags) { return Db(-DefaultHeadroomMb(flags)); }

Voice* Find(uint32_t obj) {
    auto it = g_voices.find(obj);
    return it == g_voices.end() ? nullptr : &it->second;
}

uint32_t NewBuffer(uint32_t desc, uint32_t out) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    uint32_t obj = mem::AllocSystem(0x40);
    std::memset(HostPtr(obj), 0, 0x40);
    Voice& v = g_voices[obj];
    v.obj = obj;
    uint32_t flags = R32(desc + 4), bytes = R32(desc + 8);  // DSBUFFERDESC: size, flags, bytes, format, mix bins
    ReadFormat(v, R32(desc + 12));
    SetBins(v, R32(desc + 16));
    v.mode = spatial::VoiceMode(flags);
    v.ears = (flags & kEarsFlags) != 0;
    v.mute_past_max = (flags & kMuteMaxFlag) != 0;
    v.headroom_mb = DefaultHeadroomMb(flags);
    v.headroom = Db(-v.headroom_mb);
    if (bytes) {
        v.data = v.owned = mem::AllocContiguous(bytes, 0, 0xFFFFFFFF, 4);
        v.bytes = v.play_len = v.loop_len = bytes;
    }
    g_stat_buffers++;
    LOG_FIRST(48, "dsound: buffer #%llu obj=%08X tag=%X ch=%u rate=%u bits=%u bytes=%u flags=%08X bins=%u", (unsigned long long)g_stat_buffers, obj, v.tag, v.channels, v.rate, v.bits, bytes, flags, v.nbins);
    W32(out, obj);
    return 0;
}

float F32(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

}  // namespace

// device

// DSOUND objects are the host's; .XTLID names linked exports that would still run console code on them
static std::vector<uint32_t> g_game_hooks;

static void AuditExports() {
    static const uint32_t handled[] = {
        SYM(DirectSoundCreate), SYM(IDirectSound_AddRef), SYM(IDirectSound_Release), SYM(DirectSoundUseFullHRTF), SYM(DirectSoundUseLightHRTF),
        SYM(DirectSoundGetSampleTime), SYM(IDirectSound_GetCaps), SYM(XAudioSetEffectData), SYM(XGetAudioFlags),
        SYM(IDirectSoundBuffer_Set3DVoiceData), SYM(IDirectSoundBuffer_Use3DVoiceData),
        SYM(CDirectSoundStream_Set3DVoiceData), SYM(CDirectSoundStream_Use3DVoiceData), SYM(CDirectSoundStream_PauseEx),
        SYM(IDirectSound_GetSpeakerConfig),
        SYM(IDirectSound_SetEffectData), SYM(IDirectSound_EnableHeadphones), SYM(IDirectSound_SetMixBinHeadroom),
        SYM(IDirectSound_CommitDeferredSettings), SYM(IDirectSound_SetDopplerFactor), SYM(IDirectSound_SetRolloffFactor),
        SYM(IDirectSound_SetDistanceFactor), SYM(IDirectSound_SetVelocity), SYM(IDirectSound_SetI3DL2Listener),
        SYM(IDirectSound_SetAllParameters), SYM(IDirectSound_SetPosition), SYM(IDirectSound_SetOrientation), SYM(IDirectSound_SynchPlayback), SYM(DirectSoundDoWork),
        SYM(IDirectSound_DownloadEffectsImage), SYM(IDirectSound_GetEffectData), SYM(IDirectSound_CommitEffectData),
        SYM(IDirectSound_GetOutputLevels), SYM(IDirectSoundBuffer_SetPlayRegion), SYM(IDirectSoundBuffer_SetAllParameters),
        SYM(IDirectSoundBuffer_SetFormat), SYM(IDirectSoundBuffer_SetOutputBuffer), SYM(IDirectSoundBuffer_SetRolloffCurve),
        SYM(IDirectSoundBuffer_StopEx), SYM(IDirectSoundBuffer_GetVoiceProperties),
        SYM(IDirectSoundBuffer_SetPitch), SYM(IDirectSoundBuffer_SetRolloffFactor),
        SYM(XAudioDownloadEffectsImage), SYM(DirectSoundCreateBuffer), SYM(IDirectSound_CreateSoundBuffer),
        SYM(IDirectSoundBuffer_Release), SYM(IDirectSoundBuffer_Unlock), SYM(IDirectSoundBuffer_SetBufferData),
        SYM(IDirectSoundBuffer_Play), SYM(IDirectSoundBuffer_PlayEx), SYM(IDirectSoundBuffer_Stop), SYM(IDirectSoundBuffer_Pause), SYM(IDirectSoundBuffer_SetLoopRegion),
        SYM(IDirectSoundBuffer_GetStatus), SYM(IDirectSoundBuffer_GetCurrentPosition), SYM(IDirectSoundBuffer_SetCurrentPosition),
        SYM(IDirectSoundBuffer_Lock), SYM(IDirectSoundBuffer_SetVolume), SYM(IDirectSoundBuffer_SetFrequency),
        SYM(IDirectSoundBuffer_SetFilter), SYM(IDirectSoundBuffer_SetEG), SYM(IDirectSoundBuffer_SetHeadroom), SYM(IDirectSoundBuffer_SetMixBinVolumes),
        SYM(IDirectSoundBuffer_SetMixBins), SYM(IDirectSoundBuffer_SetMaxDistance), SYM(IDirectSoundBuffer_SetMinDistance),
        SYM(IDirectSoundBuffer_SetPosition), SYM(IDirectSoundBuffer_SetVelocity), SYM(IDirectSoundBuffer_SetI3DL2Source),
        SYM(DirectSoundCreateStream), SYM(IDirectSound_CreateSoundStream), SYM(CDirectSoundStream_AddRef), SYM(CDirectSoundStream_SetFormat),
        SYM(CDirectSoundStream_GetVoiceProperties), SYM(CDirectSoundStream_SetOutputBuffer),
        SYM(CDirectSoundStream_SetPitch), SYM(IDirectSoundStream_SetPitch),
        SYM(CDirectSoundStream_Release), SYM(CDirectSoundStream_GetInfo), SYM(CDirectSoundStream_GetStatus),
        SYM(CDirectSoundStream_Process), SYM(CDirectSoundStream_Discontinuity), SYM(CDirectSoundStream_Flush),
        SYM(CDirectSoundStream_FlushEx), SYM(CDirectSoundStream_Pause), SYM(CDirectSoundStream_SetVolume),
        SYM(CDirectSoundStream_SetFrequency), SYM(CDirectSoundStream_SetFilter), SYM(CDirectSoundStream_SetHeadroom),
        SYM(CDirectSoundStream_SetMixBinVolumes), SYM(CDirectSoundStream_SetMixBins), SYM(CDirectSoundStream_SetMaxDistance),
        SYM(CDirectSoundStream_SetMinDistance), SYM(CDirectSoundStream_SetPosition), SYM(CDirectSoundStream_SetVelocity),
        SYM(CDirectSoundStream_SetI3DL2Source), SYM(IDirectSoundStream_SetEG)};
    size_t runtime_count = 0;
    size_t game_count = 0;
    size_t original_count = 0;
    std::string game_hooked;
    std::string left;
    // the library's own section: the WMA decoder shares the export ids and touches no DSOUND object
    uint32_t lo = 0, hi = 0;
    for (auto& s : g_image->sections)
        if (SYM(DirectSoundCreate) - s.va < s.vsize) lo = s.va, hi = s.va + s.vsize;
    for (auto& s : g_image->sections)
        for (uint32_t o = 0; s.name == ".XTLID" && o + 8 <= std::min(s.vsize, s.rsize); o += 8) {
            uint32_t id = g_image->U32(s.raw + o), va = g_image->U32(s.raw + o + 4);
            auto done = [&](uint32_t f) { return std::find(std::begin(handled), std::end(handled), f) != std::end(handled); };
            auto game_hook = [&](uint32_t f) { return std::find(g_game_hooks.begin(), g_game_hooks.end(), f) != g_game_hooks.end(); };
            auto match = [&](auto&& pred) { return pred(va) || (G<uint8_t>(va) == 0xE9 && pred(va + 5 + R32(va + 1))); };
            if (id >> 16 != 0xB || va < lo || va >= hi || !dispatch::Find(va))  // 0xB: DSOUND's library id
                continue;
            if (match(done)) {
                ++runtime_count;
                continue;
            }
            char b[24];
            std::snprintf(b, sizeof b, " %05X at %08X", id, va);
            if (match(game_hook)) {
                ++game_count;
                game_hooked += b;
                continue;
            }
            ++original_count;
            left += b;
        }
    LOGI("dsound: export audit: %zu runtime-handled, %zu game-hooked, %zu original", runtime_count, game_count, original_count);
    if (!game_hooked.empty()) LOGI("dsound: exports overridden by game hooks:%s", game_hooked.c_str());
    if (!left.empty()) LOGW("dsound: exports running their original code:%s", left.c_str());
}

HLE_ABI_(hle_abi_DirectSoundCreate, hle_args_DirectSoundCreate, "DirectSoundCreate", ::hle::Map{},
         !hle_abi_DirectSoundCreate::map.mapped || hle_abi_DirectSoundCreate::map.n == 3)
X86_EXTERN_FUNC(GUEST_ORIG(DirectSoundCreate));

// The device's own creator runs when the image has one: XACT's stream creation recovers the device context
// behind the interface and AddRefs it through its vtable, which only the original constructor builds. The
// guest body sets eax and pops its own arguments, so there is no kernel::Return after it (the HLE_WRAP
// convention); the host then records the guest's interface as g_ds for its listener checks. An image without
// the creator, or a failed creation, keeps the minimal host device.
X86_FUNC(GUEST(DirectSoundCreate)) {
    hle_args_DirectSoundCreate args{ctx};
    uint32_t out = args[1];
    if (HAS(DirectSoundCreate)) {
        {
            std::lock_guard<std::recursive_mutex> lock(g_lock);
            if (!g_ds) AuditExports();
            Start();
        }
        // Guest code takes its own locks and can re-enter buffer methods.
        {
            DeviceInitScope scope;
            GUEST_ORIG(DirectSoundCreate)(ctx, base);
        }
        if (ctx.eax == 0 && out && R32(out)) {
            std::lock_guard<std::recursive_mutex> lock(g_lock);
            g_ds = R32(out);
            return;
        }
        LOGW("dsound: guest DirectSoundCreate returned 0x%08X, using host device", ctx.eax);
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    if (!g_ds) {
        AuditExports();
        g_ds = mem::AllocSystem(0x40);
        std::memset(HostPtr(g_ds), 0, 0x40);
    }
    if (out) W32(out, g_ds);
    // A delegated creator already returned through its guest ret instruction.
    if (HAS(DirectSoundCreate)) {
        ctx.eax = 0;
        return;
    }
    ::kernel::Return(ctx, 0, hle_abi_DirectSoundCreate::map.mapped ? hle_abi_DirectSoundCreate::map.pops : 3);
}
HLE_STDCALL(IDirectSound_AddRef, 1) { return 2; }
HLE_STDCALL(IDirectSound_Release, 1) { return 0; }
// Both Full and Light HRTF selectors install guest callbacks used by XACT
// when computing 3D voice data. Leave both selectors to the guest (0fe6eda).
HLE_STDCALL(DirectSoundGetSampleTime, 0) { return apu::SampleTime(); }
HLE_STDCALL(IDirectSound_GetSpeakerConfig, 2) {
    if (a[1]) W32(a[1], SpeakerSetting());
    return 0;
}
HLE_STDCALL(XGetAudioFlags, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    return SpeakerSetting();
}
HLE_STDCALL(IDirectSound_SetEffectData, 6) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t state = EffectState(a[1], a[2], a[4]);
    if (!state || !a[3]) return kInvalidCall;
    std::memcpy(HostPtr(state + a[2]), HostPtr(a[3]), a[4]);
    return 0;
}
HLE_STDCALL(IDirectSound_EnableHeadphones, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    dsp::SetHeadphones(a[1] != 0);
    return 0;
}
HLE_STDCALL(IDirectSound_GetCaps, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (!a[1]) return 0x80070057u;
    constexpr int32_t kFree2DVoices = XDK_MixBins_Mask ? 191 : 188;
    constexpr int32_t kFree3DVoices = 64;
    int32_t free2d = kFree2DVoices, free3d = kFree3DVoices;
    for (const auto& [obj, v] : g_voices) {
        int32_t need = int32_t((std::max<uint32_t>(v.channels, 1) + 1) / 2);
        if (v.ears) free3d -= need;
        else free2d -= need;
    }
    W32(a[1], uint32_t(std::max(free2d, 0)));
    W32(a[1] + 4, uint32_t(std::max(free3d, 0)));
    W32(a[1] + 8, 2046);
    W32(a[1] + 12, 0);
    return 0;
}
HLE_STDCALL(IDirectSound_SetMixBinHeadroom, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (a[1] >= 32) return kInvalidCall;
    g_bin_headroom[a[1]] = int32_t(std::min<uint32_t>(a[2], 7));
    return 0;
}
static spatial::Vec ReadVector(uint32_t addr) {
    return {F32(R32(addr)), F32(R32(addr + 4)), F32(R32(addr + 8))};
}

static spatial::Vec VectorArgs(const auto& a, int first = 1) {
    return {F32(a[first]), F32(a[first + 1]), F32(a[first + 2])};
}

HLE_STDCALL(IDirectSound_SetAllParameters, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const uint32_t params = a[1];
    constexpr uint32_t listener_size = 0x40;
    constexpr uint32_t invalid_argument = 0x80070057u;
    if (!g_ds || a[0] != g_ds || !params || params > UINT32_MAX - (listener_size - 1) ||
        !mem::IsCommitted(params) || !mem::IsCommitted(params + listener_size - 1) ||
        R32(params) < listener_size || a[2] > 1)
        return invalid_argument;

    spatial::Listener state;
    state.position = ReadVector(params + 0x04);
    state.velocity = ReadVector(params + 0x10);
    state.front = ReadVector(params + 0x1c);
    state.top = ReadVector(params + 0x28);
    state.distance = F32(R32(params + 0x34));
    state.rolloff = F32(R32(params + 0x38));
    state.doppler = F32(R32(params + 0x3c));
    return g_listener.Update(a[2], [&](auto& l) { l = state; });
}
HLE_STDCALL(IDirectSound_CommitDeferredSettings, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_listener.Commit();
    for (auto& [obj, voice] : g_voices) {
        // From XDK 5344 on (XDK_Listener_Unsent), stopped sounds keep their old listener until started,
        // unless they are a mix-in output currently receiving audio from a playing voice.
        bool started = voice.playing || voice.active;
        if (XDK_Listener_Unsent && !started) {
            for (const auto& [other_obj, other] : g_voices) {
                if (other.output == voice.obj && (other.playing || other.active)) {
                    started = true;
                    break;
                }
            }
        }
        if (!XDK_Listener_Unsent || started) voice.spatial_state.Commit();
    }
    return 0;
}
HLE_STDCALL(IDirectSound_SetI3DL2Listener, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (!a[1] || a[1] > UINT32_MAX - 47 || !mem::IsCommitted(a[1]) || !mem::IsCommitted(a[1] + 47)) return 0;
    float p[12];
    for (int i = 0; i < 12; ++i) p[i] = (i == 0 || i == 1 || i == 2 || i == 6 || i == 8) ? float(int32_t(R32(a[1] + i * 4))) : F32(R32(a[1] + i * 4));
    dsp::SetListener(p);
    return 0;
}
HLE_STDCALL(IDirectSound_SetDopplerFactor, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_listener.Update(a[2], [&](auto& l) { l.doppler = F32(a[1]); });
}
HLE_STDCALL(IDirectSound_SetRolloffFactor, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_listener.Update(a[2], [&](auto& l) { l.rolloff = F32(a[1]); });
}
HLE_STDCALL(IDirectSound_SetDistanceFactor, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_listener.Update(a[2], [&](auto& l) { l.distance = F32(a[1]); });
}
HLE_STDCALL(IDirectSound_SetVelocity, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_listener.Update(a[4], [&](auto& l) { l.velocity = VectorArgs(a); });
}
HLE_STDCALL(IDirectSound_SetPosition, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_listener.Update(a[4], [&](auto& l) { l.position = VectorArgs(a); });
}
HLE_STDCALL(IDirectSound_SetOrientation, 8) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_listener.Update(a[7], [&](auto& l) {
        l.front = VectorArgs(a);
        l.top = VectorArgs(a, 4);
    });
}
HLE_STDCALL(DirectSoundDoWork, 0) {
    g_pumped = NowMs();
    if (!t_batches.empty()) return 0; // do not overtake the current pump
    std::vector<Done> done;
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        done.assign(g_done.begin(), g_done.end());
        g_done.clear();
    }
    Run(ctx, done);
    return 0;
}
// starts together every voice played or unpaused with the synch playback flag
HLE_STDCALL(IDirectSound_SynchPlayback, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto now = std::chrono::steady_clock::now();
    for (auto& [obj, v] : g_voices) {
        if (v.sync) {
            v.sync = false;
            ResetPlaybackClock(v, now);
        }
    }
    return 0;
}

// Loads the title's DSP effects image into guest state segments and the host DSP runner.
static uint32_t EffectsDesc(const std::vector<uint8_t>& img, const char* name, uint32_t loc = 0) {
    XDK_REQUIRE("dsound", XDK_KEY(EffectsImage_Skip0), XDK_KEY(EffectsImage_Skip1), XDK_KEY(EffectsImage_Desc));
    auto u32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= img.size()) std::memcpy(&v, &img[o], 4); return v; };
    size_t t = XDK_EffectsImage_Desc + size_t(u32(XDK_EffectsImage_Skip0) + u32(XDK_EffectsImage_Skip1)) * 4;
    uint32_t count = std::min<uint32_t>(u32(t), 64);
    LOGI("dsound: effects image %s, %u effects", name, count);
    uint32_t desc = mem::AllocSystem(8 + std::max(count, 1u) * 32);
    W32(desc, count);
    W32(desc + 4, u32(t + 4));
    constexpr int kStateSegment = 2;
    std::vector<uint32_t> state_addrs;
    std::vector<EffectSegment> state_segs;
    for (uint32_t i = 0; i < count; i++) {
        size_t m = t + 8 + i * 32;
        uint32_t d = desc + 8 + i * 32;
        for (int k = 0; k < 4; k++) {
            uint32_t at = u32(m + k * 8);
            uint32_t size = u32(m + k * 8 + 4);
            uint32_t seg = mem::AllocSystem(std::max(size, 0x40u));
            std::memset(HostPtr(seg), 0, std::max(size, 0x40u));
            if (k == kStateSegment && at <= img.size() && size <= img.size() - at)
                std::memcpy(HostPtr(seg), img.data() + at, size);
            if (k == kStateSegment) {
                state_addrs.push_back(seg);
                state_segs.push_back({seg, size});
            }
            W32(d + k * 8, seg);
            W32(d + k * 8 + 4, size);
        }
    }
    int32_t reverb = loc ? int32_t(R32(loc)) : -1;
    if (g_image && !g_image->file.empty()) dsp::FindNumbers(g_image->file);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_effect_states = std::move(state_segs);
    dsp::Load(img, t, state_addrs, reverb);
    return desc;
}

HLE_STDCALL(XAudioDownloadEffectsImage, 4) {
    std::string name = ReadCString(a[0]);
    std::vector<uint8_t> img;
    if (a[2] & 1) {
        for (auto& sec : g_image->sections)
            if (sec.name == name) img.assign(static_cast<uint8_t*>(HostPtr(sec.va)), static_cast<uint8_t*>(HostPtr(sec.va)) + sec.vsize);
    } else {
        ReadGameFile(name, img);
    }
    uint32_t desc = EffectsDesc(img, name.c_str(), a[1]);
    if (a[3]) W32(a[3], desc);
    return 0;
}

// (this, image, size, location, descriptor out): the title loaded the image itself
HLE_STDCALL(IDirectSound_DownloadEffectsImage, 5) {
    std::vector<uint8_t> img(static_cast<uint8_t*>(HostPtr(a[1])), static_cast<uint8_t*>(HostPtr(a[1])) + a[2]);
    uint32_t desc = EffectsDesc(img, "from memory", a[3]);
    if (a[4]) W32(a[4], desc);
    return 0;
}
// (this, effect, offset, data, size): reads the effect's state when loaded
HLE_STDCALL(IDirectSound_GetEffectData, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (!a[3]) return 0;
    uint32_t state = EffectState(a[1], a[2], a[4]);
    if (state) std::memcpy(HostPtr(a[3]), HostPtr(state + a[2]), a[4]);
    else std::memset(HostPtr(a[3]), 0, a[4]);
    return 0;
}
// (effect, params, raw out): XAUDIOFXPARAMS writer (distortion, peak filter, reverb)
static uint32_t DspFraction(double x) {
    constexpr double kOne = 1 << 23;
    if (x >= 1) return 0x7FFFFFu;
    if (x <= -1) return 0x800000u;
    return x >= 0 ? uint32_t(x * kOne) : 0xFFFFFFu - uint32_t(-x * kOne);
}
static void WritePeakFilter(uint32_t at, uint32_t params) {
    float hz = F32(R32(params)), db = F32(R32(params + 4)), q = F32(R32(params + 8));
    if (!(hz > 0.0f) || !(q > 0.0f)) return;
    double w = 2.0 * std::numbers::pi * hz / audio::kRate;
    double gain = std::pow(10.0, db / 40.0);
    double alpha = std::sin(w) * std::sinh(0.5 / q);
    double scale = 0.5 / (1.0 + alpha / gain);
    double b1 = -2.0 * std::cos(w) * scale;
    const double c[5] = {(1.0 + alpha * gain) * scale, b1, (1.0 - alpha * gain) * scale, -b1, (alpha / gain - 1.0) * scale};
    for (uint32_t i = 0; i < 5; ++i) W32(at + i * 4, DspFraction(c[i]));
}
HLE_STDCALL(XAudioSetEffectData, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    enum EffectType : uint32_t { kDistortion = 4, kPeakFilter = 10, kReverb = 12 };
    constexpr uint32_t kEffectWords = 0x1C, kFilterBytes = 20, kDistortionBytes = 4 + 2 * kFilterBytes;
    if (!a[1]) return kInvalidCall;
    uint32_t type = R32(a[1]);
    if (type != kReverb && type != kPeakFilter && type != kDistortion) return kInvalidCall;
    uint32_t bytes = type == kDistortion ? kDistortionBytes : kFilterBytes;
    uint32_t state = EffectState(a[0], kEffectWords, bytes);
    if (!state) return kInvalidCall;
    if (type == kReverb) {
        float p[12];
        for (int i = 0; i < 12; ++i) p[i] = F32(R32(a[1] + 4 + i * 4));
        dsp::SetReverb(a[0], p);
        return 0;
    }
    if (type == kPeakFilter) {
        WritePeakFilter(state + kEffectWords, a[1] + 4);
    } else {
        W32(state + kEffectWords, DspFraction(F32(R32(a[1] + 4))));
        WritePeakFilter(state + kEffectWords + 4, a[1] + 8);
        WritePeakFilter(state + kEffectWords + 4 + kFilterBytes, a[1] + 20);
    }
    if (a[2]) {
        W32(a[2], type);
        std::memcpy(HostPtr(a[2] + 4), HostPtr(state + kEffectWords), bytes);
    }
    return 0;
}
HLE_STDCALL(IDirectSound_CommitEffectData, 1) { return 0; }
// (this, DSOUTPUTLEVELS out, reset peaks): 16 dwords of meters, silent
HLE_STDCALL(IDirectSound_GetOutputLevels, 3) {
    LOGR_FIRST(1, "dsound: GetOutputLevels has no meters");
    if (a[1]) std::memset(HostPtr(a[1]), 0, 64);
    return 0;
}

// buffers

HLE_STDCALL(DirectSoundCreateBuffer, 2) { return NewBuffer(a[0], a[1]); }
HLE_STDCALL(IDirectSound_CreateSoundBuffer, 4) { return NewBuffer(a[1], a[2]); }

#define BUFFER(name, nargs)                                 \
    static uint32_t buf_##name(Voice& v, const Args& a);    \
    HLE_STDCALL(IDirectSoundBuffer_##name, nargs) {         \
        std::lock_guard<std::recursive_mutex> lock(g_lock); \
        Voice* v = Find(a[0]);                              \
        return v ? buf_##name(*v, a) : 0x80004005u;         \
    }                                                       \
    static uint32_t buf_##name([[maybe_unused]] Voice& v, [[maybe_unused]] const Args& a)

BUFFER(Release, 1) {
    if (--v.refs > 0) return uint32_t(v.refs);
    if (v.owned) mem::FreeContiguous(v.owned);
    uint32_t obj = v.obj;
    g_voices.erase(obj);
    mem::FreeSystem(obj);
    return 0;
}
BUFFER(Unlock, 5) {
    // The guest writes directly to locked RAM, including reused ADPCM blocks.
    InvalidateAdpcm(v);
    return 0;
}
// Only the constructor's private buffers belong to the guest here. Keep normal
// unknown-object errors and never enter the guest while holding the mixer lock.
#define INIT_BUFFER(name, nargs)                                                                    \
    X86_EXTERN_FUNC(GUEST_ORIG(IDirectSoundBuffer_##name));                                         \
    static uint32_t buf_##name(Voice& v, const Args& a);                                             \
    HLE_STDCALL(IDirectSoundBuffer_##name, nargs) {                                                  \
        {                                                                                            \
            std::lock_guard<std::recursive_mutex> lock(g_lock);                                      \
            if (Voice* v = Find(a[0])) return buf_##name(*v, a);                                     \
        }                                                                                            \
        if (!device_init_depth) return 0x80004005u;                                                  \
        X86Context guest = ctx;                                                                      \
        GUEST_ORIG(IDirectSoundBuffer_##name)(guest, g_base);                                        \
        return guest.eax;                                                                            \
    }                                                                                                \
    static uint32_t buf_##name(Voice& v, const Args& a)

INIT_BUFFER(SetBufferData, 3) {
    g_stat_setdata++;
    InvalidateAdpcm(v);
    if (a[1] == v.data && a[2] == v.bytes) return 0;
    // the library frees its own memory, and makes it again for a size with no data
    if (v.owned && v.owned != a[1]) {
        mem::FreeContiguous(v.owned);
        v.owned = 0;
    }
    v.data = a[1];
    if (!a[1] && a[2]) v.data = v.owned = mem::AllocContiguous(a[2], 0, 0xFFFFFFFF, 4);
    v.bytes = v.play_len = v.loop_len = a[2];
    v.play_start = v.loop_start = 0;
    v.playing = false;
    v.pos = 0;
    ResetPlaybackClock(v, std::chrono::steady_clock::now());
    return 0;
}
INIT_BUFFER(Play, 4) {
    g_stat_plays++;
    auto now = std::chrono::steady_clock::now();
    if (!v.playing) {
        v.sync = (a[3] & 4) != 0 && !XDK_Voices_Shared;
        if (v.sync) v.pos = 0;  // held start forgets where the sound was stopped
        if (XDK_Listener_Unsent) v.spatial_state.Commit();
    }
    v.playing = true;
    v.looping = a[3] & 1;
    if ((a[3] & 2) && !XDK_MixBins_Mask) v.pos = 0;
    ResetEnvelopeForPlay(v);
    ResetPlaybackClock(v, now);
    return 0;
}
#undef INIT_BUFFER

// (this, reference time low, reference time high, flags): Play with a scheduled
// start time. Zero and elapsed timestamps play immediately. Future timestamps
// currently also play immediately. Flags share Play's low bits.
BUFFER(PlayEx, 4) {
    g_stat_plays++;
    auto now = std::chrono::steady_clock::now();
    v.playing = true;
    v.looping = a[3] & 1;
    if (a[3] & 2) v.pos = 0;
    v.sync = a[3] & 4;
    ResetEnvelopeForPlay(v);
    ResetPlaybackClock(v, now);
    return 0;
}
BUFFER(Stop, 1) {
    auto now = std::chrono::steady_clock::now();
    ResetPlaybackClock(v, now);
    StopBuffer(v);
    return 0;
}
// (this, time low, time high, flags): DSBSTOPEX_ENVELOPE (bit 0) triggers release envelope.
BUFFER(StopEx, 4) {
    if (a[3] & 1) {
        for (auto& e : v.eg) {
            if (e.active) StartEnvelopePhase(e, Voice::Envelope::Release);
        }
        if (v.eg[1].active && v.playing) return 0;
    }
    auto now = std::chrono::steady_clock::now();
    ResetPlaybackClock(v, now);
    StopBuffer(v);
    return 0;
}
// (this, mode): 1 pauses, 2 pauses until IDirectSound_SynchPlayback, 0 resumes.
// Wired from the guest's xtlid 0xB0057 entry, whose original code forwards the
// mode to the buffer's inner object; on a host buffer object that inner
// pointer is null and the guest code faults reading it.
BUFFER(Pause, 2) {
    if (!v.playing) return a[1];
    if (a[1] > 2) return kFail;
    auto now = std::chrono::steady_clock::now();
    ResetPlaybackClock(v, now);
    v.paused = a[1] == 1;
    v.sync = a[1] == 2;
    return 0;
}
// (this, start, length) in bytes, 0 length plays to the end. The loop becomes the whole region.
BUFFER(SetPlayRegion, 3) {
    if (!Fits(a[1], a[2], v.bytes)) return kInvalidCall;
    auto now = std::chrono::steady_clock::now();
    v.play_start = std::min(a[1], v.bytes);
    v.play_len = v.loop_len = a[2] ? a[2] : v.bytes - v.play_start;
    v.loop_start = 0;
    v.pos = 0;
    ResetPlaybackClock(v, now);
    InvalidateAdpcm(v);
    return 0;
}
BUFFER(SetLoopRegion, 3) {
    if (!Fits(a[1], a[2], v.play_len)) return kInvalidCall;
    bool whole = !a[2] && XDK_MixBins_Mask;  // 3911 forgets the start then
    v.loop_start = whole ? 0 : std::min(a[1], v.play_len);
    v.loop_len = a[2] ? a[2] : v.play_len - v.loop_start;
    return 0;
}
BUFFER(GetStatus, 2) {
    enum Status : uint32_t { kPlaying = 1, kPaused = 2, kLooping = 4 };
    uint32_t status = (v.paused || v.sync) ? kPaused : kPlaying;
    if (v.looping) status |= kLooping;
    W32(a[1], v.playing ? status : 0u);
    return 0;
}
BUFFER(GetCurrentPosition, 3) {
    auto now = std::chrono::steady_clock::now();
    double pos = GetCurrentExtrapolatedPos(v, now);
    if (audio_capture::Enabled()) audio_capture::Get().Control("position",v.obj,v.pos,pos,v.freq);
    uint32_t p = BytesOf(v, uint32_t(pos));
    if (a[1]) W32(a[1], p);
    if (a[2]) W32(a[2], WriteCursor(v, p));
    return 0;
}
BUFFER(SetCurrentPosition, 2) {
    auto now = std::chrono::steady_clock::now();
    if (v.playing && a[1] >= v.loop_start + v.loop_len) v.looping = false;
    uint32_t frames = FramesOf(v, a[1]);
    v.pos = frames;
    ResetPlaybackClock(v, now);
    return 0;
}
BUFFER(Lock, 8) {
    enum Flag : uint32_t { kFromWriteCursor = 1, kEntireBuffer = 2 };
    uint32_t off = (a[7] & kFromWriteCursor)
                       ? WriteCursor(v, BytesOf(v, uint32_t(GetCurrentExtrapolatedPos(v, std::chrono::steady_clock::now()))))
                       : a[1];
    uint32_t n = (a[7] & kEntireBuffer) ? v.bytes : a[2];
    if (audio_capture::Enabled()) audio_capture::Get().Control("lock",v.obj,v.pos,off,n);
    if (!v.bytes) return kFail;
    off %= v.bytes;
    uint32_t first = std::min(n, v.bytes - off);
    if (a[3]) W32(a[3], v.data + off);
    if (a[4]) W32(a[4], first);
    if (a[5]) W32(a[5], n > first ? v.data : 0);
    if (a[6]) W32(a[6], n > first ? n - first : 0);
    return 0;
}
BUFFER(SetVolume, 2) {
    v.volume_mb = int32_t(a[1]);
    v.volume = Db(v.volume_mb);
    return 0;
}
BUFFER(SetFrequency, 2) {
    auto now = std::chrono::steady_clock::now();
    if (audio_capture::Enabled()) audio_capture::Get().Control("frequency",v.obj,v.pos,GetCurrentExtrapolatedPos(v,now),a[1]);
    v.freq = a[1];
    v.pitch = FrequencyToPitch(a[1] ? a[1] : v.rate);
    v.has_pitch = false;
    return 0;
}
BUFFER(SetFilter, 2) { return ApplyFilterDesc(v, a[1]); }
BUFFER(SetEG, 2) { return ApplyEnvelopeDesc(v, a[1]); }
BUFFER(SetHeadroom, 2) {
    v.headroom_mb = int32_t(a[1]);
    v.headroom = Db(-v.headroom_mb);
    return 0;
}
BUFFER(SetMixBinVolumes, 2) {
    SetBinVolumes(v, a[1]);
    return 0;
}
BUFFER(SetMixBins, 2) {
    SetBins(v, a[1]);
    return 0;
}
BUFFER(SetMaxDistance, 3) {
    return v.spatial_state.Update(a[2], [&](auto& s) { s.maximum = F32(a[1]); });
}
BUFFER(SetMinDistance, 3) {
    return v.spatial_state.Update(a[2], [&](auto& s) { s.minimum = F32(a[1]); });
}
BUFFER(SetPosition, 5) {
    return v.spatial_state.Update(a[4], [&](auto& s) { s.position = VectorArgs(a); });
}
BUFFER(SetVelocity, 5) {
    return v.spatial_state.Update(a[4], [&](auto& s) { s.velocity = VectorArgs(a); });
}
BUFFER(SetRolloffFactor, 3) {
    return v.spatial_state.Update(a[2], [&](auto& s) { s.rolloff = F32(a[1]); });
}
BUFFER(SetDistanceFactor, 3) {
    return v.spatial_state.Update(a[2], [&](auto& s) { s.distance = F32(a[1]); });
}
BUFFER(SetDopplerFactor, 3) {
    return v.spatial_state.Update(a[2], [&](auto& s) { s.doppler = F32(a[1]); });
}
BUFFER(SetMode, 3) {
    return v.spatial_state.Update(a[2], [&](auto& s) { s.mode = a[1]; });
}
BUFFER(SetConeOrientation, 5) {
    return v.spatial_state.Update(a[4], [&](auto& s) { s.cone = VectorArgs(a); });
}
BUFFER(SetConeOutsideVolume, 3) {
    return v.spatial_state.Update(a[2], [&](auto& s) { s.outside_mb = int32_t(a[1]); });
}
BUFFER(SetConeAngles, 4) {
    return v.spatial_state.Update(a[3], [&](auto& s) {
        s.inside = a[1];
        s.outside = a[2];
    });
}
BUFFER(SetI3DL2Source, 3) { return 0; }
BUFFER(SetLFO, 2) { return ApplyLfoDesc(v, a[1]); }
BUFFER(SetNotificationPositions, 3) {
    constexpr uint32_t invalid = 0x80070057u;
    const uint32_t count = a[1], list = a[2];
    if (count > 32 || (count && (!list || list > UINT32_MAX - (8 * count - 1)))) return invalid;
    std::vector<Voice::Notification> next;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t p = list + 8 * i;
        if (!mem::IsCommitted(p) || !mem::IsCommitted(p + 7)) return invalid;
        uint32_t offset = R32(p);
        auto event = FromHandle(R32(p + 4));
        if ((offset != UINT32_MAX && offset >= v.bytes) || !event || event->type != ObjType::Event) return invalid;
        next.push_back({offset, event});
    }
    v.notifications.swap(next);
    return 0;
}
BUFFER(AddRef, 1) { return uint32_t(++v.refs); }
BUFFER(SetAllParameters, 3) {
    const uint32_t p = a[1];
    if (!p || p > UINT32_MAX - 0x3f || !mem::IsCommitted(p) || !mem::IsCommitted(p + 0x3f) || R32(p) < 0x40)
        return 0x80070057u;
    const bool extended = R32(p) >= 0x4c;
    if (extended && (p > UINT32_MAX - 0x4b || !mem::IsCommitted(p + 0x4b))) return 0x80070057u;
    return v.spatial_state.Update(a[2], [&](auto& s) {
        s.position = ReadVector(p + 0x04);
        s.velocity = ReadVector(p + 0x10);
        s.inside = R32(p + 0x1c);
        s.outside = R32(p + 0x20);
        s.cone = ReadVector(p + 0x24);
        s.outside_mb = int32_t(R32(p + 0x30));
        s.minimum = F32(R32(p + 0x34));
        s.maximum = F32(R32(p + 0x38));
        s.mode = R32(p + 0x3c);
        if (extended) {
            s.distance = F32(R32(p + 0x40));
            s.rolloff = F32(R32(p + 0x44));
            s.doppler = F32(R32(p + 0x48));
        }
    });
}
static uint32_t ApplyRolloffCurve(Voice& v, uint32_t points, uint32_t count, uint32_t apply) {
    std::vector<float> curve;
    for (uint32_t i = 0; points && i < std::min<uint32_t>(count, 64); ++i)
        curve.push_back(F32(R32(points + i * 4)));
    return v.spatial_state.Update(apply, [&](auto& s) { s.curve = curve; });
}
static uint32_t ApplyOutputBuffer(Voice& v, uint32_t output) {
    if (output && (!Find(output) || output == v.obj)) return 0x80070057u;
    v.output = output;
    return 0;
}
// (this, points, count, apply)
BUFFER(SetRolloffCurve, 4) { return ApplyRolloffCurve(v, a[1], a[2], a[3]); }
BUFFER(SetOutputBuffer, 2) { return ApplyOutputBuffer(v, a[1]); }
BUFFER(SetFormat, 2) {
    auto now = std::chrono::steady_clock::now();
    v.playing = false;
    v.pos = 0;
    ResetPlaybackClock(v, now);
    ReadFormat(v, a[1]);
    SetBins(v, 0);
    v.freq = 0;
    v.pitch = FrequencyToPitch(v.rate);
    v.has_pitch = false;
    InvalidateAdpcm(v);
    return 0;
}

// streams, the object carries the XDK's own vtable

static void InitStreamVoice(uint32_t desc, uint32_t obj) {
    Voice& v = g_voices[obj];
    v.obj = obj;
    v.stream = true;
    uint32_t flags = R32(desc);
    v.max_packets = std::max<uint32_t>(R32(desc + 4), 1);
    ReadFormat(v, R32(desc + 8));
    v.callback = R32(desc + 12);
    v.context = R32(desc + 16);
    SetBins(v, R32(desc + 20));
    v.mode = spatial::VoiceMode(flags);
    v.ears = (flags & kEarsFlags) != 0;
    v.mute_past_max = (flags & kMuteMaxFlag) != 0;
    v.headroom_mb = DefaultHeadroomMb(flags);
    v.headroom = Db(-v.headroom_mb);
}

static void LogNewStream(uint32_t desc, uint32_t obj) {
    Voice& v = g_voices[obj];
    g_stat_streams++;
    LOGI("dsound: stream #%llu obj=%08X tag=%X ch=%u rate=%u bits=%u align=%u maxpk=%u flags=%08X bins=%u cb=%08X", (unsigned long long)g_stat_streams, obj, v.tag, v.channels, v.rate, v.bits, v.align, v.max_packets, R32(desc), v.nbins, v.callback);
}

static uint32_t NewStream(uint32_t desc, uint32_t out) {
    if (!desc || !out) return 0x80070057u;
    XDK_REQUIRE("dsound", XDK_KEY(CDirectSoundStream_Vtable), XDK_KEY(CDirectSoundStream_Vtable2),
                XDK_DATA(DSound_StreamVtable), XDK_DATA(DSound_StreamVtable2));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    uint32_t obj = mem::AllocSystem(0x80);
    if (!obj) return 0x8007000Eu;
    std::memset(HostPtr(obj), 0, 0x80);
    W32(obj + XDK_CDirectSoundStream_Vtable, kStreamVtable);
    W32(obj + XDK_CDirectSoundStream_Vtable2, kStreamVtable2);
    InitStreamVoice(desc, obj);
    LogNewStream(desc, obj);
    W32(out, obj);
    return 0;
}

HLE_ABI_(hle_abi_DirectSoundCreateStream, hle_args_DirectSoundCreateStream, "DirectSoundCreateStream", ::hle::Map{},
         !hle_abi_DirectSoundCreateStream::map.mapped || hle_abi_DirectSoundCreateStream::map.n == 2)
HLE_ABI_(hle_abi_IDirectSound_CreateSoundStream, hle_args_IDirectSound_CreateSoundStream,
         "IDirectSound_CreateSoundStream", ::hle::Map{},
         !hle_abi_IDirectSound_CreateSoundStream::map.mapped ||
             hle_abi_IDirectSound_CreateSoundStream::map.n == 4)
X86_EXTERN_FUNC(GUEST_ORIG(DirectSoundCreateStream));
X86_EXTERN_FUNC(GUEST_ORIG(IDirectSound_CreateSoundStream));

// Stream creation runs the image's own creator: guest code the SDK does not HLE — XACT's voice setup, for
// one — works on the stream's control and voice subobjects, which only the original constructor builds.
// The host then attaches its mixing Voice to the guest's object, so the HLE'd stream methods still make
// sound. The guest body sets eax and pops its own arguments, so there is no kernel::Return after it (the
// HLE_WRAP convention). An image without the creator keeps the minimal host object above.
static void AttachGuestStream(uint32_t desc, uint32_t out) {
    uint32_t obj = out ? R32(out) : 0;
    if (!obj) return;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    InitStreamVoice(desc, obj);
    g_voices[obj].guest_stream = true;
    LogNewStream(desc, obj);
}

// (desc, out)
X86_FUNC(GUEST(DirectSoundCreateStream)) {
    hle_args_DirectSoundCreateStream args{ctx};
    uint32_t desc = args[0], out = args[1];
    if (!HAS(DirectSoundCreateStream)) {
        ::kernel::Return(ctx, NewStream(desc, out),
                         hle_abi_DirectSoundCreateStream::map.mapped ? hle_abi_DirectSoundCreateStream::map.pops : 2);
        return;
    }
    GUEST_ORIG(DirectSoundCreateStream)(ctx, base);
    if (ctx.eax == 0) AttachGuestStream(desc, out);
}

// (this, desc, out, outer)
X86_FUNC(GUEST(IDirectSound_CreateSoundStream)) {
    hle_args_IDirectSound_CreateSoundStream args{ctx};
    uint32_t desc = args[1], out = args[2];
    if (!HAS(IDirectSound_CreateSoundStream)) {
        ::kernel::Return(ctx, NewStream(desc, out),
                         hle_abi_IDirectSound_CreateSoundStream::map.mapped
                             ? hle_abi_IDirectSound_CreateSoundStream::map.pops
                             : 4);
        return;
    }
    GUEST_ORIG(IDirectSound_CreateSoundStream)(ctx, base);
    if (ctx.eax == 0) AttachGuestStream(desc, out);
}

#define STREAM(name, nargs)                                     \
    static uint32_t str_##name(Voice& v, const Args& a);        \
    HLE_STDCALL(CDirectSoundStream_##name, nargs) {             \
        uint32_t r;                                             \
        std::vector<Done> flushed;                              \
        {                                                       \
            std::lock_guard<std::recursive_mutex> lock(g_lock); \
            Voice* v = Find(a[0]);                              \
            r = v ? str_##name(*v, a) : 0x80004005u;            \
            flushed.swap(t_flushed);                            \
        }                                                       \
        Run(ctx, flushed);                                      \
        return r;                                               \
    }                                                           \
    static uint32_t str_##name([[maybe_unused]] Voice& v, [[maybe_unused]] const Args& a)

// the stream's callbacks still queued and those of its flushed packets, in order, go to the calling thread
static void FlushStream(Voice& v) {
    for (auto* batch : t_batches) {
        for (auto& d : *batch) {
            if (d.voice != v.obj || !d.callback) continue;
            t_flushed.push_back(d);
            d.callback = 0;
        }
    }
    if (!v.packets.empty()) v.packets.front().used = BytesOf(v, uint32_t(v.pos));
    for (auto& pk : v.packets) Complete(v, pk, kFlushed);
    v.packets.clear();
    v.pos = 0;
    for (auto it = g_done.begin(); it != g_done.end();) {
        if (it->voice != v.obj) {
            ++it;
            continue;
        }
        t_flushed.push_back(*it);
        it = g_done.erase(it);
    }
    Deactivate(v);
    v.faded = false;
    if (v.envelope2) {
        v.envelope2 = false;
        ResetEnvelopeForPlay(v);
    }
}

STREAM(AddRef, 1) { return uint32_t(++v.refs); }
STREAM(SetFormat, 2) {
    FlushStream(v);
    ReadFormat(v, a[1]);
    SetBins(v, 0);
    v.freq = 0;  // the XDK sets the pitch back to the new format's own rate
    v.pitch = FrequencyToPitch(v.rate);
    v.has_pitch = false;
    InvalidateAdpcm(v);
    return 0;
}
// Host AddRef/Release share a single guest reference. Only the guest can
// destroy its stream subobjects and return their storage to the XDK heap.
X86_EXTERN_FUNC(GUEST_ORIG(CDirectSoundStream_Release));
HLE_STDCALL(CDirectSoundStream_Release, 1) {
    std::vector<Done> flushed;
    bool guest;
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        Voice* v = Find(a[0]);
        if (!v) return 0x80004005u;
        if (--v->refs > 0) return uint32_t(v->refs);
        FlushStream(*v);
        uint32_t obj = v->obj;
        guest = v->guest_stream;
        for (auto& d : t_flushed) d.voice = 0;
        flushed.swap(t_flushed);
        g_voices.erase(obj);
        if (!guest) mem::FreeSystem(obj);
    }
    Run(ctx, flushed);
    if (guest && HAS(CDirectSoundStream_Release)) {
        X86Context release = ctx;
        GUEST_ORIG(CDirectSoundStream_Release)(release, g_base);
        return release.eax;
    }
    return 0;
}
STREAM(GetInfo, 2) {
    uint32_t info = a[1];
    uint32_t block = v.tag == 0x69 ? 36u * v.channels : v.align;
    W32(info, XDK_MixBins_Mask ? 0x15u : 5u);  // fixed sample size, fixed alignment, lookahead
    W32(info + 4, block);
    W32(info + 8, 0);
    W32(info + 12, v.tag == 0x69 ? 2u * block : 64u * block);
    return 0;
}
STREAM(GetStatus, 2) {
    g_stat_getstatus++;
    // XMEDIASTATUS_ACCEPT_INPUT is independent of the DirectSound playback state.
    constexpr uint32_t playing = 0x10000, paused = 0x20000, starved = 0x40000, envelope_complete = 0x80000;
    uint32_t status = v.packets.size() < v.max_packets ? 1u : 0u;
    if (v.active) {
        if (v.packets.empty()) status |= paused | starved;
        else if (v.paused || v.sync) status |= paused;
        else status |= playing;
    }
    if (v.eg[1].active && v.eg[1].phase == Voice::Envelope::Done) status |= envelope_complete;
    W32(a[1], status);
    return 0;
}
STREAM(Process, 3) {
    uint32_t in = a[1];
    if (!in) return 0;
    Packet pk{R32(in), R32(in + 4), R32(in + 8), R32(in + 12), R32(in + 16)};
    g_stat_process++;
    g_stat_process_bytes += pk.size;
    LOG_FIRST(24, "dsound: process #%llu obj=%08X data=%08X size=%u tag=%X ch=%u rate=%u queued=%u", (unsigned long long)g_stat_process, v.obj, pk.data, pk.size, v.tag, v.channels, v.rate, unsigned(v.packets.size()) + 1);
    if (pk.completed_ptr) W32(pk.completed_ptr, 0);
    if (pk.status_ptr) W32(pk.status_ptr, kPacketPending);
    if (v.envelope2 && v.eg[1].phase == Voice::Envelope::Done) {
        v.packets.push_back(pk);
        return 0;
    }
    if (v.faded && !v.envelope2 && v.eg[1].phase != Voice::Envelope::Done) FlushStream(v);
    if (!v.active && v.eg[1].phase == Voice::Envelope::Done) ResetEnvelopeForPlay(v);
    if (v.tag == 0x69) InvalidateAdpcm(v);  // packet storage can be recycled after completion
    v.packets.push_back(pk);
    v.active = true;
    v.ending = false;
    return 0;
}
STREAM(Discontinuity, 1) {
    if (!v.packets.empty()) v.ending = true;
    else if (v.active) FlushStream(v);
    return 0;
}
STREAM(Flush, 1) {
    FlushStream(v);
    return 0;
}
STREAM(FlushEx, 4) {
    const uint32_t flags = a[3];
    if (flags && !v.active) return 0;
    if ((flags & 6) && v.eg[1].active) {
        v.envelope2 = (flags & 4) != 0;
        for (auto& e : v.eg)
            if (e.active) StartEnvelopePhase(e, Voice::Envelope::Release);
        return 0;
    }
    FlushStream(v);
    return 0;
}
STREAM(Pause, 2) {
    v.paused = a[1] == 1;
    v.sync = a[1] == 2;
    return 0;
}
STREAM(PauseEx, 4) {
    v.paused = a[3] == 1;
    v.sync = a[3] == 2;
    return 0;
}
STREAM(SetVolume, 2) {
    v.volume_mb = int32_t(a[1]);
    v.volume = Db(v.volume_mb);
    return 0;
}
STREAM(SetFrequency, 2) {
    v.freq = a[1];
    v.pitch = FrequencyToPitch(a[1] ? a[1] : v.rate);
    v.has_pitch = false;
    return 0;
}
STREAM(SetFilter, 2) { return ApplyFilterDesc(v, a[1]); }
HLE_STDCALL(IDirectSoundStream_SetEG, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(a[0]);
    return v ? ApplyEnvelopeDesc(*v, a[1]) : 0x80004005u;
}
STREAM(SetHeadroom, 2) {
    v.headroom_mb = int32_t(a[1]);
    v.headroom = Db(-v.headroom_mb);
    return 0;
}
STREAM(SetMixBinVolumes, 2) {
    SetBinVolumes(v, a[1]);
    return 0;
}
STREAM(SetMixBins, 2) {
    SetBins(v, a[1]);
    return 0;
}
STREAM(SetMaxDistance, 3) { return buf_SetMaxDistance(v, a); }
STREAM(SetMinDistance, 3) { return buf_SetMinDistance(v, a); }
STREAM(SetPosition, 5) { return buf_SetPosition(v, a); }
STREAM(SetVelocity, 5) { return buf_SetVelocity(v, a); }
STREAM(SetRolloffFactor, 3) { return buf_SetRolloffFactor(v, a); }
STREAM(SetDistanceFactor, 3) { return buf_SetDistanceFactor(v, a); }
STREAM(SetDopplerFactor, 3) { return buf_SetDopplerFactor(v, a); }
STREAM(SetMode, 3) { return buf_SetMode(v, a); }
STREAM(SetConeOrientation, 5) { return buf_SetConeOrientation(v, a); }
STREAM(SetConeOutsideVolume, 3) { return buf_SetConeOutsideVolume(v, a); }
STREAM(SetConeAngles, 4) { return buf_SetConeAngles(v, a); }
STREAM(SetAllParameters, 3) { return buf_SetAllParameters(v, a); }
STREAM(SetI3DL2Source, 3) { return buf_SetI3DL2Source(v, a); }
STREAM(SetLFO, 2) { return ApplyLfoDesc(v, a[1]); }
STREAM(SetOutputBuffer, 2) { return ApplyOutputBuffer(v, a[1]); }
STREAM(SetRolloffCurve, 4) { return ApplyRolloffCurve(v, a[1], a[2], a[3]); }

namespace dsound {
uint32_t Use3DVoiceData(uint32_t obj, bool enabled) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v) return 0x80070057u;
    v->mode.use_data = v->mode.has_data && enabled;
    if (!v->mode.use_data) v->bus = {};
    LOG_FIRST(8, "dsound: voice %08X precomputed 3D=%d", obj, int(v->mode.use_data));
    return 0;
}
uint32_t Set3DVoiceData(uint32_t obj, uint32_t data, uint32_t sourceMode) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v || !data) return 0x80070057u;
    // Same mask/field contract as the guest at 0026BA2C and the Windows SDK.
    static constexpr uint8_t first[8] = {1, 2, 3, 5, 7, 9, 10, 12};
    static constexpr uint8_t count[8] = {1, 1, 2, 2, 2, 1, 2, 2};
    uint32_t flags = R32(data);
    if (!v->mode.has_data) flags &= 0x40u;
    if (sourceMode <= 2 && v->mode.has_data) {
        v->stored_2d = sourceMode == 2;
        if (v->stored_2d) v->bus = {};
    }
    if (flags & 4) v->has_front_rear = true;
    if (flags & 0xFF) v->voice_data[0] = flags;
    // XDK 5849 0027242F and 0026F20E: signed degrees. The first
    // row is the left ear for positive azimuth, the right for negative.
    if ((flags & 0x40) && v->mode.has_data && g_hrtf.HasFull()) {
        const float side = F32(R32(data + 40)), up = F32(R32(data + 44));
        v->ear_pair = g_hrtf.Pair(std::fabs(side), up, false, false);
        v->swap_ears = side < 0;
    }
    for (uint32_t bit = 0; bit < 8; bit++)
        if (flags & (1u << bit))
            for (uint32_t k = first[bit]; k < first[bit] + count[bit]; k++) v->voice_data[k] = R32(data + 4*k);
    return 0;
}
uint32_t GetVoiceProperties(uint32_t obj, uint32_t out) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v || !out) return 0x80070057u;
    uint32_t voices = (std::max<uint32_t>(v->channels, 1) - 1) / 2 + 1;
    uint32_t n = v->nbins ? v->nbins : std::min<uint32_t>(voices * 2, 6);
    uint32_t capped = std::min<uint32_t>(n, 8);
    // Register quantization: 12 bits in 1/64 dB steps.
    auto slot_mb = [&](uint32_t bin) {
        int32_t mb = SlotVolumeMb(*v, *v, bin & 31);
        if (mb >= 0) return mb;
        uint32_t down = std::min<uint32_t>(uint32_t(-mb) * 64 / 100, 0xFFFu);
        return -int32_t(down * 100 / 64);
    };
    W32(out, capped);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t bin = v->nbins ? v->bin[i] : i;
        W32(out + 4 + i*8, i < capped ? bin : 0xFFFFFFFFu);
        W32(out + 8 + i*8, i < capped ? uint32_t(slot_mb(bin)) : uint32_t(-10000));
    }
    int32_t pitch = v->has_pitch ? v->pitch : (v->freq ? FrequencyToPitch(v->freq) : FrequencyToPitch(v->rate));
    W32(out + 0x44, uint32_t(std::clamp(pitch, -0x7FFF, 0x1FFF)));
    static constexpr uint8_t data[5] = {1, 2, 9, 7, 8};
    for (uint32_t i = 0; i < 5; i++) W32(out + 0x48 + i*4, v->mode.use_data ? v->voice_data[data[i]] : 0);
    return 0;
}
HLE_STDCALL(IDirectSoundBuffer_GetVoiceProperties, 2) { return dsound::GetVoiceProperties(a[0], a[1]); }
HLE_STDCALL(CDirectSoundStream_GetVoiceProperties, 2) { return dsound::GetVoiceProperties(a[0], a[1]); }
HLE_STDCALL(IDirectSoundBuffer_Set3DVoiceData, 2) { return dsound::Set3DVoiceData(a[0], a[1]); }
HLE_STDCALL(CDirectSoundStream_Set3DVoiceData, 2) { return dsound::Set3DVoiceData(a[0], a[1]); }
HLE_STDCALL(IDirectSoundBuffer_Use3DVoiceData, 2) { return dsound::Use3DVoiceData(a[0], a[1] != 0); }
HLE_STDCALL(CDirectSoundStream_Use3DVoiceData, 2) { return dsound::Use3DVoiceData(a[0], a[1] != 0); }
uint32_t SetPitch(uint32_t obj, int32_t pitch) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v) return 0x80004005u;

    // Original 26B5B1 stores pitch in 1/4096-octave steps relative to 48000 Hz.
    constexpr uint32_t base_rate = 48000;
    v->pitch = std::clamp(pitch, -0x7FFF, 0x1FFF);
    v->has_pitch = true;
    v->freq = uint32_t(std::lround(double(base_rate) * std::exp2(double(v->pitch) / 4096.0)));
    return 0;
}
HLE_STDCALL(CDirectSoundStream_SetPitch, 2) { return SetPitch(a[0], int32_t(a[1])); }
HLE_STDCALL(IDirectSoundBuffer_SetPitch, 2) { return SetPitch(a[0], int32_t(a[1])); }
HLE_STDCALL(IDirectSoundStream_SetPitch, 2) { return SetPitch(a[0], int32_t(a[1])); }
uint32_t SetLFO(uint32_t obj, uint32_t desc) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    return v ? ApplyLfoDesc(*v, desc) : 0x80070057u;
}
uint32_t CreateStream(uint32_t desc, uint32_t out) {
    return NewStream(desc, out);
}
uint32_t SetRolloffCurve(uint32_t obj, uint32_t points, uint32_t count, uint32_t apply) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    return v ? ApplyRolloffCurve(*v, points, count, apply) : 0x80004005u;
}
uint32_t SetOutputBuffer(uint32_t obj, uint32_t output) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    return v ? ApplyOutputBuffer(*v, output) : 0x80004005u;
}
void RegisterGameHook(uint32_t va) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (std::find(g_game_hooks.begin(), g_game_hooks.end(), va) == g_game_hooks.end()) {
        g_game_hooks.push_back(va);
    }
}
}  // namespace dsound

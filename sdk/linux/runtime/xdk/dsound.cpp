#include "audio/dsound_spatial.h"
#include "audio/dsound_voice.h"
// DirectSound (XDK 5849) on a host software mixer. Buffers and streams are read from guest memory as they play.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <vector>

#include "audio/audio.h"
#include "audio/capture.h"
#include "audio/pull_timing.h"
#include "core/video_trace.h"
#include "xbe/xbe.h"
#include "xdk/hle.h"
#include "xdk/layout.h"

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
namespace {

constexpr uint32_t kStreamVtable = SYM(DSound_StreamVtable);  // CDirectSoundStream XMediaObject vtable
constexpr uint32_t kStreamVtable2 = SYM(DSound_StreamVtable2);
constexpr uint32_t kPacketPending = 0x8000000A, kFlushed = 0x80004004;  // E_PENDING, E_ABORT

struct Packet {
    uint32_t data, size, completed_ptr, status_ptr, context;
    uint32_t used = 0;
};

namespace spatial = dsound::spatial;

struct Voice {
    uint32_t obj = 0;
    bool stream = false;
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
    // stream
    uint32_t max_packets = 1, callback = 0, context = 0;
    std::deque<Packet> packets;
    // levels
    float volume = 1, headroom = 1;
    uint8_t nbins = 0, bin[8] = {};
    int32_t bin_mb[32] = {};  // by mix bin
    spatial::Settings<spatial::Source> spatial_state;
    uint32_t output = 0;  // submix buffer, if any
    bool use_data = false;
    uint32_t voice_data[14] = {};  // DS3DVOICEDATA, same masked dwords as the guest
    bool is3d = false;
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
    // DLS2 2-pole Chamberlin SVF filter
    struct Filter {
        bool active = false;
        int16_t fc = 0;      // 4.12 fixed-point log2(2*sin(pi*f/48000))
        float q = 0.707f;    // damping 1/Q
        float low[2] = {};
        float band[2] = {};
    } filter;
    // ADPCM block cache
    int64_t block = -1;
    int16_t decoded[65 * 8];
};

struct Done {
    uint32_t voice, callback, context, packet_context, status;
};

std::recursive_mutex g_lock;
std::map<uint32_t, Voice> g_voices;
spatial::Settings<spatial::Listener> g_listener;
// Completed packets' callbacks, run as the XDK runs them: in DirectSoundDoWork on the title's thread, so they never
// overlap the title's own stream code. A stream flushed or released runs its own at once, before it is gone.
std::deque<Done> g_done;
std::condition_variable_any g_done_cv;
thread_local std::vector<Done> t_flushed;  // run by the STREAM call that flushed them, once g_lock is let go
std::atomic<int64_t> g_pumped{0};          // the last DirectSoundDoWork, steady ms
bool g_started = false;
uint32_t g_ds = 0;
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
    c = std::min<int>(c, v.channels - 1);
    const uint8_t* p = static_cast<const uint8_t*>(HostPtr(data));
    if (v.tag == 0x69) {
        int64_t at = int64_t(data) + int64_t(f / 64) * 36 * v.channels;
        if (at != v.block) {
            DecodeBlock(static_cast<const uint8_t*>(HostPtr(uint32_t(at))), std::min<int>(v.channels, 8), v.decoded);
            v.block = at;
        }
        return v.decoded[(f % 64) * v.channels + c] / 32768.0f;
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
            float x = Db(route->bin_mb[b]) * v.volume * v.headroom *
                      (route != &v ? route->volume : 1.0f) * (b == 2 ? 0.707f : 1.0f);
            // The game's XACT 3D pass already calculated these mB gains.
            // Match the newer SDK's DataPlace/BinScale, within this stereo mixer.
            if (v.use_data) {
                x *= Db(int32_t(v.voice_data[1])) * Db(int32_t(v.voice_data[2]));
                if (b == 2) x *= Db(int32_t(v.voice_data[6]));
                else if (b == 6 || b == 7) x *= Db(int32_t(v.voice_data[5]));
                else if (b == 8 || b == 9) x = 0;  // back crosstalk pair is silent on stereo
            }
            // even bins are left, odd right, 2 is the centre
            if (!speakers || b == 2 || !(b & 1)) g[c][0] = std::max(g[c][0], x);
            if (!speakers || b == 2 || (b & 1)) g[c][1] = std::max(g[c][1], x);
        }
    }
    // A non-spatial voice can feed a 3D mix-in buffer. Apply that stage
    // to each input before summing, even when the mix-in has no PCM itself.
    float pitch = 1;
    auto apply = [&](const Voice& stage) {
        if (!stage.is3d || stage.use_data) return;
        const auto mix = spatial::Calculate(g_listener.current, stage.spatial_state.current);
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
    // Cancel the unplayed remainder via the usual mixer completion queue.
    CompletePlayedPackets(v);
    if (!v.packets.empty()) v.packets.front().used = BytesOf(v, uint32_t(v.pos));
    for (auto& pk : v.packets) Complete(v, pk, kFlushed);
    v.packets.clear();
    v.pos = 0;
    v.block = -1;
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
    v.filter.low[0] = v.filter.low[1] = 0.0f;
    v.filter.band[0] = v.filter.band[1] = 0.0f;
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
        return 0;
    }
    if (mode != 1) {
        LOG_FIRST(4, "dsound: unsupported filter mode %u (bypassing)", mode);
        v.filter.active = false;
        return 0;
    }
    v.filter.fc = static_cast<int16_t>(R32(desc + 0x04) & 0xFFFFu);
    const uint16_t q_raw = static_cast<uint16_t>(R32(desc + 0x08) & 0xFFFFu);
    v.filter.q = q_raw ? std::clamp(float(q_raw) / 65535.0f, 0.05f, 1.5f) : 0.707f;
    v.filter.active = true;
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
    for (auto& n : v.notifications)
        if (n.offset == UINT32_MAX) SetEvent(*n.event);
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

void Render(float* out, uint32_t frames) {
    std::memset(out, 0, frames * 2 * sizeof(float));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto now = std::chrono::steady_clock::now();
    auto* capture = audio_capture::Enabled() ? &audio_capture::Get() : nullptr;
    if (capture) { capture->count = frames; capture->source.resize(frames*2); }
    for (auto& [obj, v] : g_voices) {
        if (v.paused || v.sync || (v.stream ? !v.active : !v.playing)) continue;
        float g[2][2];
        const float doppler = Levels(v, g);
        if (capture) { capture->Voice(v,g); std::fill(capture->source.begin(),capture->source.end(),0.f); }
        uint32_t base = v.data + v.play_start;
        const double base_step = double(v.freq ? v.freq : v.rate) * doppler / audio::kRate;
        double last_step = base_step;
        double rendered_samples = 0;
        for (uint32_t i = 0; i < frames; i++) {
            const float multi_val = v.eg[0].active ? StepEnvelope(v.eg[0]) : 0.0f;
            const float amp_gain = v.eg[1].active ? StepEnvelope(v.eg[1]) : 1.0f;
            if (v.eg[1].active && v.eg[1].phase == Voice::Envelope::Done) {
                if (v.stream) {
                    FinishStreamEnvelope(v);
                } else {
                    StopBuffer(v);
                    v.pos = 0;
                }
                break;
            }
            const double pitch_mod = (v.eg[0].active && v.eg[0].pitch_scale != 0)
                ? std::exp2(double(v.eg[0].pitch_scale) / 128.0 * double(multi_val))
                : 1.0;
            const double step = base_step * pitch_mod;
            uint32_t f = uint32_t(v.pos);
            float a, b, a1, b1;  // this frame and the next, interpolated between
            if (v.stream) {
                CompletePlayedPackets(v);
                f = uint32_t(v.pos);
                if (v.packets.empty()) {
                    v.pos = 0;
                    if (v.ending) Deactivate(v);
                    break;
                }
                Packet& pk = v.packets.front();
                a = Sample(v, pk.data, f, 0);
                b = Sample(v, pk.data, f, 1);
                if (f + 1 < FramesOf(v, pk.size)) {
                    a1 = Sample(v, pk.data, f + 1, 0);
                    b1 = Sample(v, pk.data, f + 1, 1);
                } else if (v.packets.size() > 1) {
                    a1 = Sample(v, v.packets[1].data, 0, 0);
                    b1 = Sample(v, v.packets[1].data, 0, 1);
                } else {
                    a1 = a;
                    b1 = b;
                }
            } else {
                uint32_t start = v.looping ? FramesOf(v, v.loop_start) : 0;
                uint32_t end = FramesOf(v, v.looping ? v.loop_start + v.loop_len : v.play_len);
                if (f >= end) {
                    if (!v.looping || end <= start) {
                        StopBuffer(v);
                        v.pos = 0;
                        break;
                    }
                    v.pos = start + std::fmod(v.pos - start, double(end - start));
                    f = uint32_t(v.pos);
                }
                if (!v.data) break;
                a = Sample(v, base, f, 0);
                b = Sample(v, base, f, 1);
                uint32_t next = f + 1 < end ? f + 1 : v.looping ? start : f;
                a1 = Sample(v, base, next, 0);
                b1 = Sample(v, base, next, 1);
            }
            float t = float(v.pos - f);
            a += (a1 - a) * t;
            b += (b1 - b) * t;
            if (v.filter.active || (v.eg[0].active && v.eg[0].filter_cutoff != 0)) {
                const float env_fc = v.eg[0].active ? (float(v.eg[0].filter_cutoff) * 32.0f * multi_val) : 0.0f;
                const float f_coeff = std::exp2((float(v.filter.fc) + env_fc) / 4096.0f) * (48000.0f / float(audio::kRate));
                a = StepSvf(v.filter, 0, a, f_coeff);
                b = StepSvf(v.filter, 1, b, f_coeff);
            }
            a *= amp_gain;
            b *= amp_gain;
            if (capture) { capture->source[i*2]=a; capture->source[i*2+1]=b; }
            out[i * 2] += a * g[0][0] + b * g[1][0];
            out[i * 2 + 1] += a * g[0][1] + b * g[1][1];
            if (!v.notifications.empty()) NotifyPlayback(v, step);
            v.pos += step;
            last_step = step;
            rendered_samples += step;
        }
        if (v.stream) {
            // Complete the last packet even when the pull ends exactly on its boundary.
            CompletePlayedPackets(v);
            if (v.packets.empty()) {
                v.pos = 0;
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
    if (capture) capture->Write("premix",out);
    for (uint32_t i = 0; i < frames * 2; i++) out[i] = std::clamp(out[i], -1.0f, 1.0f);
    if (capture) capture->Write("mixer",out);
    // Mixer-side proof: peak of what was just mixed, plus a throttled census.
    for (uint32_t i = 0; i < frames * 2; i++) g_stat_peak = std::max(g_stat_peak, std::fabs(out[i]));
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
    audio::StartOutput(Render);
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
    if (v.tag != 1 && v.tag != 0x69) LOG_FIRST(8, "dsound: format tag %X not supported", v.tag);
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
float DefaultHeadroom(uint32_t flags) { return flags & 0x382010 ? 1.0f : Db(-600); }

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
    v.is3d = flags & 0x10;  // DSBCAPS_CTRL3D
    v.headroom = DefaultHeadroom(flags);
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
        SYM(DirectSoundCreate), SYM(IDirectSound_Release), SYM(DirectSoundUseFullHRTF), SYM(DirectSoundUseLightHRTF),
        SYM(IDirectSound_GetSpeakerConfig),
        SYM(IDirectSound_SetEffectData), SYM(IDirectSound_EnableHeadphones), SYM(IDirectSound_SetMixBinHeadroom),
        SYM(IDirectSound_CommitDeferredSettings), SYM(IDirectSound_SetDopplerFactor), SYM(IDirectSound_SetRolloffFactor),
        SYM(IDirectSound_SetDistanceFactor), SYM(IDirectSound_SetVelocity), SYM(IDirectSound_SetI3DL2Listener),
        SYM(IDirectSound_SetPosition), SYM(IDirectSound_SetOrientation), SYM(IDirectSound_SynchPlayback), SYM(DirectSoundDoWork),
        SYM(IDirectSound_DownloadEffectsImage), SYM(IDirectSound_GetEffectData), SYM(IDirectSound_CommitEffectData),
        SYM(IDirectSound_GetOutputLevels), SYM(IDirectSoundBuffer_SetPlayRegion), SYM(IDirectSoundBuffer_SetAllParameters),
        SYM(IDirectSoundBuffer_SetFormat), SYM(IDirectSoundBuffer_SetOutputBuffer), SYM(IDirectSoundBuffer_SetRolloffCurve),
        SYM(IDirectSoundBuffer_StopEx),
        SYM(XAudioDownloadEffectsImage), SYM(DirectSoundCreateBuffer), SYM(IDirectSound_CreateSoundBuffer),
        SYM(IDirectSoundBuffer_Release), SYM(IDirectSoundBuffer_Unlock), SYM(IDirectSoundBuffer_SetBufferData),
        SYM(IDirectSoundBuffer_Play), SYM(IDirectSoundBuffer_PlayEx), SYM(IDirectSoundBuffer_Stop), SYM(IDirectSoundBuffer_Pause), SYM(IDirectSoundBuffer_SetLoopRegion),
        SYM(IDirectSoundBuffer_GetStatus), SYM(IDirectSoundBuffer_GetCurrentPosition), SYM(IDirectSoundBuffer_SetCurrentPosition),
        SYM(IDirectSoundBuffer_Lock), SYM(IDirectSoundBuffer_SetVolume), SYM(IDirectSoundBuffer_SetFrequency),
        SYM(IDirectSoundBuffer_SetFilter), SYM(IDirectSoundBuffer_SetEG), SYM(IDirectSoundBuffer_SetHeadroom), SYM(IDirectSoundBuffer_SetMixBinVolumes),
        SYM(IDirectSoundBuffer_SetMixBins), SYM(IDirectSoundBuffer_SetMaxDistance), SYM(IDirectSoundBuffer_SetMinDistance),
        SYM(IDirectSoundBuffer_SetPosition), SYM(IDirectSoundBuffer_SetVelocity), SYM(IDirectSoundBuffer_SetI3DL2Source),
        SYM(DirectSoundCreateStream), SYM(CDirectSoundStream_AddRef), SYM(CDirectSoundStream_SetFormat),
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

HLE_STDCALL(DirectSoundCreate, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    if (!g_ds) {
        AuditExports();
        g_ds = mem::AllocSystem(0x40);
        std::memset(HostPtr(g_ds), 0, 0x40);
    }
    W32(a[1], g_ds);
    return 0;
}
HLE_STDCALL(IDirectSound_Release, 1) { return 0; }
// DirectSoundUseFullHRTF runs its original body: it installs the guest 3D math table.
HLE_STDCALL(DirectSoundUseLightHRTF, 0) { return 0; }
HLE_STDCALL(IDirectSound_GetSpeakerConfig, 2) {
    W32(a[1], 0);  // DSSPEAKER_STEREO
    return 0;
}
HLE_STDCALL(IDirectSound_SetEffectData, 6) { return 0; }
HLE_STDCALL(IDirectSound_EnableHeadphones, 2) { return 0; }
HLE_STDCALL(IDirectSound_SetMixBinHeadroom, 3) { return 0; }
static spatial::Vec ReadVector(uint32_t addr) {
    return {F32(R32(addr)), F32(R32(addr + 4)), F32(R32(addr + 8))};
}

static spatial::Vec VectorArgs(const auto& a, int first = 1) {
    return {F32(a[first]), F32(a[first + 1]), F32(a[first + 2])};
}

HLE_STDCALL(IDirectSound_CommitDeferredSettings, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_listener.Commit();
    for (auto& [obj, voice] : g_voices) voice.spatial_state.Commit();
    return 0;
}
HLE_STDCALL(IDirectSound_SetI3DL2Listener, 3) { return 0; }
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

// Effects run on the console's DSP and are not reproduced.
// the descriptor keeps the image's effect list so the title finds its indices, every segment points at zeroed memory
static uint32_t EffectsDesc(const std::vector<uint8_t>& img, const char* name) {
    XDK_REQUIRE("dsound", XDK_KEY(EffectsImage_Skip0), XDK_KEY(EffectsImage_Skip1), XDK_KEY(EffectsImage_Desc));
    auto u32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= img.size()) std::memcpy(&v, &img[o], 4); return v; };
    size_t t = XDK_EffectsImage_Desc + size_t(u32(XDK_EffectsImage_Skip0) + u32(XDK_EffectsImage_Skip1)) * 4;
    uint32_t count = std::min<uint32_t>(u32(t), 64);
    LOGI("dsound: effects image %s, %u effects", name, count);
    uint32_t desc = mem::AllocSystem(8 + std::max(count, 1u) * 32);
    W32(desc, count);
    W32(desc + 4, u32(t + 4));
    for (uint32_t i = 0; i < count; i++) {
        size_t m = t + 8 + i * 32;
        uint32_t d = desc + 8 + i * 32;
        for (int k = 0; k < 4; k++) {
            uint32_t size = u32(m + k * 8 + 4);
            uint32_t seg = mem::AllocSystem(std::max(size, 0x40u));
            std::memset(HostPtr(seg), 0, std::max(size, 0x40u));
            W32(d + k * 8, seg);
            W32(d + k * 8 + 4, size);
        }
    }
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
    uint32_t desc = EffectsDesc(img, name.c_str());
    if (a[3]) W32(a[3], desc);
    return 0;
}

// (this, image, size, location, descriptor out): the title loaded the image itself
HLE_STDCALL(IDirectSound_DownloadEffectsImage, 5) {
    std::vector<uint8_t> img(static_cast<uint8_t*>(HostPtr(a[1])), static_cast<uint8_t*>(HostPtr(a[1])) + a[2]);
    uint32_t desc = EffectsDesc(img, "from memory");
    if (a[4]) W32(a[4], desc);
    return 0;
}
// (this, effect, offset, data, size): SetEffectData keeps nothing, so effect memory reads as zero
HLE_STDCALL(IDirectSound_GetEffectData, 5) {
    if (a[3]) std::memset(HostPtr(a[3]), 0, a[4]);
    return 0;
}
HLE_STDCALL(IDirectSound_CommitEffectData, 1) { return 0; }
// (this, DSOUTPUTLEVELS out, reset peaks): 16 dwords of meters, silent
HLE_STDCALL(IDirectSound_GetOutputLevels, 3) {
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
    v.block = -1;
    return 0;
}
BUFFER(SetBufferData, 3) {
    g_stat_setdata++;
    v.block = -1;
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
    v.pos = 0;
    ResetPlaybackClock(v, std::chrono::steady_clock::now());
    return 0;
}
BUFFER(Play, 4) {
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
// (this, reference time low, reference time high, flags): Play with a scheduled
// start time. The game passes time 0 (play now); a future time plays now too,
// the scheduling offset is not reproduced. Flags share Play's low bits.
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
    auto now = std::chrono::steady_clock::now();
    ResetPlaybackClock(v, now);
    v.paused = a[1] == 1;
    v.sync = a[1] == 2;
    return 0;
}
// (this, start, length) in bytes, 0 length plays to the end. The loop becomes the whole region.
BUFFER(SetPlayRegion, 3) {
    if (a[1] > v.bytes || a[2] > v.bytes - a[1]) return 0x88780032u;  // DSERR_INVALIDCALL
    auto now = std::chrono::steady_clock::now();
    v.play_start = a[1];
    v.play_len = v.loop_len = a[2] ? a[2] : v.bytes - a[1];
    v.loop_start = 0;
    v.pos = 0;
    ResetPlaybackClock(v, now);
    v.block = -1;
    return 0;
}
BUFFER(SetLoopRegion, 3) {
    if (a[1] > v.play_len || a[2] > v.play_len - a[1]) return 0x88780032u;
    v.loop_start = a[1];
    v.loop_len = a[2] ? a[2] : v.play_len - a[1];
    return 0;
}
BUFFER(GetStatus, 2) {
    W32(a[1], (v.playing ? 1u : 0u) | (v.playing && v.looping ? 4u : 0u));  // DSBSTATUS_PLAYING, DSBSTATUS_LOOPING
    return 0;
}
BUFFER(GetCurrentPosition, 3) {
    auto now = std::chrono::steady_clock::now();
    double pos = GetCurrentExtrapolatedPos(v, now);
    if (audio_capture::Enabled()) audio_capture::Get().Control("position",v.obj,v.pos,pos,v.freq);
    uint32_t p = BytesOf(v, uint32_t(pos));
    if (a[1]) W32(a[1], p);
    if (a[2]) W32(a[2], v.play_len ? (p + BytesOf(v, 64 * 4)) % v.play_len : 0);
    return 0;
}
BUFFER(SetCurrentPosition, 2) {
    auto now = std::chrono::steady_clock::now();
    uint32_t frames = FramesOf(v, a[1]);
    v.pos = frames;
    ResetPlaybackClock(v, now);
    return 0;
}
BUFFER(Lock, 8) {
    uint32_t off = a[1], n = a[2];
    if (audio_capture::Enabled()) audio_capture::Get().Control("lock",v.obj,v.pos,off,n);
    if (a[7] & 1) n = v.bytes;  // DSBLOCK_ENTIREBUFFER
    if (!v.bytes) return 0x80004005u;  // E_FAIL
    off %= v.bytes;
    uint32_t first = std::min(n, v.bytes - off);
    W32(a[3], v.data + off);
    W32(a[4], first);
    if (a[5]) W32(a[5], n > first ? v.data : 0);
    if (a[6]) W32(a[6], n > first ? n - first : 0);
    return 0;
}
BUFFER(SetVolume, 2) {
    v.volume = Db(int32_t(a[1]));
    return 0;
}
BUFFER(SetFrequency, 2) {
    auto now = std::chrono::steady_clock::now();
    if (audio_capture::Enabled()) audio_capture::Get().Control("frequency",v.obj,v.pos,GetCurrentExtrapolatedPos(v,now),a[1]);
    v.freq = a[1];
    return 0;
}
BUFFER(SetFilter, 2) { return ApplyFilterDesc(v, a[1]); }
BUFFER(SetEG, 2) { return ApplyEnvelopeDesc(v, a[1]); }
BUFFER(SetHeadroom, 2) {
    v.headroom = Db(-int32_t(a[1]));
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
BUFFER(SetI3DL2Source, 3) { return 0; }
// Keep the handler testable even when this image has no verified binding.
#if HAS_IDirectSoundBuffer_SetNotificationPositions
BUFFER(SetNotificationPositions, 3) {
#else
[[maybe_unused]] static uint32_t buf_SetNotificationPositions(Voice& v, const Args& a) {
#endif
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
    ResetPlaybackClock(v, now);
    ReadFormat(v, a[1]);
    v.freq = 0;
    v.block = -1;
    return 0;
}

// streams, the object carries the XDK's own vtable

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
    Voice& v = g_voices[obj];
    v.obj = obj;
    v.stream = true;
    uint32_t flags = R32(desc);
    v.max_packets = std::max<uint32_t>(R32(desc + 4), 1);
    ReadFormat(v, R32(desc + 8));
    v.callback = R32(desc + 12);
    v.context = R32(desc + 16);
    SetBins(v, R32(desc + 20));
    v.is3d = flags & 0x10;  // DSBCAPS_CTRL3D
    v.headroom = DefaultHeadroom(flags);
    g_stat_streams++;
    LOGI("dsound: stream #%llu obj=%08X tag=%X ch=%u rate=%u bits=%u align=%u maxpk=%u flags=%08X bins=%u cb=%08X", (unsigned long long)g_stat_streams, obj, v.tag, v.channels, v.rate, v.bits, v.align, v.max_packets, flags, v.nbins, v.callback);
    W32(out, obj);
    return 0;
}

HLE_STDCALL(DirectSoundCreateStream, 2) { return NewStream(a[0], a[1]); }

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
}

STREAM(AddRef, 1) { return uint32_t(++v.refs); }
STREAM(SetFormat, 2) {
    FlushStream(v);
    ReadFormat(v, a[1]);
    v.freq = 0;  // the XDK sets the pitch back to the new format's own rate
    v.block = -1;
    return 0;
}
STREAM(Release, 1) {
    if (--v.refs > 0) return uint32_t(v.refs);
    FlushStream(v);
    uint32_t obj = v.obj;
    // The address may be recycled from inside the release callbacks.
    for (auto& d : t_flushed) d.voice = 0;
    g_voices.erase(obj);
    mem::FreeSystem(obj);
    return 0;
}
STREAM(GetInfo, 2) {
    uint32_t info = a[1];
    W32(info, 0x3);  // fixed sample size, fixed packet alignment
    W32(info + 4, v.tag == 0x69 ? 36u * v.channels : v.align);
    W32(info + 8, 0);
    W32(info + 12, 0);
    return 0;
}
STREAM(GetStatus, 2) {
    g_stat_getstatus++;
    W32(a[1], v.packets.size() < v.max_packets ? 1u : 0u);  // XMEDIASTATUS_ACCEPT_INPUT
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
    if (!v.active && v.eg[1].phase == Voice::Envelope::Done) ResetEnvelopeForPlay(v);
    if (v.tag == 0x69) v.block = -1;  // packet storage can be recycled after completion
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
    if (a[3] && !v.active) return 0;
    FlushStream(v);
    return 0;
}
STREAM(Pause, 2) {
    v.paused = a[1] == 1;
    v.sync = a[1] == 2;
    return 0;
}
STREAM(SetVolume, 2) {
    v.volume = Db(int32_t(a[1]));
    return 0;
}
STREAM(SetFrequency, 2) {
    v.freq = a[1];
    return 0;
}
STREAM(SetFilter, 2) { return ApplyFilterDesc(v, a[1]); }
HLE_STDCALL(IDirectSoundStream_SetEG, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(a[0]);
    return v ? ApplyEnvelopeDesc(*v, a[1]) : 0x80004005u;
}
STREAM(SetHeadroom, 2) {
    v.headroom = Db(-int32_t(a[1]));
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
STREAM(SetI3DL2Source, 3) { return 0; }

namespace dsound {
uint32_t Use3DVoiceData(uint32_t obj, bool enabled) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v) return 0x80070057u;
    v->use_data = enabled;
    LOG_FIRST(8, "dsound: voice %08X precomputed 3D=%d", obj, int(enabled));
    return 0;
}
uint32_t Set3DVoiceData(uint32_t obj, uint32_t data) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v || !data) return 0x80070057u;
    // Same mask/field contract as the guest at 0026BA2C and the Windows SDK.
    static constexpr uint8_t first[8] = {1, 2, 3, 5, 7, 9, 10, 12};
    static constexpr uint8_t count[8] = {1, 1, 2, 2, 2, 1, 2, 2};
    uint32_t flags = R32(data);
    if (flags & 0xFF) v->voice_data[0] = flags;
    for (uint32_t bit = 0; bit < 8; bit++)
        if (flags & (1u << bit))
            for (uint32_t k = first[bit]; k < first[bit] + count[bit]; k++) v->voice_data[k] = R32(data + 4*k);
    return 0;
}
uint32_t GetVoiceProperties(uint32_t obj, uint32_t out) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v || !out) return 0x80070057u;
    uint32_t n = v->nbins ? v->nbins : std::min<uint32_t>(((v->channels - 1) / 2 + 1) * 2, 6);
    W32(out, n);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t bin = v->nbins ? v->bin[i] : i;
        W32(out + 4 + i*8, i < n ? bin : 0xFFFFFFFFu);
        W32(out + 8 + i*8, i < n ? uint32_t(v->bin_mb[bin & 31]) : uint32_t(-10000));
    }
    W32(out + 0x44, 0);  // neutral pitch, as in the preserved Windows implementation
    static constexpr uint8_t data[5] = {1, 2, 9, 7, 8};
    for (uint32_t i = 0; i < 5; i++) W32(out + 0x48 + i*4, v->use_data ? v->voice_data[data[i]] : 0);
    return 0;
}
uint32_t SetPitch(uint32_t obj, int32_t pitch) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    if (!v) return 0x80004005u;

    // Original 26B5B1 converts Hz to pitch relative to absolute 48000 Hz.
    constexpr uint32_t base_rate = 48000;
    v->freq = uint32_t(std::lround(double(base_rate) * std::exp2(double(pitch) / 4096.0)));
    return 0;
}
uint32_t SetLFO(uint32_t obj, uint32_t desc) {
    (void)obj;
    (void)desc;
    return 0;
}
uint32_t CreateStream(uint32_t desc, uint32_t out) {
    return NewStream(desc, out);
}
uint32_t SetRolloffCurve(uint32_t obj, uint32_t points, uint32_t count) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Voice* v = Find(obj);
    return v ? ApplyRolloffCurve(*v, points, count, 0) : 0x80004005u;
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

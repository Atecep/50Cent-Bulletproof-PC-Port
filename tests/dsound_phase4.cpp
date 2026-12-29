// Phase 4 DirectSound & DSP multiplatform verification test.
#include "audio/sub_filter.h"
#include "xdk/dsound.cpp"

#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <numbers>
#include <vector>

X86_FUNC(GUEST_ORIG(IDirectSoundBuffer_Play)) { kernel::Return(ctx, 0, 4); }
X86_FUNC(GUEST_ORIG(IDirectSoundBuffer_SetBufferData)) { kernel::Return(ctx, 0, 3); }

static bool g_fake_surround = false;
static bool g_fake_mono = false;
namespace audio {
bool IsSurround() { return g_fake_surround; }
bool IsMono() { return g_fake_mono; }
uint32_t OutputMode() { return kOutputStereo; }
void StartOutput6(std::function<void(float*, uint32_t)>) {}
}
namespace apu {
uint32_t SampleTime() { return 0x12345678u; }
}
namespace kernel {
void StartHostThread(const char*, std::function<void(X86Context&)>) {}
uint32_t CallGuest(X86Context&, uint32_t, const uint32_t*, size_t) { return 0; }
uint8_t* g_base = nullptr;
const xbe::Image* g_image = nullptr;
ObjectRef FromHandle(uint32_t) { return nullptr; }
int32_t SetEvent(Object&) { return 0; }
}
namespace mem {
void FreeSystem(uint32_t) {}
void FreeContiguous(uint32_t) {}
uint32_t AllocSystem(uint32_t size, uint32_t) { return size == 0x40 ? 0x9000 : 0; }
uint32_t AllocContiguous(uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
bool IsCommitted(uint32_t addr) { return addr < 0x20000; }
}
namespace logx { void Write(Level, const char*, ...) {} }

static void Check(bool yes, const char* msg) {
    if (!yes) {
        std::cerr << "FAIL: " << msg << '\n';
        std::exit(1);
    }
}

static bool AllFinite(const float* buf, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (!std::isfinite(buf[i])) return false;
    return true;
}

int main() {
    std::array<uint8_t, 0x20000> ram{};
    kernel::g_base = ram.data();
    X86Context ctx{};
    ctx.esp = 0x1000;

    // ------------------------------------------------------------------
    // 1. Wave 4A: Lock flags, WriteCursor, Fits, status, pause, caps, faded
    // ------------------------------------------------------------------
    {
        Voice& v = g_voices[0x1000];
        v.obj = 0x1000;
        v.tag = 1;
        v.channels = 2;
        v.rate = 48000;
        v.bits = 16;
        v.align = 4;
        v.data = 0x4000;
        v.bytes = v.play_len = v.loop_len = 4000;
        v.loop_start = 400;
        v.loop_len = 400;
        v.playing = false;
        v.pos = 100;  // byte offset 400

        // Stopped: WriteCursor == PlayCursor.
        kernel::W32(ctx.esp + 4, v.obj);
        kernel::W32(ctx.esp + 8, 0x2000);
        kernel::W32(ctx.esp + 12, 0x2004);
        Check(buf_GetCurrentPosition(v, kernel::Args{ctx}) == 0, "GetCurrentPosition stopped");
        Check(kernel::R32(0x2000) == 400 && kernel::R32(0x2004) == 400, "WriteCursor equals play when stopped");

        // Playing & looping: WriteCursor advances by 32 frames (128 bytes) and wraps inside loop.
        v.playing = true;
        v.looping = true;
        v.pos = 180;  // byte 720, loop is [400, 800)
        Check(buf_GetCurrentPosition(v, kernel::Args{ctx}) == 0, "GetCurrentPosition looping");
        Check(kernel::R32(0x2000) == 720 && kernel::R32(0x2004) == 448, "WriteCursor wraps inside loop");

        // Lock flags: 1 = FROMWRITECURSOR, 2 = ENTIREBUFFER
        kernel::W32(ctx.esp + 8, 0);      // offset (ignored with FROMWRITECURSOR)
        kernel::W32(ctx.esp + 12, 64);    // bytes
        kernel::W32(ctx.esp + 16, 0x2010);
        kernel::W32(ctx.esp + 20, 0x2014);
        kernel::W32(ctx.esp + 24, 0x2018);
        kernel::W32(ctx.esp + 28, 0x201C);
        kernel::W32(ctx.esp + 32, 1);     // DSBLOCK_FROMWRITECURSOR
        Check(buf_Lock(v, kernel::Args{ctx}) == 0, "Lock FROMWRITECURSOR");
        Check(kernel::R32(0x2010) == v.data + 448 && kernel::R32(0x2014) == 64, "Lock FROMWRITECURSOR offset/len");

        kernel::W32(ctx.esp + 8, 0);
        kernel::W32(ctx.esp + 12, 16);    // ignored with ENTIREBUFFER
        kernel::W32(ctx.esp + 32, 2);     // DSBLOCK_ENTIREBUFFER
        Check(buf_Lock(v, kernel::Args{ctx}) == 0, "Lock ENTIREBUFFER");
        Check(kernel::R32(0x2010) == v.data && kernel::R32(0x2014) == v.bytes, "Lock ENTIREBUFFER full size");

        // GetStatus: DSBSTATUS_PAUSED (2) | DSBSTATUS_LOOPING (4)
        v.paused = true;
        kernel::W32(ctx.esp + 8, 0x2020);
        Check(buf_GetStatus(v, kernel::Args{ctx}) == 0 && kernel::R32(0x2020) == 6, "GetStatus paused+looping");
        v.paused = false;

        // SetCurrentPosition past loop end clears looping
        kernel::W32(ctx.esp + 8, 900);
        Check(buf_SetCurrentPosition(v, kernel::Args{ctx}) == 0 && !v.looping, "SetCurrentPosition exits loop");

        // SetPlayRegion / SetLoopRegion Fits()
        kernel::W32(ctx.esp + 8, 3000);
        kernel::W32(ctx.esp + 12, 2000);
        Check(buf_SetPlayRegion(v, kernel::Args{ctx}) == kInvalidCall, "SetPlayRegion rejects overflow");
        kernel::W32(ctx.esp + 8, 0);
        kernel::W32(ctx.esp + 12, 0);
        Check(buf_SetPlayRegion(v, kernel::Args{ctx}) == 0 && v.play_len == v.bytes, "SetPlayRegion 0 length fills");

        // Pause validation
        kernel::W32(ctx.esp + 8, 3);
        Check(buf_Pause(v, kernel::Args{ctx}) == kFail, "Pause rejects mode > 2");
        v.playing = false;
        kernel::W32(ctx.esp + 8, 1);
        Check(buf_Pause(v, kernel::Args{ctx}) == 1, "Pause on stopped returns mode");

        // GetCaps & SetMixBinHeadroom & GetVoiceProperties
        kernel::W32(ctx.esp + 4, 0);
        kernel::W32(ctx.esp + 8, 0x2100);
        Check(hle_IDirectSound_GetCaps(ctx, kernel::Args{ctx}) == 0, "GetCaps succeeds");
        Check(kernel::R32(0x2100) == 187 && kernel::R32(0x2104) == 64 && kernel::R32(0x2108) == 2046, "GetCaps counts");

        kernel::W32(ctx.esp + 8, 0);
        kernel::W32(ctx.esp + 12, 1);
        Check(hle_IDirectSound_SetMixBinHeadroom(ctx, kernel::Args{ctx}) == 0 && g_bin_headroom[0] == 1, "SetMixBinHeadroom");
        g_bin_headroom[0] = 0;

        v.volume_mb = -600;
        v.channels = 4;  // wide sound
        Check(dsound::GetVoiceProperties(v.obj, 0x2200) == 0, "GetVoiceProperties wide");
        Check(kernel::R32(0x2200) == 4, "GetVoiceProperties wide slot count");
        Check(std::abs(int32_t(kernel::R32(0x2208)) + 600) <= 2, "GetVoiceProperties 12-bit quantized mB");

        // New HLE handlers
        Check(hle_DirectSoundGetSampleTime(ctx, kernel::Args{ctx}) == 0x12345678u, "DirectSoundGetSampleTime");
        g_fake_surround = true;
        Check(SpeakerSetting() == 0x10002u, "SpeakerSetting surround+AC3");
        g_fake_surround = false;
        g_fake_mono = true;
        Check(SpeakerSetting() == 1u, "SpeakerSetting mono");
        g_fake_mono = false;
        Check(SpeakerSetting() == 0u, "SpeakerSetting stereo default");

        // Stream PauseEx + v.faded restart
        Voice& st = g_voices[0x1500];
        st.obj = 0x1500;
        st.stream = true;
        st.active = true;
        kernel::W32(ctx.esp + 4, st.obj);
        kernel::W32(ctx.esp + 16, 1);
        Check(str_PauseEx(st, kernel::Args{ctx}) == 0 && st.paused, "PauseEx pauses");
        kernel::W32(ctx.esp + 16, 0);
        Check(str_PauseEx(st, kernel::Args{ctx}) == 0 && !st.paused, "PauseEx resumes");
        st.faded = true;
        st.eg[1].active = true;
        st.eg[1].phase = Voice::Envelope::Release;
        kernel::W32(ctx.esp + 8, 0x2300);
        kernel::W32(0x2300, 0x4000);
        kernel::W32(0x2304, 64);
        kernel::W32(0x2308, 0);
        kernel::W32(0x230C, 0);
        kernel::W32(0x2310, 0);
        Check(str_Process(st, kernel::Args{ctx}) == 0 && !st.faded && st.active, "v.faded stream restarts cleanly");

        g_voices.clear();
    }

    // A CTRL3D output buffer applies the listener gains to its mono input.
    // Use one unknown (pass-through) DSP effect to observe the actual sends.
    {
        constexpr uint32_t desc = 0xA000, out = 0xA040, data = 0xA080;
        W32(desc + 4, 0x10);
        Check(NewBuffer(desc, out) == 0 && R32(out), "create CTRL3D mix-in");
        auto& route = g_voices.at(R32(out));
        Check(route.mode.UsesSpatialMix(), "CTRL3D buffer starts in listener mode");
        route.spatial_state.current.position.x = 8;
        for (auto bin : {6, 8, 7, 9, 2, 11}) route.bin[route.nbins++] = bin;
        auto& input = g_voices[0x9100];
        input.obj = 0x9100;
        input.output = route.obj;
        input.data = 0xB000;
        W32(input.data, 0x40004000); // two equal mono samples at 0.5
        input.bytes = input.play_len = input.loop_len = 4;
        input.playing = input.looping = true;
        dsp::Load(std::vector<uint8_t>(48), 0, {0xC000}, -1);
        Check(dsp::Loaded(), "DSP route active");
        float frame[6]{};
        Render6(frame, 1);
        auto stereo = audio::Downmix(frame, false);
        auto mono = audio::Downmix(frame, true);
        Check(stereo.left == 0 && stereo.right == 0.0625f && mono.left == 0.03125f &&
              mono.right == mono.left, "apply output distance once before stereo and mono downmix");
        Check(frame[2] == 0 && dsp::LastFrame(11)[0] == 0, "no dry centre or effect send");
        g_fake_surround = true;
        input.mode = spatial::VoiceMode(0x10);
        input.spatial_state.current.position.x = -8;
        route.mode = spatial::VoiceMode();
        Render6(frame, 1);
        Check(frame[0] == 0.0625f && frame[1] == 0 && frame[2] == 0 && dsp::LastFrame(11)[0] == 0,
              "spatial source through 2D output retains attenuation in surround");
        input.mode = spatial::VoiceMode();
        Render6(frame, 1);
        Check(frame[2] > 0 && dsp::LastFrame(11)[0] > 0, "2D surround keeps centre and effects");
        g_fake_surround = false;
        Render6(frame, 1);
        Check(frame[2] == 0 && dsp::LastFrame(11)[0] > 0, "2D stereo keeps effects only");
        dsp::Load({}, 0, {}, -1);

        W32(desc, 0x10);
        InitStreamVoice(desc, 0x9200);
        auto& stream = g_voices.at(0x9200);
        stream.spatial_state.current.position.x = 8;
        W32(data, 1);
        W32(data + 4, uint32_t(-2000));
        Check(!dsound::Set3DVoiceData(stream.obj, data) && stream.mode.UsesSpatialMix(),
              "setting stored stream data does not enable it");
        float gains[2][2];
        Check(!dsound::Use3DVoiceData(stream.obj, true), "enable stored gains");
        Levels(stream, gains);
        Check(std::abs(gains[0][0] - 0.1f) < 1e-5f && gains[0][0] == gains[0][1],
              "explicit gains bypass listener attenuation");
        Check(!dsound::Use3DVoiceData(stream.obj, false), "disable stored gains");
        Levels(stream, gains);
        Check(gains[0][0] == 0 && gains[0][1] == 0.125f, "restore stream spatialization");
        W32(desc, 0x400010);
        InitStreamVoice(desc, 0x9300);
        Check(g_voices.at(0x9300).mode.use_data, "XACT stream starts with stored gains");
        g_voices.clear();
    }

    // ------------------------------------------------------------------
    // Synthetic HRTF pair. Far ear is delayed two frames, both taps 0.5.
    {
        uint8_t rows[64]{};
        rows[0] = rows[32] = 0x70;
        rows[31] = 2;
        auto& bus = g_voices[0x9000];
        bus.obj = 0x9000;
        bus.mode = spatial::VoiceMode(0x400000);
        for (auto bin : {6, 8, 7, 9, 2}) bus.bin[bus.nbins++] = bin;
        Check(!UsesEarBus(bus), "no filtering before angles are supplied");
        bus.ear_pair = rows;
        bus.voice_data[6] = uint32_t(-10000);
        bus.voice_data[5] = uint32_t(-2000);
        W32(0xB000, 0x40004000);
        for (auto id : {0x9100, 0x9200}) {
            auto& v = g_voices[id];
            v.obj = id;
            v.mode = spatial::VoiceMode(0x400000);
            v.voice_data[1] = uint32_t(-2000);
            v.data = 0xB000;
            v.bytes = v.play_len = 4;
            v.output = bus.obj;
            v.playing = true;
        }
        float f[6]{};
        Render6(f, 1);
        Check(f[0] == 0 && std::abs(f[1] - .005f) < 1e-6f && f[2] == 0,
              "two inputs summed once, independent source and mix-in attenuation");
        bus.swap_ears = true;
        Render6(f, 1);
        Check(std::abs(f[0] - .005f) < 1e-6f && f[1] == 0, "direction reverses ears");
        Render6(f, 1);
        Check(f[0] == 0 && std::abs(f[1] - .005f) < 1e-6f, "history survives direction change and input end");
        bus.voice_data[5] = uint32_t(-10000);
        bus.voice_data[6] = 0;
        g_voices.at(0x9100).playing = true;
        Render6(f, 1);
        Check(f[0] == 0 && f[1] == 0 && std::abs(f[2] - .05f) < 1e-6f, "center only, no duplicate front");
        constexpr uint32_t update = 0xA080;
        W32(update, 4);
        W32(update + 12, uint32_t(-10000));
        W32(update + 16, 0);
        dsound::Set3DVoiceData(bus.obj, update);
        W32(update, 1);
        W32(update + 4, 0);
        dsound::Set3DVoiceData(bus.obj, update);
        Check(EarSlotGain(bus, 6) == 1 && EarSlotGain(bus, 2) == 0, "rear-only survives partial update");
        bus.voice_data[3] = bus.voice_data[4] = uint32_t(-301);
        bus.voice_data[5] = 0;
        Check(std::abs(EarSlotGain(bus, 7) - 1) < .001f, "front and rear combine as power");
        auto& ui = g_voices.at(0x9100);
        W32(update, 16);
        dsound::Set3DVoiceData(ui.obj, update, 2);
        ui.playing = true;
        bus.bus = {};
        Render6(f, 1);
        Check(f[0] == .5f && f[1] == .5f && f[2] == 0 && !bus.bus.tail,
              "disabled source ignores stale stored gain and directional route");
        dsound::Set3DVoiceData(ui.obj, update, 0);
        Check(!ui.stored_2d && ui.voice_data[1] == uint32_t(-2000), "partial updates preserve spatial state");
        dsound::Use3DVoiceData(bus.obj, false);
        Check(!UsesEarBus(bus) && !bus.bus.tail, "disabling stored data clears history");
        g_voices.clear();
    }

    // 2. Wave 4B: Downmix, Resampler, Filters, LFO, GainTable, Dual ADPCM
    // ------------------------------------------------------------------
    {
        float spk[6] = {0.5f, 0.25f, 0.5f, 1.0f, 0.5f, 0.0f};
        auto st = audio::Downmix(spk, false);
        const float kM3 = std::numbers::sqrt2_v<float> / 2.0f;
        Check(std::fabs(st.left - 1.0f) < 1e-5f, "Downmix clamps left full scale");
        Check(std::fabs(st.right - (0.25f + kM3 * 0.5f)) < 1e-5f, "Downmix ignores sub and applies -3dB center");
        auto mn = audio::Downmix(spk, true);
        Check(std::fabs(mn.left - mn.right) < 1e-6f, "Downmix mono equals both channels");

        // 8-point Lagrange resampler
        float dc[8] = {0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
        Check(std::fabs(dsound::Resampler(0.0f).Run(dc) - 0.5f) < 1e-5f, "Resampler t=0 DC");
        Check(std::fabs(dsound::Resampler(0.37f).Run(dc) - 0.5f) < 1e-5f, "Resampler t=0.37 DC");
        float sine[8];
        for (int i = 0; i < 8; ++i) sine[i] = std::sin(2.0f * std::numbers::pi_v<float> * (i / 32.0f));
        float est = dsound::Resampler(0.5f).Run(sine);
        float exact = std::sin(2.0f * std::numbers::pi_v<float> * (3.5f / 32.0f));
        Check(std::fabs(est - exact) < 1e-4f, "Resampler 8-pt Lagrange sine accuracy");

        // Filters (LowPass, Equalizer, OnePole)
        dsound::LowPass lp;
        lp.Set(uint32_t(-8192), 0x8000);
        lp.Settle();
        float lp_dc = 0, lp_hf = 0;
        for (int i = 0; i < 512; ++i) {
            lp_dc = lp.Run(0.5f, 1.0f);
        }
        lp.Clear();
        for (int i = 0; i < 512; ++i) {
            lp_hf = lp.Run((i & 1) ? 0.5f : -0.5f, 1.0f);
        }
        Check(std::fabs(lp_dc - 0.5f) < 0.01f && std::fabs(lp_hf) < 0.05f, "LowPass DC pass & Nyquist cut");

        dsound::Equalizer eq;
        eq.Set(uint32_t(-4096), 8192, 2);
        eq.Settle();
        float eq_out = eq.Run(1.0f, 1.0f);
        Check(std::isfinite(eq_out) && std::fabs(eq_out) > 0.0f, "Equalizer impulse finite");

        dsound::OnePole op;
        uint32_t coeff = dsound::OnePoleCoefficient(-1200, 5000.0f);
        float op_y = op.Run(1.0f, coeff);
        Check(coeff > 0 && op_y > 0.0f && op_y < 1.0f, "OnePole coefficient and step");

        // LFO: delay 2 blocks, rising triangle wave (delta < 1024)
        dsound::Lfo lfo;
        uint32_t lfo_desc[6] = {0, 2, 512, 16, 0, 8};
        lfo.Set(lfo_desc);
        Check(lfo.Moves(), "Lfo active");
        Check(lfo.Next() == 0.0f && lfo.Next() == 0.0f, "Lfo respects delay");
        float l1 = lfo.Next();
        float l2 = lfo.Next();
        Check(l1 >= -1.0f && l1 <= 1.0f && l2 > l1, "Lfo triangle rises inside [-1, 1]");

        // GainTable
        dsound::GainTable gt;
        Check(gt.At(0.0f) == 1.0f && gt.At(63.0f) == 0.0f, "GainTable endpoints");
        Check(std::fabs(gt.At(6.0f) - 0.501f) < 0.01f && gt.At(12.0f) < gt.At(6.0f), "GainTable monotonic curve");

        // Dual ADPCM block cache: ping-pong between block 0 and block 1
        Voice adpcm;
        adpcm.tag = 0x69;
        adpcm.channels = 1;
        adpcm.data = 0x5000;
        adpcm.bytes = 72;
        std::memset(kernel::HostPtr(0x5000), 0, 72);
        kernel::W16(0x5000, 4096);
        kernel::W16(0x5000 + 36, 8192);
        Check(Sample(adpcm, 0x5000, 0, 0) == 4096.0f / 32768.0f, "ADPCM slot 0 decode");
        Check(Sample(adpcm, 0x5000, 64, 0) == 8192.0f / 32768.0f, "ADPCM slot 1 decode");
        Check(adpcm.block[0] != -1 && adpcm.block[1] != -1 && adpcm.block[0] != adpcm.block[1],
              "ADPCM dual cache keeps both blocks");
        InvalidateAdpcm(adpcm);
        Check(adpcm.block[0] == -1 && adpcm.block[1] == -1, "InvalidateAdpcm clears both slots");
    }

    // ------------------------------------------------------------------
    // 3. Wave 4C: Effects image bounds, XAudioSetEffectData, HRTF, SubFilter
    // ------------------------------------------------------------------
    {
        // library_table FNV-1a
        std::vector<uint8_t> hay(128, 0x5A);
        for (size_t i = 0; i < 40; ++i) hay[32 + i] = uint8_t(i + 1);
        auto span = std::span<const uint8_t>(hay).subspan(32, 40);
        uint64_t h_first = dsound::Hash(span.subspan(0, 32));
        uint64_t h_all = dsound::Hash(span);
        Check(dsound::FindTable(hay, 40, h_first, h_all) == hay.data() + 32, "FindTable matches FNV-1a");
        Check(dsound::FindTable(hay, 16, h_first, h_all) == nullptr, "FindTable rejects < 32 bytes");

        // EarFilter (null row = identity; custom row with delay & tap)
        float hist[64] = {};
        hist[63] = 0.75f;
        dsound::EarFilter identity(nullptr);
        Check(std::fabs(identity.Run(hist + 63) - 0.75f) < 1e-6f, "EarFilter null row is identity");
        uint8_t row[32] = {};
        row[0] = 0x40;  // exponent 4, mantissa 0 -> 16 << 3 = 128 -> 128/2048 = 0.0625
        row[31] = 2;    // delay 2 samples
        float imp[64] = {};
        imp[63 - 2] = 1.0f;
        dsound::EarFilter ef(row);
        Check(std::fabs(ef.Run(imp + 63) - 0.0625f) < 1e-5f, "EarFilter impulse tap and delay");

        // SubFilter (ATSC A/52 8th-order elliptic 120 Hz LPF)
        audio::SubFilter sub_dc, sub_hf;
        float dc_y = 0, hf_peak = 0;
        for (int i = 0; i < 24000; ++i) dc_y = sub_dc.Run(1.0f);
        for (int i = 0; i < 24000; ++i) {
            float s = std::sin(2.0f * std::numbers::pi_v<float> * 250.0f * i / 48000.0f);
            float y = sub_hf.Run(s);
            if (i >= 20000) hf_peak = std::max(hf_peak, std::fabs(y));
        }
        Check(std::fabs(dc_y - 1.0f) < 0.01f, "SubFilter preserves DC (0 dB)");
        Check(hf_peak < 0.0002f, "SubFilter attenuates 250 Hz > 74 dB");

        // dsp::Load rejects empty/truncated images safely without crashing
        std::vector<uint8_t> empty;
        dsp::Load(empty, 0, {}, -1);
        Check(!dsp::Loaded(), "dsp::Load rejects empty image");
        std::vector<uint8_t> tiny(16, 0);
        dsp::Load(tiny, 0, {0x3000}, -1);
        Check(!dsp::Loaded(), "dsp::Load rejects truncated image");

        // XAudioSetEffectData bounds & peak filter writeback
        g_effect_states = {{0x6000, 0x100}};
        std::memset(ram.data() + 0x6000, 0, 0x100);
        ctx.esp = 0x1000;
        kernel::W32(ctx.esp + 4, 0);
        kernel::W32(ctx.esp + 8, 0x6200);
        kernel::W32(ctx.esp + 12, 0x6300);
        kernel::W32(0x6200, 99);  // invalid type
        Check(hle_XAudioSetEffectData(ctx, kernel::Args{ctx}) == kInvalidCall, "XAudioSetEffectData rejects bad type");
        kernel::W32(0x6200, 10);  // kPeakFilter
        auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
        kernel::W32(0x6204, bits(1000.0f));
        kernel::W32(0x6208, bits(6.0f));
        kernel::W32(0x620C, bits(1.0f));
        Check(hle_XAudioSetEffectData(ctx, kernel::Args{ctx}) == 0 && kernel::R32(0x6300) == 10,
              "XAudioSetEffectData writes peak filter coefficients");
        g_effect_states.clear();

        // Check stereo default contract
        Check(audio::OutputMode() == audio::kOutputStereo || audio::OutputMode() == 0, "OutputMode valid");
    }

    // ------------------------------------------------------------------
    // 4. Synthetic mixer cost benchmark (16 voices x 100 chunks x 480 frames)
    // ------------------------------------------------------------------
    {
        constexpr uint32_t kPcmBase = 0x10000;
        constexpr uint32_t kFramesLen = 2048;
        for (uint32_t i = 0; i < kFramesLen; ++i) {
            int16_t s = int16_t(12000.0f * std::sin(2.0f * std::numbers::pi_v<float> * 440.0f * i / 48000.0f));
            std::memcpy(ram.data() + kPcmBase + i * 4, &s, 2);
            std::memcpy(ram.data() + kPcmBase + i * 4 + 2, &s, 2);
        }
        g_voices.clear();
        for (uint32_t vi = 0; vi < 16; ++vi) {
            Voice& v = g_voices[0x8000 + vi];
            v.obj = 0x8000 + vi;
            v.tag = 1;
            v.channels = 2;
            v.rate = 44100;  // forces Lagrange 8-pt resampling
            v.bits = 16;
            v.align = 4;
            v.data = kPcmBase;
            v.bytes = v.play_len = v.loop_len = kFramesLen * 4;
            v.playing = v.looping = true;
            v.volume_mb = -1200;
            v.volume = Db(-1200);
            uint32_t lfo_desc[6] = {0, 0, 128, 4, 0, 2};
            v.lfo[0].Set(lfo_desc);
        }
        std::array<float, 480 * 2> mix{};
        auto t0 = std::chrono::steady_clock::now();
        for (int c = 0; c < 100; ++c) {
            Render(mix.data(), 480);
            Check(AllFinite(mix.data(), mix.size()), "Mixer output finite (no NaN/Inf)");
        }
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::cout << "dsound_phase4: 16 voices (44.1kHz Lagrange + LFO) x 1.0s audio rendered in " << ms << " ms\n";
    }

    return 0;
}

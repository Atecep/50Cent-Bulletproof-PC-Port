// Exercise the production HLE state/mixer directly. Unreachable platform/guest
// entry points are discarded at link; only logging and guest RAM are test fixtures.
#include "../sdk/linux/runtime/xdk/dsound.cpp"
#include <array>
#include <iostream>
namespace audio { bool IsSurround() { return false; } }

namespace kernel {
uint8_t* g_base = nullptr;
uint32_t CallGuest(X86Context&, uint32_t, const uint32_t*, size_t) { std::abort(); }
}
namespace mem { bool IsCommitted(uint32_t address) { return address < 0x8000; } }
// PCM-only fixture: reaching packet/event completion would invalidate this test.
namespace kernel {
ObjectRef FromHandle(uint32_t) { std::abort(); }
int32_t SetEvent(Object&) { std::abort(); }
}
namespace logx { void Write(Level, const char*, ...) {} }
X86_EXTERN_FUNC(sub_0026CF8D);
X86_EXTERN_FUNC(sub_0026CFD1);
X86_EXTERN_FUNC(sub_0026CDA5);
X86_EXTERN_FUNC(sub_0026CFE9);
X86_EXTERN_FUNC(sub_0026CFB8);
static void Check(bool yes, const char* message) {
    if (!yes) { std::cerr << message << '\n'; std::exit(1); }
}
int main() {
    std::array<uint8_t, 0x8000> ram{};
    kernel::g_base = ram.data();
    Voice& v = g_voices[0x100];
    v.obj = 0x100;
    v.mode = spatial::VoiceMode(0x400000);
    Check(dsound::Use3DVoiceData(v.obj, false) == 0, "disable initial XACT voice data");
    v.headroom = 1;
    float gains[2][2];
    Levels(v, gains);
    Check(gains[0][0] == 1 && gains[0][1] == 1, "neutral mono gains");
    Check(dsound::Use3DVoiceData(v.obj, true) == 0 && v.mode.use_data, "enable real voice state");
    kernel::W32(0x1000, 1);
    kernel::W32(0x1004, uint32_t(-600));
    Check(dsound::Set3DVoiceData(v.obj, 0x1000) == 0, "set distance mB");
    Levels(v, gains);
    Check(std::fabs(gains[0][0] - std::pow(10.f, -600.f / 2000)) < 1e-6f, "3D data affects actual mixer gain");
    kernel::W32(0x1000, 2);
    kernel::W32(0x1004, uint32_t(-10000));  // excluded by mask
    kernel::W32(0x1008, uint32_t(-600));
    dsound::Set3DVoiceData(v.obj, 0x1000);
    Check(v.voice_data[1] == uint32_t(-600), "masked update retains distance");
    Levels(v, gains);
    Check(std::fabs(gains[0][0] - std::pow(10.f, -1200.f / 2000)) < 1e-6f, "distance and cone combine");
    Check(dsound::GetVoiceProperties(v.obj, 0x2000) == 0, "get voice properties");
    Check(kernel::R32(0x2000) == 2 && kernel::R32(0x2004) == 0 && kernel::R32(0x200c) == 1, "properties list real bins");
    Check(kernel::R32(0x2014) == UINT32_MAX && kernel::R32(0x2018) == uint32_t(-10000), "unused pairs bounded");
    Check(kernel::R32(0x2048) == uint32_t(-600) && kernel::R32(0x204c) == uint32_t(-600), "properties report active 3D state");
    dsound::Use3DVoiceData(v.obj, false);
    Levels(v, gains);
    Check(gains[0][0] == 1, "disable restores direct gains");
    Check(dsound::Use3DVoiceData(0xDEAD, true) != 0 && dsound::Set3DVoiceData(v.obj, 0) != 0, "invalid objects and pointers rejected");
    Voice& route = g_voices[0x200];
    route.obj = 0x200; route.nbins = 2; route.bin[0] = 0; route.bin[1] = 1;
    route.volume_mb = -1200;
    route.bin_mb[0] = -600;
    X86Context ctx{}; ctx.esp = 0x3000;
    kernel::W32(ctx.esp + 4, v.obj);
    kernel::W32(ctx.esp + 8, route.obj);
    kernel::Args args{ctx};
    Check(buf_SetOutputBuffer(v, args) == 0 && v.output == route.obj, "output routing stored");
    Levels(v, gains);
    Check(std::fabs(gains[0][0] - Db(-1800)) < 1e-6f && gains[0][1] == Db(-1200), "submix bins and volume reach mixer");
    kernel::W32(ctx.esp + 8, v.obj);
    Check(buf_SetOutputBuffer(v, args) != 0, "reject self route");
    ctx.esp = 0x3000; ctx.ebx = 0x1234; ctx.esi = 0x5678; ctx.edi = 0x9abc; ctx.ebp = 0xdef0;
    kernel::W32(ctx.esp + 4, v.obj); kernel::W32(ctx.esp + 8, 1);
    sub_0026CF8D(ctx, ram.data());
    Check(ctx.esp == 0x300c && ctx.eax == 0 && v.mode.use_data, "actual title binding: stdcall two args and real state");
    Check(ctx.ebx == 0x1234 && ctx.esi == 0x5678 && ctx.edi == 0x9abc && ctx.ebp == 0xdef0,
          "binding preserves nonvolatile guest registers");

    Check(dsound::SetPitch(v.obj, 0) == 0 && v.freq == 48000, "set pitch neutral");
    Check(dsound::SetPitch(v.obj, 4096) == 0 && v.freq == 96000, "set pitch octave up");
    Check(dsound::SetPitch(0xDEAD, 0) != 0, "set pitch invalid object");
    Check(dsound::SetLFO(v.obj, 0) == 0x80070057u, "reject null LFO descriptor");
    Check(dsound::SetLFO(v.obj, 0x1200) == 0, "accept valid LFO descriptor");
    ctx.esp = 0x3000;
    kernel::W32(ctx.esp + 4, v.obj); kernel::W32(ctx.esp + 8, uint32_t(-4096));
    sub_0026CDA5(ctx, ram.data());
    Check(ctx.esp == 0x300c && ctx.eax == 0 && v.freq == 24000, "actual title binding: stdcall SetPitch octave down");

    // A continuous reported cursor must never authorize recycling unread PCM.
    for (auto& [id, voice] : g_voices) voice.playing = false;
    Voice& ring = g_voices[0x400];
    ring.obj=0x400; ring.tag=1; ring.channels=2; ring.align=4;
    ring.rate=44100; ring.freq=48000; ring.data=0x1000;
    ring.bytes=ring.play_len=ring.loop_len=4000; // 1000 stereo frames
    ring.playing=ring.looping=true;
    auto t0=std::chrono::steady_clock::time_point(std::chrono::seconds(100));
    ResetPlaybackClock(ring,t0);
    for (unsigned i=0;i<1000;++i) {
        int16_t sample=int16_t(i);
        std::memcpy(ram.data()+ring.data+i*4,&sample,2);
        std::memcpy(ram.data()+ring.data+i*4+2,&sample,2);
    }
    float first[960],second[960];
    audio::PullTiming timing{t0,128,0};
    {
        audio::PullScope pull(timing);
        Render(first,480); timing.generated_frames+=480;
        Render(second,480); timing.generated_frames+=480;
    }
    Check(ring.pos==960, "real read cursor advances only through generated PCM");
    Check(GetCurrentExtrapolatedPos(ring,t0+std::chrono::milliseconds(5))==240,
          "smooth cursor inside already generated batch");
    Check(GetCurrentExtrapolatedPos(ring,t0+std::chrono::milliseconds(15))==720,
          "smooth interpolation across successive chunks in one SDL pull");
    Check(GetCurrentExtrapolatedPos(ring,t0+std::chrono::seconds(1))==960,
          "stalled device cannot report unread PCM consumed");
    // The guest may replace only the reported consumed prefix. Already emitted
    // float samples stay unchanged and unread frame960 is never replaced.
    for(unsigned i=0;i<720;++i) kernel::W32(ring.data+i*4,0x7FFF7FFF);
    Check(second[958]==959/32768.f && kernel::R16(ring.data+960*4)==960,
          "recycling cannot corrupt queued floats or next unread sample");
    timing={t0+std::chrono::milliseconds(20),0,0};
    {
        audio::PullScope pull(timing); Render(first,480);
    }
    Check(first[0]==960/32768.f && first[80]==32767/32768.f,
          "ring wrap reads old tail followed by safely replaced prefix");
    Check(GetCurrentExtrapolatedPos(ring,timing.time)==960 &&
          GetCurrentExtrapolatedPos(ring,timing.time+std::chrono::milliseconds(10))==440,
          "bounded playback clock wraps into loop correctly");
    // Setters must not skip source PCM by committing a wall-clock estimate.
    ring.last_render_time=std::chrono::steady_clock::now()-std::chrono::milliseconds(5);
    const auto read_before=ring.pos;
    ctx.esp=0x3000; kernel::W32(ctx.esp+4,ring.obj); kernel::W32(ctx.esp+8,48000);
    buf_SetFrequency(ring,kernel::Args{ctx});
    Check(ring.pos==read_before, "SetFrequency preserves PCM read cursor");
    Check(dsound::SetPitch(ring.obj,0)==0 && ring.freq==48000 && ring.pos==read_before,
          "pitch0 is absolute48k even for a44100Hz format; cursor unchanged");
    Check(dsound::SetPitch(ring.obj,-4096)==0 && ring.freq==24000,
          "pitch octave down uses hardware48k reference");
    kernel::W32(ctx.esp+8,800); buf_SetCurrentPosition(ring,kernel::Args{ctx});
    Check(ring.pos==200 && ring.clock_origin==200 && ring.last_render_span==0,
          "seek resets read and reporting clocks together");
    buf_Stop(ring,kernel::Args{ctx});
    Check(!ring.playing && GetCurrentExtrapolatedPos(ring,t0)==200,"stop freezes cursor");
    kernel::W32(ctx.esp+8,1);
    Check(buf_Pause(ring,kernel::Args{ctx}) == 1 && !ring.paused, "stopped buffer cannot be paused");
    ring.playing = true;
    buf_Pause(ring,kernel::Args{ctx});
    Check(ring.paused,"pause state");
    buf_Stop(ring,kernel::Args{ctx});

    // Independent DSEG_MULTI + DSEG_AMPLITUDE envelopes, pitch EG, DLS2 filter & filter EG, and B0081 GetVoiceProperties.
    for (auto& [id, voice] : g_voices) voice.playing = false;
    constexpr uint32_t kDcData = 0x4000, kHfData = 0x5000, kEgDesc = 0x0400, kFltDesc = 0x0480, kPropsOut = 0x0500;
    for (int i = 0; i < 1024; ++i) {
        int16_t dc_s = 16384;
        int16_t hf_s = (i & 1) ? 16384 : -16384;
        std::memcpy(ram.data() + kDcData + i * 4, &dc_s, 2);
        std::memcpy(ram.data() + kDcData + i * 4 + 2, &dc_s, 2);
        std::memcpy(ram.data() + kHfData + i * 4, &hf_s, 2);
        std::memcpy(ram.data() + kHfData + i * 4 + 2, &hf_s, 2);
    }
    ctx.esp = 0x3000;
    g_ds = 0x800;
    // A mono input feeds a 3D mix-in with no PCM of its own.
    g_listener = {};
    {
        Voice& input = g_voices[0x600];
        input.obj = 0x600;
        input.data = kDcData;
        input.bytes = input.play_len = 4;
        input.playing = true;
        input.output = 0x700;
        Voice& route = g_voices[input.output];
        route.obj = input.output;
        route.mode = spatial::VoiceMode(0x10);
        kernel::W32(0x6000, 0x3f000000);
        Check(!dsound::SetRolloffCurve(route.obj, 0x6000, 1, 1) &&
              route.spatial_state.current.curve.empty(), "deferred curve stays pending");
        route.spatial_state.Commit();
        Check(route.spatial_state.current.curve == std::vector<float>{0.5f}, "commit deferred curve");
        Check(dsound::SetRolloffCurve(route.obj, 0, 0, 5) == 0x80070057u, "reject invalid curve apply");
        Check(!dsound::SetRolloffCurve(route.obj, 0, 0, 0), "clear curve immediately");
        // The title passes 5 at 00261A23. It is not a DS3D apply flag.
        input.active = true;
        input.eg[1].active = true;
        kernel::W32(ctx.esp + 4, input.obj);
        kernel::W32(ctx.esp + 8, 0);
        kernel::W32(ctx.esp + 12, 0);
        kernel::W32(ctx.esp + 16, 5);
        sub_0026CFD1(ctx, ram.data());
        Check(ctx.eax == 0 && ctx.esp == 0x3014, "title stream hook accepts its original fourth argument");
        Check(input.envelope2, "title FlushEx flags reach envelope release");
        input.active = input.envelope2 = false;
        input.eg[1] = {};
        ctx.esp = 0x3000;
        kernel::W32(ctx.esp + 4, g_ds);
        kernel::W32(ctx.esp + 8, 0x3f800000);  // listener x = 1
        kernel::W32(ctx.esp + 12, 0);
        kernel::W32(ctx.esp + 16, 0);
        kernel::W32(ctx.esp + 20, 1);
        Check(hle_IDirectSound_SetPosition(ctx, kernel::Args{ctx}) == 0, "defer listener position");
        kernel::W32(ctx.esp + 4, route.obj);
        kernel::W32(ctx.esp + 8, 0x40400000);  // x = 3, two units from the committed listener
        kernel::W32(ctx.esp + 12, 0);
        kernel::W32(ctx.esp + 16, 0);
        kernel::W32(ctx.esp + 20, 1);
        Check(buf_SetPosition(route, kernel::Args{ctx}) == 0, "defer mix-in position");
        Check(g_listener.current.position.x == 0, "listener update remains pending");
        float frame[2];
        Render(frame, 1);
        Check(frame[0] == 0.5f && frame[1] == 0.5f, "mix-in stays centered before commit");
        kernel::W32(ctx.esp + 4, g_ds);
        Check(hle_IDirectSound_CommitDeferredSettings(ctx, kernel::Args{ctx}) == 0, "commit mix-in");
        Render(frame, 1);
        Check(frame[0] == 0 && frame[1] == 0.25f, "mix-in pans and attenuates the input after commit");
    }
    g_listener = {};
    g_voices.erase(0x600);
    g_voices.erase(0x700);
    g_ds = 0;
    Voice& env = g_voices[0x500];
    env.obj = 0x500; env.tag = 1; env.channels = 2; env.rate = 48000; env.bits = 16; env.align = 4;
    env.data = kDcData; env.bytes = env.play_len = env.loop_len = 1024 * 4;
    env.playing = env.looping = true;

    // 1. DSEG_MULTI (sustain=0) must not mute DSEG_AMPLITUDE (A=1, H=1, D=1, S=128, R=1).
    kernel::W32(kEgDesc + 0x00, 0); kernel::W32(kEgDesc + 0x04, 2);
    kernel::W32(kEgDesc + 0x08, 0); kernel::W32(kEgDesc + 0x0C, 1); kernel::W32(kEgDesc + 0x10, 0);
    kernel::W32(kEgDesc + 0x14, 1); kernel::W32(kEgDesc + 0x18, 1); kernel::W32(kEgDesc + 0x1C, 0);
    kernel::W32(kEgDesc + 0x20, 0); kernel::W32(kEgDesc + 0x24, 0);
    ctx.esp = 0x3000; kernel::W32(ctx.esp + 4, env.obj); kernel::W32(ctx.esp + 8, kEgDesc);
    Check(buf_SetEG(env, kernel::Args{ctx}) == 0, "SetEG DSEG_MULTI");

    kernel::W32(kEgDesc + 0x00, 1); kernel::W32(kEgDesc + 0x04, 2);
    kernel::W32(kEgDesc + 0x08, 0); kernel::W32(kEgDesc + 0x0C, 1); kernel::W32(kEgDesc + 0x10, 1);
    kernel::W32(kEgDesc + 0x14, 1); kernel::W32(kEgDesc + 0x18, 1); kernel::W32(kEgDesc + 0x1C, 128);
    Check(buf_SetEG(env, kernel::Args{ctx}) == 0, "SetEG DSEG_AMPLITUDE");

    float mix[512 * 2];
    Render(mix, 512); Check(std::fabs(mix[0]) < 1e-4f && std::fabs(mix[511 * 2] - 0.5f) < 0.01f, "EG attack ramp");
    Render(mix, 512); Check(std::fabs(mix[256 * 2] - 0.5f) < 0.01f, "EG hold phase");
    Render(mix, 512); Check(std::fabs(mix[511 * 2] - 0.251f) < 0.01f, "EG decay to sustain");
    Render(mix, 512); Check(std::fabs(mix[256 * 2] - 0.251f) < 0.01f, "EG sustain level independent of DSEG_MULTI");
    kernel::W32(ctx.esp + 16, 1); // DSBSTOPEX_ENVELOPE
    Check(buf_StopEx(env, kernel::Args{ctx}) == 0 && env.playing, "StopEx with DSBSTOPEX_ENVELOPE enters release");
    Render(mix, 512); Check(std::fabs(mix[256 * 2] - 0.125f) < 0.01f, "EG release midpoint");
    Render(mix, 512); Check(!env.playing, "voice stops after release completes");

    // 2. Pitch EG modulation (+127 => ~2x playback rate).
    env.eg[1].active = false; env.playing = true; env.pos = 0;
    kernel::W32(kEgDesc + 0x00, 0); kernel::W32(kEgDesc + 0x04, 6); kernel::W32(kEgDesc + 0x1C, 255);
    kernel::W32(kEgDesc + 0x20, 127); kernel::W32(kEgDesc + 0x24, 0);
    buf_SetEG(env, kernel::Args{ctx});
    Render(mix, 512);
    Check(std::fabs(env.pos - 512.0 * std::exp2(127.0 / 128.0)) < 1.0, "Pitch EG scales playback rate");

    // 3. SetFilter (DLS2 lowpass) + Filter EG modulation.
    env.data = kHfData; env.pos = 0; env.eg[0].active = false;
    auto rms = [&](const float* b) {
        double s = 0; for (int i = 0; i < 512; ++i) s += b[i * 2] * b[i * 2];
        return std::sqrt(s / 512.0);
    };
    kernel::W32(kFltDesc + 0x00, 0); kernel::W32(ctx.esp + 8, kFltDesc);
    Check(buf_SetFilter(env, kernel::Args{ctx}) == 0, "SetFilter bypass");
    Render(mix, 512);
    const double rms_bypass = rms(mix);

    kernel::W32(kFltDesc + 0x00, 1); kernel::W32(kFltDesc + 0x04, uint32_t(-12288)); kernel::W32(kFltDesc + 0x08, 0xB504u);
    buf_SetFilter(env, kernel::Args{ctx});
    env.filter.low[0] = env.filter.low[1] = env.filter.band[0] = env.filter.band[1] = 0;
    Render(mix, 512);
    const double rms_lp = rms(mix);
    Check(rms_bypass > 0.49 && rms_lp < rms_bypass * 0.05, "DLS2 lowpass attenuates Nyquist signal");

    kernel::W32(kEgDesc + 0x00, 0); kernel::W32(kEgDesc + 0x04, 6); kernel::W32(kEgDesc + 0x1C, 255);
    kernel::W32(kEgDesc + 0x20, 0); kernel::W32(kEgDesc + 0x24, 127);
    kernel::W32(ctx.esp + 8, kEgDesc);
    buf_SetEG(env, kernel::Args{ctx});
    env.filter.low[0] = env.filter.low[1] = env.filter.band[0] = env.filter.band[1] = 0;
    Render(mix, 512);
    Check(rms(mix) > rms_lp * 1.5, "Filter EG opens cutoff");

    // 4. B0081 stream GetVoiceProperties title binding.
    ctx.esp = 0x3000; kernel::W32(ctx.esp + 4, env.obj); kernel::W32(ctx.esp + 8, kPropsOut);
    sub_0026CFE9(ctx, ram.data());
    Check(ctx.esp == 0x300c && ctx.eax == 0 && kernel::R32(kPropsOut) == 2, "B0081 populates DSVOICEPROPS");

    // A release can straddle a packet boundary. Completed audio reports S_OK,
    // canceled audio reports E_ABORT and the next packet restarts the envelope.
    env.playing = false;
    Voice& stream = g_voices[0x600];
    stream.obj = 0x600; stream.stream = true; stream.max_packets = 3; stream.callback = 1;
    stream.channels = 2; stream.rate = 48000; stream.bits = 16; stream.align = 4;
    auto setStreamEnvelope = [&](uint32_t mode) {
        ctx.esp = 0x3000;
        kernel::W32(ctx.esp + 4, stream.obj);
        kernel::W32(ctx.esp + 8, kEgDesc);
        kernel::W32(kEgDesc, 1);
        kernel::W32(kEgDesc + 4, mode);
        kernel::W32(kEgDesc + 0x18, 1);
        kernel::W32(kEgDesc + 0x1C, 255);
        sub_0026CFB8(ctx, ram.data());
        Check(ctx.eax == 0, "stream envelope title binding");
        ctx.esp = 0x3000;
    };
    auto queuePacket = [&](uint32_t result, uint32_t frames) {
        constexpr uint32_t packet = 0x800;
        kernel::W32(ctx.esp + 8, packet);
        kernel::W32(packet, kDcData);
        kernel::W32(packet + 4, frames * 4);
        kernel::W32(packet + 8, result);
        kernel::W32(packet + 12, result + 4);
        kernel::W32(packet + 16, result);
        str_Process(stream, kernel::Args{ctx});
        Check(kernel::R32(result + 4) == kPacketPending, "new stream packet is pending");
    };
    auto checkResult = [&](uint32_t result, uint32_t bytes, uint32_t status) {
        Check(kernel::R32(result) == bytes && kernel::R32(result + 4) == status,
              "stream packet byte count and status");
    };
    setStreamEnvelope(6);
    queuePacket(0x820, 512);
    queuePacket(0x828, 1024);
    queuePacket(0x830, 1024);
    setStreamEnvelope(5);
    Render(mix, 512);
    Render(mix, 512);
    Render(mix, 512);
    checkResult(0x820, 2048, 0);
    checkResult(0x828, 0, kFlushed);
    checkResult(0x830, 0, kFlushed);
    Check(!stream.active && stream.packets.empty() && g_done.size() == 3 &&
              g_done[0].packet_context == 0x820 && g_done[1].packet_context == 0x828 &&
              g_done[2].packet_context == 0x830, "release completes callbacks once in queue order");
    kernel::W32(ctx.esp + 8, 0x838);
    str_GetStatus(stream, kernel::Args{ctx});
    Check(kernel::R32(0x838) == 0x80001, "finished envelope accepts new packets and reports completion");
    queuePacket(0x840, 1024);
    Render(mix, 512);
    Check(mix[0] == 0.5f && stream.eg[1].phase == Voice::Envelope::Sustain,
          "new packet rearms the stream and restores audible playback");
    setStreamEnvelope(5);
    Render(mix, 512);
    Render(mix, 512);
    checkResult(0x840, 4096, 0);
    queuePacket(0x848, 1024);
    setStreamEnvelope(5);
    Render(mix, 512);
    Render(mix, 512);
    checkResult(0x848, 2048, kFlushed);

    std::cout << "PASS: voice state, routing, absolute pitch, bounded smooth clock, envelopes, DLS2 filter and safe PCM recycling\n";
}

// Test the production mixer with synthetic guest RAM and packet completions.
#include "xdk/dsound.cpp"

#include <array>
#include <iostream>
X86_FUNC(GUEST_ORIG(CDirectSoundStream_Release)) { std::abort(); }
namespace audio { bool IsSurround() { return false; } }

static std::vector<uint32_t> callbacks;
namespace kernel {
uint32_t CallGuest(X86Context& ctx, uint32_t, const uint32_t* args, size_t count) {
    if (count != 3) std::abort();
    if (R32(args[1] + 4) != args[2]) std::abort();
    callbacks.push_back(args[1]);
    if (args[1] == 0x880) {
        W32(ctx.esp + 4, 0x600);
        if (hle_CDirectSoundStream_Release(ctx, Args{ctx})) std::abort();
        callbacks.push_back(0); // Release returned
    }
    return 0;
}
uint8_t* g_base = nullptr;
ObjectRef events[] = {nullptr, std::make_shared<Object>(ObjType::Event), std::make_shared<Object>(ObjType::Event)};
ObjectRef FromHandle(uint32_t h) { return h < 3 ? events[h] : nullptr; }
int32_t SetEvent(Object& o) { return o.signal++; }
}
namespace mem {
void FreeSystem(uint32_t) {}
bool IsCommitted(uint32_t address) { return address < 0x8000; }
}
namespace logx { void Write(Level, const char*, ...) {} }

static void Check(bool yes, const char* message) {
    if (!yes) { std::cerr << message << '\n'; std::exit(1); }
}
int main() {
    std::array<uint8_t, 0x8000> ram{};
    kernel::g_base = ram.data();
    X86Context ctx{};
    ctx.esp = 0x3000;
    constexpr uint32_t kDcData = 0x4000, kHfData = 0x5000, kEgDesc = 0x0400, kFltDesc = 0x0480;
    for (int i = 0; i < 1024; ++i) {
        int16_t dc_s = 16384;
        int16_t hf_s = (i & 1) ? 16384 : -16384;
        std::memcpy(ram.data() + kDcData + i * 4, &dc_s, 2);
        std::memcpy(ram.data() + kDcData + i * 4 + 2, &dc_s, 2);
        std::memcpy(ram.data() + kHfData + i * 4, &hf_s, 2);
        std::memcpy(ram.data() + kHfData + i * 4 + 2, &hf_s, 2);
    }
    Voice& env = g_voices[0x500];
    env.obj = 0x500; env.tag = 1; env.channels = 2; env.rate = 48000; env.bits = 16; env.align = 4;
    env.data = kDcData; env.bytes = env.play_len = env.loop_len = 1024 * 4;
    env.playing = env.looping = true;

    // A zero multienvelope must leave the separate amplitude envelope audible.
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
    Check(ApplyFilterDesc(env, 0x7ff8) == 0x80070057u && env.filter.active,
          "reject truncated filter without altering DSP state");
    Check(rms_bypass > 0.49 && rms_lp < rms_bypass * 0.05, "DLS2 lowpass attenuates Nyquist signal");

    kernel::W32(kEgDesc + 0x00, 0); kernel::W32(kEgDesc + 0x04, 6); kernel::W32(kEgDesc + 0x1C, 255);
    kernel::W32(kEgDesc + 0x20, 0); kernel::W32(kEgDesc + 0x24, 127);
    kernel::W32(ctx.esp + 8, kEgDesc);
    buf_SetEG(env, kernel::Args{ctx});
    env.filter.low[0] = env.filter.low[1] = env.filter.band[0] = env.filter.band[1] = 0;
    Render(mix, 512);
    Check(rms(mix) > rms_lp * 1.5, "Filter EG opens cutoff");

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
        Check(ApplyEnvelopeDesc(stream, kEgDesc) == 0, "stream envelope descriptor");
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


    queuePacket(0x850, 512);
    stream.paused = true;
    Render(mix, 512);
    Check(kernel::R32(0x854) == kPacketPending, "pause retains packet");
    stream.paused = false;
    Render(mix, 512);
    checkResult(0x850, 2048, 0);
    auto completed = g_done.size();
    Render(mix, 512);
    Check(mix[0] == 0 && g_done.size() == completed, "underrun is silent without double completion");
    g_done.clear();
    queuePacket(0x860, 64);
    Render(mix, 17);
    kernel::W32(ctx.esp + 8, 1);
    str_Pause(stream, kernel::Args{ctx});
    Render(mix, 32);
    Check(stream.pos == 17 && !mix[0], "pause holds cursor");
    Check(!hle_CDirectSoundStream_Flush(ctx, kernel::Args{ctx}) &&
          !hle_CDirectSoundStream_Flush(ctx, kernel::Args{ctx}) &&
          callbacks == std::vector<uint32_t>{0x860}, "flush once");
    callbacks.clear();
    queuePacket(0x880, 8);
    queuePacket(0x888, 8);
    queuePacket(0x890, 8);
    Render(mix, 16);
    hle_DirectSoundDoWork(ctx, kernel::Args{ctx});
    hle_DirectSoundDoWork(ctx, kernel::Args{ctx});
    Check(callbacks == std::vector<uint32_t>{0x880, 0x888, 0x890, 0} && !Find(0x600),
          "release from callback drains older completions before aborted packets");
    checkResult(0x880, 32, 0);
    checkResult(0x888, 32, 0);
    checkResult(0x890, 0, kFlushed);
    checkResult(0x860, 68, kFlushed);

    Voice& buffer = g_voices[0x700];
    buffer.data = kDcData;
    buffer.bytes = buffer.play_len = buffer.loop_len = 8;
    kernel::W32(ctx.esp + 8, 2);
    kernel::W32(ctx.esp + 12, 0x900);
    kernel::W32(0x900, 2);
    kernel::W32(0x904, 1);
    kernel::W32(0x908, UINT32_MAX);
    kernel::W32(0x90c, 2);
    Check(!buf_SetNotificationPositions(buffer, kernel::Args{ctx}), "register events");
    kernel::W32(0x904, 0);
    Check(buf_SetNotificationPositions(buffer, kernel::Args{ctx}) != 0, "reject invalid replacement");
    buffer.playing = buffer.looping = true;
    Render(mix, 1);
    Check(!kernel::events[1]->signal, "position not reached");
    Render(mix, 7);
    Check(kernel::events[1]->signal == 2 && !kernel::events[2]->signal, "loop position twice");
    buf_Stop(buffer, kernel::Args{ctx});
    buf_Stop(buffer, kernel::Args{ctx});
    Check(kernel::events[2]->signal == 1, "stop once");
    buffer.playing = true;
    buffer.looping = false;
    buffer.pos = 0;
    Render(mix, 4);
    Check(!buffer.playing && kernel::events[2]->signal == 2, "natural stop on pull boundary");

    for (unsigned channels : {1u, 2u}) {
        Voice blocks;
        blocks.tag = 0x69;
        blocks.channels = channels;
        const auto stride = 36 * channels;
        Check(FramesOf(blocks, stride - 1) == 0 && FramesOf(blocks, stride * 2) == 128 &&
              BytesOf(blocks, 63) == 0 && BytesOf(blocks, 64) == stride, "whole ADPCM blocks");
        constexpr uint32_t base = 0x2100;
        std::memset(kernel::HostPtr(base), 0, stride * 2);
        for (unsigned c = 0; c < channels; ++c) {
            kernel::W16(base + 4*c, 1024 + 128*c);
            kernel::W16(base + stride + 4*c, 4096 + 256*c);
            // At index 0 nibble 1 advances by one, nibble 9 retreats by one.
            for (unsigned k = 0; k < 8; ++k)
                std::memset(kernel::HostPtr(base + 4*(channels + k*channels + c)), c ? 0x99 : 0x11, 4);
        }
        for (unsigned c = 0; c < channels; ++c) {
            for (int frame : {62, 63, 64, 65, 63}) {
                int pcm = frame < 64 ? 1024 + 128*int(c) + (c ? -frame : frame) : 4096 + 256*int(c);
                Check(Sample(blocks, base, frame, c) == pcm / 32768.f, "ADPCM boundary PCM");
            }
        }
    }
    Voice adpcm;
    adpcm.tag = 0x69;
    adpcm.data = 0x2000;
    adpcm.bytes = 36;
    kernel::W16(adpcm.data, 16384);
    Check(Sample(adpcm, adpcm.data, 0, 0) == 0.5f, "ADPCM initial predictor");
    kernel::W16(adpcm.data, 8192);
    buf_Unlock(adpcm, kernel::Args{ctx});
    Check(Sample(adpcm, adpcm.data, 0, 0) == 0.25f, "ADPCM refresh after unlock");
}

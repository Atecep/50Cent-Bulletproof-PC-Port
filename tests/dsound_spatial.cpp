// Run through CTest with the dsound_spatial test name.
#include "audio/dsound_spatial.h"
#include "audio/downmix.h"

#include <cassert>

using namespace dsound::spatial;

static void Near(float actual, float expected) {
    assert(std::abs(actual - expected) < 1e-5f);
}

int main() {
    // A 2D input still needs spatial mixing at its CTRL3D output.
    static_assert(!VoiceMode(0).UsesSpatialMix());
    static_assert(VoiceMode(0x10).UsesSpatialMix());
    static_assert(VoiceMode(0x10).has_data);
    static_assert(VoiceMode(0x400000).use_data);
    static_assert(!VoiceMode(0x400010).UsesSpatialMix());

    // sound.input: a mono source routed through a CTRL3D mix-in. The
    // centre slot must not put the dry signal back into both channels.
    Source distant;
    distant.position.x = 8;
    const auto gains = Calculate(Listener{}, distant);
    float bins[32] = {gains.left, gains.right};
    for (unsigned bin : {6, 8, 7, 9, 2, 10}) {
        if (SendRawBin(bin, true, false)) bins[bin] += 1;
        Near(bins[bin], 0);
        assert(!SendRawBin(bin, true, true));
    }
    const auto pcm = audio::Downmix(bins, false);
    Near(pcm.left, 0);
    Near(pcm.right, 0.125f);
    static_assert(!SendRawBin(4, false, false));
    static_assert(SendRawBin(4, false, true));
    static_assert(SendRawBin(10, false, false));

    Settings<Listener> listener;
    Settings<Source> buffer, stream;
    auto mix = [&] { return Calculate(listener.current, buffer.current); };
    listener.Update(1, [](auto& l) { l.position.x = 2; });
    buffer.Update(1, [](auto& s) { s.position.x = 6; });
    stream.Update(1, [](auto& s) { s.position.x = -2; });
    buffer.Update(0, [](auto& s) { s.minimum = 2; });
    Near(buffer.current.minimum, 2);
    Near(mix().left, 1);
    Near(mix().right, 1);
    Near(Calculate(listener.current, stream.current).right, 1);
    listener.Commit();
    buffer.Commit();
    stream.Commit();
    Near(mix().left, 0);
    Near(mix().right, 0.5f);
    Near(Calculate(listener.current, stream.current).left, 0.25f);
    Near(Calculate(listener.current, stream.current).right, 0);

    // An immediate change replaces just the matching deferred field.
    buffer.Update(1, [](auto& s) { s.position.x = -10; s.maximum = 4; });
    buffer.Update(0, [](auto& s) { s.position.x = 10; });
    Near(mix().right, 0.25f);
    buffer.Commit();
    Near(mix().right, 0.5f);
    assert(buffer.Update(2, [](auto& s) { s.mode = 2; }) != 0);

    auto& l = listener.current;
    auto& s = buffer.current;
    l.rolloff = 0;
    Near(mix().right, 1);
    l.rolloff = 1;
    s.rolloff = 2;
    Near(mix().right, 1.f / 3);
    s.curve = {0.5f, 0.1f};
    Near(mix().right, 0.1f);
    s.position.x = 4.5f;
    Near(mix().right, 0.75f);
    l.front.z = -2;
    Near(mix().left, 0.75f);
    Near(mix().right, 0);
    s.mode = 1;
    Near(mix().left, 0);
    Near(mix().right, 0.1f);
    s.mode = 2;
    Near(mix().left, 1);
    Near(mix().right, 1);

    s = {};
    l = {};
    s.position.z = 1;
    s.inside = 60;
    s.outside = 120;
    s.outside_mb = -2000;
    Near(mix().left, 0.1f);
    s.cone.z = -1;
    Near(mix().left, 1);
    s.velocity.z = -10;
    l.distance = 2;
    Near(mix().pitch, 343.f / 323);
    l.velocity = s.velocity;
    Near(mix().pitch, 1);
    l.doppler = 0;
    s.velocity.z = 10;
    Near(mix().pitch, 1);
}

#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>
#include <toml++/toml.hpp>

namespace native_audio {
// Native profile order differs from the menu. A disabled slider keeps
// its previous value so that Toggle On resumes at the same level.
struct Levels {
    std::array<float, 3> volume;
    std::array<uint8_t, 3> enabled;
    bool operator==(const Levels&) const = default;
};

inline std::optional<Levels> saved;
inline constexpr const char* names[] = {"sound_effect", "music", "voice_over"};

inline void Load(const toml::table& settings) {
    saved.reset();
    Levels levels{};
    for (unsigned i = 0; i < 3; ++i) {
        const auto channel = settings["native_audio"][names[i]];
        const auto value = channel["volume"].value<double>();
        const auto enabled = channel["enabled"].value_exact<bool>();
        if (!value || !(*value >= 0 && *value <= 100) || !enabled) return;
        levels.volume[i] = static_cast<float>(*value);
        levels.enabled[i] = *enabled;
    }
    saved = levels;
}

inline void Save(toml::table& settings) {
    if (!saved) return;
    toml::table audio;
    for (unsigned i = 0; i < 3; ++i) {
        audio.insert(names[i], toml::table{{"volume", saved->volume[i]},
                                           {"enabled", bool(saved->enabled[i])}});
    }
    settings.insert_or_assign("native_audio", std::move(audio));
}

inline bool IsSlider(uint32_t caller) {
    return caller == 0x5B2C6 || caller == 0x5B3D6 || caller == 0x5B4EA;
}

// Called before the guest applies the profile to its mixer. Only an
// explicit edit can replace the desktop preference. Opening the menu
// also invokes all three slider callbacks with initialization bit 0x200.
inline bool Sync(uint8_t* profile, uint32_t group, uint32_t caller, uint32_t event) {
    auto* enabled = profile + 0x15;
    auto* volume = profile + 0x18;
    if (group == 0) {
        if (saved) {
            std::memcpy(enabled, saved->enabled.data(), 3);
            std::memcpy(volume, saved->volume.data(), 3 * sizeof(float));
        }
        return false;
    }
    if (group != 3) return false;
    // 259D0(group 3) is Audio Default. Full initialization uses group 0.
    if (caller != 0x25A94 && !(IsSlider(caller) && (event & 0x13))) return false;
    Levels current{};
    std::memcpy(current.enabled.data(), enabled, 3);
    std::memcpy(current.volume.data(), volume, 3 * sizeof(float));
    if (saved == current) return false;
    saved = current;
    return true;
}
} // namespace native_audio

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/day_night.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace tour::gi {

// Slot 0 preserves the authored lighting for clock-off views. Horizon captures
// have no direct light so dawn/dusk share a key. Only the sunlit keys need
// different east and west transport. These indices are part of the bake format.
inline constexpr std::array<float, 6> SolarElevations{-6, 0, 3, 12, 32, 75};
inline constexpr std::array<uint8_t, 6> RisingKeys{1, 2, 3, 4, 5, 6};
inline constexpr std::array<uint8_t, 6> SettingKeys{1, 2, 9, 8, 7, 6};
inline constexpr uint8_t SolarKeyCount = 10;

struct ProbePair {
    uint8_t a = 0, b = 0;
    float weight = 0;
};

inline daynight::Lighting BakeSun(uint8_t key) {
    const auto& keys = key >= 7 ? SettingKeys : RisingKeys;
    auto it = std::find(keys.begin(), keys.end(), key);
    if (it == keys.end())
        return {};
    float angle = daynight::Degrees(std::asin(SolarElevations[it - keys.begin()] / 75.f));
    daynight::Settings clock;
    clock.enabled = true;
    clock.physical = false;
    clock.hour = key >= 7 ? 18.f - angle / 15.f : 6.f + angle / 15.f;
    return daynight::Evaluate(clock);
}

inline ProbePair SolarPair(const daynight::Lighting& light) {
    if (!light.active)
        return {};
    const auto& keys = light.sun.azimuth > 180 ? SettingKeys : RisingKeys;
    const auto& angles = SolarElevations;
    float h = light.sun.elevation;
    if (h <= angles.front())
        return {1, 2, 0}; // Keep the shared horizon key ready throughout the night.
    for (size_t i = 1; i < angles.size(); ++i)
        if (h <= angles[i])
            return {keys[i - 1], keys[i], (h - angles[i - 1]) / (angles[i] - angles[i - 1])};
    return {6, 6, 0};
}

// DDGI keeps all keys resident. Physical noon can cross the meridian at
// any altitude, where the rising and setting pairs can be unrelated.
// Blend toward the opposite pair within 10 degrees of the meridian plane.
// The east component stays continuous at north wrap and near the zenith.
inline uint32_t PackDdgiKeys(ProbePair pair, const daynight::Lighting& light, bool physical) {
    const uint32_t keys = uint32_t(pair.a) | (uint32_t(pair.b) << 8);
    if (!physical || !light.active || pair.b <= 2 || pair.a == pair.b)
        return keys;
    const float east = std::abs(std::sin(daynight::Radians(light.sun.azimuth)) *
                                std::cos(daynight::Radians(light.sun.elevation)));
    const float mix = .5f * (1.f - daynight::Smooth(0.f, std::sin(daynight::Radians(10.f)), east));
    // 65536 gives an exactly representable half at the crossover.
    return keys | (uint32_t(mix * 65536.f + .5f) << 16);
}

} // namespace tour::gi

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/day_night.h>
#include <array>
#include <glm/glm.hpp>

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

// Orthonormal real SH, Y-up world directions. Store the polynomial coefficients
// after cosine convolution and division by pi. A constant sky reproduces itself.
using DiffuseSH9 = std::array<glm::vec3, 9>;
inline std::array<float, 9> DirectionTerms(glm::vec3 n) {
    return {1,
            n.x,
            n.y,
            n.z,
            n.x * n.y,
            n.y * n.z,
            n.z * n.x,
            n.x * n.x - n.y * n.y,
            3 * n.z * n.z - 1};
}
inline glm::vec3 EvaluateSH9(const DiffuseSH9& sh, glm::vec3 n) {
    const auto basis = DirectionTerms(n);
    glm::vec3 rgb(0);
    for (size_t i = 0; i < sh.size(); ++i)
        rgb += sh[i] * basis[i];
    return glm::max(rgb, glm::vec3(0));
}

// Weights are proportional to solid angle. The squared basis normalization
// times 4*pi and the Lambert factors (1, 2/3, 1/4) fold into one multiplier.
class DiffuseProjection {
  public:
    void Add(glm::vec3 direction, glm::vec3 radiance, double weight) {
        const auto basis = DirectionTerms(direction);
        for (size_t i = 0; i < sum_.size(); ++i)
            sum_[i] += glm::dvec3(radiance) * (weight * basis[i]);
        weight_ += weight;
    }
    DiffuseSH9 Finish() const {
        constexpr double scale[9]{1, 2, 2, 2, 3.75, 3.75, 3.75, 0.9375, 0.3125};
        DiffuseSH9 out{};
        if (weight_ > 0)
            for (size_t i = 0; i < out.size(); ++i)
                out[i] = glm::vec3(sum_[i] * (scale[i] / weight_));
        return out;
    }

  private:
    std::array<glm::dvec3, 9> sum_{};
    double weight_ = 0;
};
} // namespace tour::gi

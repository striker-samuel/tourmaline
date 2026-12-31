// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/placement_audio_path.h>
#include <cmath>
#include <cstdint>
#include <glm/vec3.hpp>
#include <string>

namespace tour {
// Editor and cook interchange. Runtime uses resolved sound ids in scene audio rows.
inline constexpr uint32_t MaxPlacedSounds = 4096;
struct PlacementAudioOutput {
    uint32_t node;
    bool bed;
    std::string sound;
    float gain, inner, outer, offset, density;
    int prototype, limit;
};
struct PlacedSound {
    uint64_t graph = 0;
    bool bed = false;
    std::string sound;
    glm::vec3 position{};
    float gain = 0.5f, inner = 2, outer = 30;
    std::string program{}; // Optional compressed layer input, hex in source documents.
    bool operator==(const PlacedSound&) const = default;
};

inline bool ValidPlacedSound(const PlacedSound& s) {
    return s.graph && ValidPlacementSoundPath(s.sound) && std::isfinite(s.position.x) &&
           std::isfinite(s.position.y) && std::isfinite(s.position.z) && s.gain >= 0 &&
           s.gain <= 1 && s.inner >= 0 && s.outer > s.inner && s.outer <= 100000;
}
} // namespace tour

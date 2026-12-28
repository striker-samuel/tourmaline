// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/vertex_colors.h>
#include <algorithm>
#include <cmath>

namespace editor::layer_paint {
// Blend towards exactly one material and spend the rounding remainder on
// the largest fractions. Disabled channels must stay zero because the shader
// normalizes by all four components even on a two-layer material.
inline uint32_t mix(glm::vec4 old, unsigned count, unsigned layer, float amount) {
    if (count < 2 || count > 4 || layer >= count || !(amount > 0))
        return tour::vertex_colors::pack(old);
    float sum = 0;
    for (unsigned i = 0; i < 4; ++i) {
        old[i] = i < count ? std::max(old[i], 0.f) : 0.f;
        sum += old[i];
    }
    const auto base = sum > 0 ? old / sum : glm::vec4(1, 0, 0, 0);
    glm::vec4 tip(0);
    tip[layer] = 1;
    auto value = glm::mix(base, tip, std::min(amount, 1.f)) * 255.f;
    auto n = glm::uvec4(value);
    auto fractions = value - glm::vec4(n);
    for (auto total = n.x + n.y + n.z + n.w; total < 255; ++total) {
        unsigned largest = 0;
        for (unsigned j = 1; j < count; ++j)
            if (fractions[j] > fractions[largest])
                largest = j;
        ++n[largest];
        fractions[largest] = -1;
    }
    return n.x | (n.y << 8) | (n.z << 16) | (n.w << 24);
}

inline float influence(float d2, float radius, float strength) {
    if (!(radius > 0) || !(d2 < radius * radius))
        return 0;
    const auto t = 1 - std::sqrt(d2) / radius;
    return strength * t * t * (3 - 2 * t);
}
} // namespace editor::layer_paint

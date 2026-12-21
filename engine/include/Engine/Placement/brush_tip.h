// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>

namespace tour::brush {

// A snapshot, shared across dabs and their undo records. No file or GPU
// dependency during terrain replay, including on another machine.
struct Alpha {
    static constexpr int side = 64;
    std::array<uint8_t, side * side> pixels{};

    float sample(float x, float z) const {
        const float u = std::clamp(x * .5f + .5f, 0.f, 1.f) * (side - 1);
        const float v = std::clamp(z * .5f + .5f, 0.f, 1.f) * (side - 1);
        const int i = std::min(int(u), side - 2), j = std::min(int(v), side - 2);
        const auto row = [&](int y) {
            return std::lerp(float(pixels[y * side + i]), float(pixels[y * side + i + 1]), u - i);
        };
        return std::lerp(row(j), row(j + 1), v - j) / 255.f;
    }
};

struct Tip {
    std::shared_ptr<const Alpha> alpha;
    float angle = 0; // degrees from world +X towards +Z
    int teeth = 5;
    float width = .55f; // fraction of one tooth pitch
    bool invert = false;
    bool follow = true;

    bool valid() const {
        return angle >= -360 && angle <= 360 && teeth >= 2 && teeth <= 24 && width >= .05f &&
               width <= 1;
    }
    Tip oriented(float dx, float dz) const {
        Tip tip = *this;
        if (follow && (dx != 0 || dz != 0))
            tip.angle = std::remainder(angle + std::atan2(dz, dx) * 57.29577951f, 360.f);
        return tip;
    }
};

// Construct once per dab. Local X runs along the stroke and local Z
// crosses the teeth. The caller supplies its own radial falloff.
struct TipSampler {
    const Tip& tip;
    float c, s;
    explicit TipSampler(const Tip& t)
        : tip(t), c(std::cos(t.angle * .01745329252f)), s(std::sin(t.angle * .01745329252f)) {}
    float weight(float dx, float dz, bool rake = false) const {
        if (!rake && !tip.alpha)
            return 1;
        const float x = dx * c + dz * s, z = dz * c - dx * s;
        float w = 1;
        if (tip.alpha) {
            w = tip.alpha->sample(x, z);
            if (tip.invert)
                w = 1 - w;
        }
        if (rake) {
            const float pitch = (z + 1) * .5f * tip.teeth;
            const float d = std::abs(pitch - std::floor(pitch) - .5f) * 2;
            const float t = std::clamp(1 - d / tip.width, 0.f, 1.f);
            w *= t * t * (3 - 2 * t);
        }
        return w;
    }
};

} // namespace tour::brush

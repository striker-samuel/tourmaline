// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>

namespace tour {

// Optional rolling support under a soft surface. Independent of shading
// roughness, friction and restitution. Store one byte per surface.
struct SurfaceBumps {
    uint8_t heightCm = 0;
    struct Sample {
        float height;
        glm::vec2 slope; // partial derivatives along the surface X and Z axes
    };

    // Surface-local metres. Evaluate the same smooth height and gradient
    // everywhere without a texture, a collision mesh or per-body RNG state.
    Sample At(glm::vec2 meters) const {
        if (!heightCm)
            return {0.f, glm::vec2(0)};
        constexpr glm::vec2 u(.8f, .6f), v(-.6f, .8f);
        constexpr float pitch = 1.15f;
        const glm::vec2 p = glm::vec2(glm::dot(meters, u), glm::dot(meters, v)) / pitch;
        // Keep invalid and out-of-range positions out of the signed cell cast.
        if (!(std::abs(p.x) < 2147483648.f && std::abs(p.y) < 2147483648.f))
            return {0.f, glm::vec2(0)};
        const auto cell = glm::floor(p);
        const auto fraction = p - cell;
        const auto w = fraction * fraction * (3.f - 2.f * fraction);
        const auto slope = (6.f / pitch) * fraction * (1.f - fraction);
        const auto hash = [](uint32_t key) {
            key = (key ^ (key >> 16)) * 0x7feb352du;
            key = (key ^ (key >> 15)) * 0x846ca68bu;
            return float(key >> 8) * (1.f / 16777216.f);
        };
        constexpr uint32_t dx = 0x9e3779b9u, dz = 0x85ebca6bu;
        const uint32_t key = uint32_t(int32_t(cell.x)) * dx + uint32_t(int32_t(cell.y)) * dz + 137u;
        const float a = hash(key), b = hash(key + dx), c = hash(key + dz), d = hash(key + dx + dz);
        const float lo = glm::mix(a, b, w.x), hi = glm::mix(c, d, w.x);
        const float h = heightCm * .01f;
        return {h * glm::mix(lo, hi, w.y),
                h * (u * (slope.x * glm::mix(b - a, d - c, w.y)) + v * (slope.y * (hi - lo)))};
    }
};
static_assert(sizeof(SurfaceBumps) == 1);

} // namespace tour

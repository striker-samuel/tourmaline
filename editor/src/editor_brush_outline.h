// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/brush_tip.h>
#include <array>
#include <glm/glm.hpp>

namespace editor::brush {

// Use the pending segment on the map, or the most recent emitted direction
// when the viewport has already deposited its last dab at the cursor.
inline tour::brush::Tip CursorTip(const tour::brush::Tip& tip,
                                  glm::vec2 at,
                                  glm::vec2 last,
                                  glm::vec2 direction) {
    if (last.x < -1e8f)
        return tip;
    if (at != last)
        direction = at - last;
    return tip.oriented(direction.x, direction.y);
}

// The half-alpha contour inside the radius ring, before falloff, depth,
// terrain filters and rounding. Coordinates are normalized world XZ offsets.
// Bound both work and draw-list growth even on a noisy imported mask.
template <class Emit> void AlphaOutline(const tour::brush::Tip& tip, bool rake, Emit emit) {
    const bool masked = tip.alpha || tip.stencil != tour::brush::Stencil::None;
    if (!masked && !rake)
        return;
    const tour::brush::TipSampler sampler(tip);
    if (!masked) {
        // Resolve even narrow rake teeth without a finely sampled field.
        for (int i = 0; i < tip.teeth; ++i) {
            for (float edge : {-tip.width, tip.width}) {
                const float z = (2 * i + 1 + .5f * edge) / tip.teeth - 1;
                const float limit = std::sqrt(std::max(0.f, 1 - z * z));
                const auto point = [&](float x) {
                    return glm::vec2(x * sampler.c - z * sampler.s, x * sampler.s + z * sampler.c);
                };
                // Subdivide long guides to follow the 3D terrain.
                auto a = point(-limit);
                for (int j = 1; j <= 8; ++j) {
                    const auto b = point(limit * (.25f * j - 1));
                    emit(a, b);
                    a = b;
                }
            }
        }
        return;
    }

    // March two rows at a time. Never trace the radial boundary twice.
    // For a rake with a local mask, show the mask boundary. Individual
    // teeth still participate in the affected-sample and popup previews.
    constexpr int grid = 24;
    constexpr float step = 2.f / grid;
    std::array<float, grid + 1> old{}, row{};
    const auto segment = [&](glm::vec2 a, glm::vec2 b) {
        if (glm::dot(a, a) > 1 || glm::dot(b, b) > 1) {
            const auto v = b - a;
            const float vv = glm::dot(v, v);
            if (vv < 1.e-12f)
                return;
            const float t = -glm::dot(a, v) / vv;
            const glm::vec2 p = a + t * v;
            const float d = 1.f - glm::dot(p, p);
            if (d <= 0)
                return;
            const float half = std::sqrt(d / vv);
            const float lo = std::max(0.f, t - half), hi = std::min(1.f, t + half);
            if (lo >= hi)
                return;
            b = a + hi * v;
            a += lo * v;
        }
        if (a != b)
            emit(a, b);
    };
    for (int z = 0; z <= grid; ++z) {
        const float y = z * step - 1;
        for (int x = 0; x <= grid; ++x)
            row[x] = sampler.weight(x * step - 1, y);
        if (z) {
            for (int x = 1; x <= grid; ++x) {
                const std::array<float, 4> f{old[x - 1], old[x], row[x], row[x - 1]};
                const int code =
                    (f[0] >= .5f) | (f[1] >= .5f) << 1 | (f[2] >= .5f) << 2 | (f[3] >= .5f) << 3;
                if (code == 0 || code == 15)
                    continue;
                const float r = x * step - 1;
                const std::array<glm::vec2, 4> p{
                    {{r - step, y - step}, {r, y - step}, {r, y}, {r - step, y}}};
                std::array<glm::vec2, 4> cuts;
                int count = 0;
                for (int i = 0; i < 4; ++i) {
                    const int j = (i + 1) % 4;
                    if ((f[i] >= .5f) != (f[j] >= .5f))
                        cuts[count++] = glm::mix(p[i], p[j], (.5f - f[i]) / (f[j] - f[i]));
                }
                if (count == 4) {
                    // Saddle. Connect the corners on the same side as the center.
                    if ((sampler.weight(r - step * .5f, y - step * .5f) >= .5f) != (f[0] >= .5f))
                        std::swap(cuts[1], cuts[3]);
                    segment(cuts[2], cuts[3]);
                }
                segment(cuts[0], cuts[1]);
            }
        }
        old = row;
    }
}

} // namespace editor::brush

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/brush_tip.h>
#include <Engine/Rendergraph/terrain_hfield.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>

namespace editor::brush {

// A cursor at a cell corner is pitch / sqrt(2) from the nearest sample.
// Merely reaching that sample can leave almost no force after falloff.
// Fit the half-strength core without changing the preset or amplifying
// weak strokes. Alpha, texture, inversion and depth still mask the result.
struct SculptGrid {
    float pitch, quantum, radius;
    bool limited = false;

    SculptGrid(const smvk::terrain::TerrainMeta& m,
               float requested,
               const tour::brush::Tip& tip,
               int operation,
               bool fit)
        : pitch(m.hTileSize / m.hRes), quantum(m.range / 65535.f),
          radius(std::max(requested, .8f * pitch)) {
        const float cap = std::min(8.f * pitch, 256.f);
        if (!fit || radius >= cap)
            return;
        const tour::brush::TipSampler sampler(tip);
        float lo = 0, hi = 1;
        for (int i = 0; i < 12; ++i) {
            const float d = (lo + hi) * .5f;
            if (sampler.falloff(d, operation < 2) >= .5f)
                lo = d;
            else
                hi = d;
        }
        if (!tip.invert && tip.stencil != tour::brush::Stencil::None)
            lo = std::min(lo, tip.stencil == tour::brush::Stencil::Chisel ? .25f : .73f);
        float minimum = pitch * std::sqrt(.5f) / std::max(lo, .001f);
        // Give each rake tooth a full sample across its half-strength width.
        if (operation == 4)
            minimum = std::max(minimum, pitch * tip.teeth / tip.width);
        limited = minimum > cap;
        radius = std::max(radius, std::min(minimum, cap));
    }
};

// One terrain dab. Both the cursor and the write path evaluate the same
// quantized sample changes. Visiting never mutates the field, so smooth
// always reads the complete old neighborhood, including across tile seams.
struct SculptDab {
    glm::vec3 hit;
    float radius, strength;
    int operation;
    bool eraser;
    float flatten;
    tour::brush::Tip tip;

    struct Change {
        uint32_t index;
        uint16_t before, after;
        glm::vec3 position;
    };

    template <class Emit> void visit(const smvk::terrain::TerrainHField& field, Emit emit) const {
        const auto& m = field.meta;
        const float pitch = m.hTileSize / m.hRes;
        const int op = eraser && operation < 2 ? 1 - operation : operation;
        const int w = int(field.tilesPerAxis() * m.hRes);
        const glm::vec2 c =
            (glm::vec2(hit.x, hit.z) - glm::vec2(m.originX, m.originZ)) / pitch - .5f;
        const float r = radius / pitch;
        const tour::brush::TipSampler sampler(tip);
        const float center = tip.depth > 0 ? smvk::terrain::SampleHeight(field, hit.x, hit.z) : 0;
        auto height = [&](int x, int z) {
            return m.baseY + m.range * smvk::terrain::GlobalH01At(field, x, z);
        };
        for (int z = std::max(0, int(c.y - r)); z <= std::min(w - 1, int(c.y + r)); ++z)
            for (int x = std::max(0, int(c.x - r)); x <= std::min(w - 1, int(c.x + r)); ++x) {
                const auto offset = (glm::vec2(x, z) - c) / r;
                const float distance = glm::length(offset);
                if (distance >= 1)
                    continue;
                const float base = smvk::terrain::GlobalH01At(field, x, z);
                const glm::vec3 p(m.originX + (x + .5f) * pitch,
                                  m.baseY + m.range * base,
                                  m.originZ + (z + .5f) * pitch);
                const float weight =
                    sampler.influence(distance, offset.x, offset.y, p.x, p.z, op == 4, op < 2) *
                    sampler.depthMask(p.y - center);
                if (weight == 0)
                    continue;
                float h = p.y;
                if (op < 2 || op == 4)
                    h += (op == 0 || (op == 4 && eraser) ? 1.f : -1.f) * weight * strength;
                else {
                    const float target = op == 2 ? flatten
                                                 : (height(x + 1, z) + height(x - 1, z) +
                                                    height(x, z + 1) + height(x, z - 1)) *
                                                       .25f;
                    h = glm::mix(h, target, weight * std::min(1.f, strength));
                }
                const auto before = uint16_t(std::lround(65535.f * base));
                const auto after =
                    uint16_t(std::lround(65535.f * std::clamp((h - m.baseY) / m.range, 0.f, 1.f)));
                if (before != after)
                    emit(Change{uint32_t(z * w + x), before, after, p});
            }
    }
};

} // namespace editor::brush

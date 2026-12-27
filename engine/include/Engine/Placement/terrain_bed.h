// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/Rendergraph/terrain_quadtree.h>
#include <Engine/Scene/surface_bumps.h>
#include <optional>

namespace tour {

// Stable support surface for authored props. Match the finest terrain grid
// and terrain_grid.hlsli SubcellPoint / TerrainBedOffset. Exclude transient
// tracks, camera-dependent texture displacement, skirts and LOD morphs.
struct TerrainBed {
    float bumps = 0.f;
    std::optional<float> water;

    // Nearby mesh vertices usually share a triangle. Scratch belongs to
    // one read of a single heightfield. Never retain it across sculpt edits.
    struct Triangle {
        glm::vec2 cell{-1.f};
        bool upper = false;
        float a = 0;
        glm::vec2 delta{};
    };

    [[nodiscard]] SurfaceBumps::Sample Sample(const smvk::terrain::TerrainHField& field,
                                              glm::vec2 xz) const {
        Triangle triangle;
        return Sample(field, xz, triangle);
    }

    [[nodiscard]] SurfaceBumps::Sample Sample(const smvk::terrain::TerrainHField& field,
                                              glm::vec2 xz,
                                              Triangle& triangle) const {
        const auto& m = field.meta;
        constexpr float cells = float(terrain_lod::Side - 1);
        const float spacing = m.gBlock / cells;
        const float count = float(smvk::terrain::BlocksPerAxis(m)) * cells;
        const glm::vec2 origin(m.originX, m.originZ);
        const auto grid = glm::clamp((xz - origin) / spacing, 0.f, count);
        // Keep the outside edge on the last real triangle, including its slope.
        const auto cell = glm::min(glm::floor(grid), count - 1.f);
        auto uv = grid - cell;
        const bool upper = uv.x + uv.y > 1.f;
        if (upper)
            uv = 1.f - uv;
        if (triangle.cell != cell || triangle.upper != upper) {
            const auto at = [&](float i, float j) {
                const auto corner = origin + (cell + glm::vec2(i, j)) * spacing;
                return smvk::terrain::SampleHeight(field, corner.x, corner.y);
            };
            const float a = upper ? at(1, 1) : at(0, 0);
            const float b = upper ? at(0, 1) : at(1, 0);
            const float c = upper ? at(1, 0) : at(0, 1);
            triangle = {cell, upper, a, {b - a, c - a}};
        }
        SurfaceBumps::Sample bed{triangle.a + glm::dot(triangle.delta, uv),
                                 triangle.delta / (upper ? -spacing : spacing)};
        if (bumps <= 0.f)
            return bed;

        // Differentiate the shoreline fade as well as the bump itself.
        const float t = water ? glm::clamp((bed.height - *water - .15f) / 1.15f, 0.f, 1.f) : 1.f;
        const float fade = t * t * (3.f - 2.f * t);
        const float derivative = 6.f * t * (1.f - t) / 1.15f;
        const auto bump = SurfaceBumps{100}.At(xz * .25f);
        bed.slope += bumps * (fade * .25f * bump.slope + derivative * bump.height * bed.slope);
        bed.height += bumps * fade * bump.height;
        return bed;
    }
};

} // namespace tour

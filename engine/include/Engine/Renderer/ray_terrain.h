// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Renderer/ray_hull_asset.h>
#include <array>

namespace tour::ray_hulls {
// A single shared grid across the whole height field. Use the same
// diagonal as BuildSurfaceIndices but omit raster stitching skirts.
// The coverage callback selects a ground palette slot, or -1 for a hole.
template<class Height, class Coverage>
bool Ground(Asset& out, std::vector<unsigned>& slots, float x0, float z0,
            float size, unsigned quads, Height height, Coverage coverage) {
    if (!quads || !(size > 0) || !std::isfinite(size) ||
        !std::isfinite(x0) || !std::isfinite(z0))
        return false;
    // Keep the RT copy bounded for exceptionally large authored worlds.
    const unsigned n = std::min(quads, 512u);
    const unsigned row = n + 1;
    const auto offset = [=](float i) { return size * (i / float(n)); };
    out.vertices.reserve(row * row);
    for (unsigned j = 0; j <= n; ++j)
        for (unsigned i = 0; i <= n; ++i) {
            const float x = x0 + offset(float(i)), z = z0 + offset(float(j));
            const float y = height(x, z);
            if (!std::isfinite(y))
                return false;
            out.vertices.push_back({x, y, z});
        }
    std::array<std::vector<uint32_t>, 3> groups;
    for (unsigned j = 0; j < n; ++j)
        for (unsigned i = 0; i < n; ++i) {
            const int slot = coverage(x0 + offset(i + .5f), z0 + offset(j + .5f));
            if (slot < 0)
                continue;
            if (unsigned(slot) >= groups.size())
                return false;
            auto& dst = groups[slot];
            const unsigned a = j * row + i, b = a + 1, c = a + row, d = c + 1;
            dst.insert(dst.end(), {a, c, b, b, c, d});
        }
    for (unsigned i = 0; i < groups.size(); ++i) {
        const auto& g = groups[i];
        if (g.empty())
            continue;
        slots.push_back(i);
        out.ranges.push_back({{}, uint32_t(g.size()), false});
        out.indices.insert(out.indices.end(), g.begin(), g.end());
    }
    return true;
}
} // namespace tour::ray_hulls

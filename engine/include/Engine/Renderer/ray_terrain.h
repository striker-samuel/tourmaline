// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Renderer/ray_ground_asset.h>
#include <array>

namespace tour::ray_hulls {
// A single shared grid across the whole height field. Use the same
// diagonal as BuildSurfaceIndices but omit raster stitching skirts.
// The coverage callback selects a ground palette slot, or -1 for a hole.
template <class Height, class Coverage>
bool GroundGrid(Asset& out,
                std::vector<unsigned>& slots,
                float x0,
                float z0,
                float size,
                unsigned quads,
                Height height,
                Coverage coverage) {
    if (!out.vertices.empty() || !out.indices.empty() || !out.ranges.empty() || !slots.empty() ||
        !quads || !(size > 0) || !std::isfinite(size) || !std::isfinite(x0) || !std::isfinite(z0))
        return false;
    // Keep the RT copy bounded for exceptionally large authored worlds.
    const unsigned n = std::min(quads, GroundHeader::Limit);
    const unsigned row = n + 1;
    const auto offset = [=](float i) { return size * (i / float(n)); };
    out.vertices.reserve(row * row);
    for (unsigned j = 0; j <= n; ++j)
        for (unsigned i = 0; i <= n; ++i) {
            const float x = x0 + offset(float(i)), z = z0 + offset(float(j));
            const float y = height(i, j, x, z);
            if (!std::isfinite(y))
                return false;
            out.vertices.push_back({x, y, z});
        }
    std::array<std::vector<uint32_t>, 3> groups;
    for (unsigned j = 0; j < n; ++j)
        for (unsigned i = 0; i < n; ++i) {
            const int slot = coverage(i, j, x0 + offset(i + .5f), z0 + offset(j + .5f));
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

template <class Height, class Coverage>
bool Ground(Asset& out,
            std::vector<unsigned>& slots,
            float x0,
            float z0,
            float size,
            unsigned quads,
            Height height,
            Coverage coverage) {
    return GroundGrid(
        out,
        slots,
        x0,
        z0,
        size,
        quads,
        [&](unsigned, unsigned, float x, float z) { return height(x, z); },
        [&](unsigned, unsigned, float x, float z) { return coverage(x, z); });
}

// Only the offline tools write this page. Publish the exact same bytes in
// the editor preview and the package, including empty palette groups.
inline bool WriteGround(const Asset& mesh,
                        std::span<const unsigned> slots,
                        unsigned quads,
                        std::vector<uint8_t>& output) {
    GroundHeader header;
    if (!quads || quads > GroundHeader::Limit ||
        mesh.vertices.size() != (quads + 1) * (quads + 1) ||
        mesh.indices.size() > 6 * quads * quads || mesh.ranges.size() != slots.size())
        return false;
    header.quads = quads;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (slots[i] >= header.counts.size() || (i && slots[i] <= slots[i - 1]) ||
            !mesh.ranges[i].count)
            return false;
        header.counts[slots[i]] = mesh.ranges[i].count;
    }
    const size_t positions = sizeof(Point) * mesh.vertices.size();
    const size_t indices = sizeof(uint32_t) * mesh.indices.size();
    std::vector<uint8_t> next(sizeof(header) + positions + indices);
    std::memcpy(next.data(), &header, sizeof(header));
    auto* p = next.data() + sizeof(header);
    std::memcpy(p, mesh.vertices.data(), positions);
    if (indices)
        std::memcpy(p + positions, mesh.indices.data(), indices);
    GroundView check;
    if (!ReadGround(next, check))
        return false;
    output.swap(next);
    return true;
}
} // namespace tour::ray_hulls

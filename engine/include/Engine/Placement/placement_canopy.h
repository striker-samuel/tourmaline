// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/placement_ids.h>
#include <Engine/Placement/placement_terrain.h>
#include <cmath>
#include <limits>
#include <span>
#include <vector>

namespace tour {

struct CanopyConfig {
    static constexpr uint32_t Seed = 0x43414e31;
    static constexpr uint32_t Node = 1;
    static constexpr uint32_t Side = 192;
    static constexpr float MinScale = .72f, MaxScale = 1.12f;
    // Highlands used another 2.5 GiB at 512 slots versus 64. Keep the
    // 8 GiB tier below that allocation, even with multiple views in flight.
    static constexpr uint32_t ResidentLimit(uint64_t localHeapBytes, uint32_t capacity) {
        return localHeapBytes && localHeapBytes <= (8ull << 30) ? std::min(capacity, 128u)
                                                                : capacity;
    }
    static float TileSize(const smvk::terrain::TerrainMeta& meta) {
        return std::min(meta.hTileSize, 1000.f);
    }
    static uint32_t Stride(const smvk::terrain::TerrainMeta& meta) {
        return meta.hTileSize / float(meta.hRes) < 1.f ? 4u : 1u;
    }
};

// Conservatively intersect a padded XZ tile column with all view planes.
// Selected terrain triangles can extend beyond the harvested samples.
// Keep the full feasible Y interval here, leaving the tight height test
// to the GPU after it has resolved the actual roots. A common height is
// necessary, even though the XZ support point can differ for each plane.
inline bool CanopyColumnVisible(glm::vec2 center, glm::vec2 half, const glm::vec4 (&planes)[6]) {
    double low = -std::numeric_limits<double>::infinity(), high = -low;
    for (const auto& p : planes) {
        const double x = double(p.x) * center.x, z = double(p.z) * center.y;
        const double r = std::abs(double(p.x) * half.x) + std::abs(double(p.z) * half.y);
        const double guard = .1 + 1.e-6 * (std::abs(x) + std::abs(z) + std::abs(p.w) + r);
        const double support = x + z + p.w + r + guard;
        if (!std::isfinite(support) || !std::isfinite(p.y))
            return true;
        if (p.y > 0)
            low = std::max(low, -support / p.y);
        else if (p.y < 0)
            high = std::min(high, -support / p.y);
        else if (support < 0)
            return false;
        if (low > high)
            return false;
    }
    return true;
}

// On worlds larger than the resident budget, retain the closest painted
// tiles. Resolve ties by world coordinates, independent of previous ordering.
void PrioritizeCanopyTiles(std::vector<glm::vec4>& tiles, glm::vec2 eye, size_t budget);

// Enumerate the absolute generation grid once, including the same mask
// halo and global stride lattice as BuildWorldTileDomain. A zero window
// contributes no trees even when a candidate samples across a tile border.
bool CollectCanopyTiles(const smvk::terrain::TerrainMeta& meta,
                        const WorldMaskGrid& masks,
                        float haloMeters,
                        std::vector<glm::vec4>& rects);

// Rigid, vertical and fixed in world space. Only the foliage bends in wind.
struct TrunkShape {
    float radius, height;
};
struct TreeCylinder {
    StableID id;
    glm::vec3 root;
    float radius, height;
    uint32_t species;
    float scale;
};

// Source placement only. Visibility and residency are independent.
struct CanopyDecision {
    StableID id{};
    glm::vec2 xz{};
    uint32_t channel{}, standIndex{}, stand{}, species{};
    float density{}, threshold{}, draw{}, scale{};
    bool accepted{};
};

// Returns false for unavailable data. A density rejection is a valid result.
bool InspectCanopyCell(const WorldTileData& data,
                       TileID tile,
                       uint32_t speciesCount,
                       uint32_t index,
                       CanopyDecision& out);

struct TerrainSource;
struct CanopyInspection {
    TileID tile{};
    uint32_t cell{}, speciesCount{};
    CanopyDecision candidate;
};

// On demand only. Reconstruct the containing cell from the same packed
// mask, stand and halo as placement. This does not query visibility.
bool InspectCanopyPoint(const TerrainSource& source, glm::vec2 point, CanopyInspection& out);

// Reconstruct only cells intersecting the requested XZ rectangle. The caller
// can accumulate neighboring tiles without duplicates (half-open extents).
void QueryCanopy(const WorldTileData& data,
                 TileID tile,
                 std::span<const TrunkShape> prototypes,
                 glm::vec2 lo,
                 glm::vec2 hi,
                 std::vector<TreeCylinder>& out);

// Stack-local search for a graph emitter. Accumulate resident tiles in
// any order, keeping the nearest matching tree in the camera's XZ disk.
// The stand filter uses the authored tint byte before per-instance jitter.
struct CanopyAnchor {
    glm::vec3 eye;
    uint32_t speciesMask, standMin, standMax;
    float minGroundY;
    float distanceSq = 8.f * 8.f;
    glm::vec3 ground{};
    bool Consider(const WorldTileData& data, TileID tile, uint32_t speciesCount);
};
} // namespace tour

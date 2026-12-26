// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/placement_ids.h>
#include <Engine/Placement/placement_terrain.h>
#include <span>
#include <vector>

namespace tour {

struct CanopyConfig {
    static constexpr uint32_t Seed = 0x43414e31;
    static constexpr uint32_t Node = 1;
    static constexpr uint32_t Side = 192;
    static constexpr float MinScale = .72f, MaxScale = 1.12f;
    static float TileSize(const smvk::terrain::TerrainMeta& meta) {
        return std::min(meta.hTileSize, 1000.f);
    }
    static uint32_t Stride(const smvk::terrain::TerrainMeta& meta) {
        return meta.hTileSize / float(meta.hRes) < 1.f ? 4u : 1u;
    }
};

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

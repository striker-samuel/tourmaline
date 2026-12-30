// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Tiled-terrain height field (CPU side): the source of truth for sampling,
// G-block baking, and collision/raycast queries.
//
// Layout: 4x4 H-tiles of 1024 RGBA8 (RG16 height, B/A ignored), covering
// worldSize x worldSize from (originX, originZ). Tile (tx,tz) covers
// [ox + tx*hTileSize, ox + (tx+1)*hTileSize). Inside a tile, pixel (px,py)
// centers sit at ox + (px+0.5)*texel, oz + (py+0.5)*texel with py=0 on the
// -Z edge (matches the generator + terrain_pack.h normal convention).
//
// Header-only over caller-owned pixel buffers (std::vector per tile);
// GPU upload lives in the renderer (T2), never here. Sampling clamps to
// the world edge.

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_pack.h>
#include <Engine/Rendergraph/terrain_pages.h>

namespace smvk::terrain {

struct TerrainHField {
    TerrainMeta meta{};
    // Row-major height tiles. TRM3 uses R16_UNORM, TRM2 uses RG in RGBA8.
    std::vector<std::vector<uint8_t>> tiles{};

    // Paged sources keep empty per-tile vectors for the grid dimensions.
    std::shared_ptr<const ::tour::TerrainTileCache> pages{};
    [[nodiscard]] const std::vector<uint8_t>& Tile(size_t i) const {
        return pages ? pages->Sample<0>(i) : tiles[i];
    }

    [[nodiscard]] uint32_t tilesPerAxis() const noexcept {
        return static_cast<uint32_t>(meta.worldSize / meta.hTileSize + 0.5f);
    }
    [[nodiscard]] bool valid() const noexcept {
        const uint32_t n = tilesPerAxis();
        if (tiles.size() != size_t(n) * size_t(n))
            return false;
        const size_t want = meta.HeightBytes();
        if (pages)
            return pages->Matches(tiles.size(), want);
        for (const auto& t : tiles) {
            if (t.size() != want)
                return false;
        }
        return true;
    }
};

// Pixel RG at integer texel (clamped) of one tile's RGBA8 buffer.
[[nodiscard]] inline float TileH01At(const std::vector<uint8_t>& px,
                                     uint32_t res,
                                     int32_t ix,
                                     int32_t iy) noexcept {
    ix = std::clamp(ix, int32_t(0), int32_t(res) - 1);
    iy = std::clamp(iy, int32_t(0), int32_t(res) - 1);
    const size_t o = (size_t(iy) * size_t(res) + size_t(ix)) * 4;
    return DecodeH01(px[o], px[o + 1]);
}

// Height at a GLOBAL integer texel. Unlike tile-local sampling, this reads
// the neighbour across an H-tile boundary (matching the contiguous R16
// GPU atlas and the placement heightfield harvest).
[[nodiscard]] inline float GlobalH01At(const TerrainHField& f, int32_t ix, int32_t iz) {
    const int32_t n = int32_t(f.tilesPerAxis());
    const int32_t res = int32_t(f.meta.hRes);
    const int32_t end = n * res - 1;
    ix = std::clamp(ix, 0, end);
    iz = std::clamp(iz, 0, end);
    const int32_t tx = ix / res, tz = iz / res;
    const auto& px = f.Tile(size_t(tz) * size_t(n) + size_t(tx));
    return f.meta.ReadHeight(px.data(), size_t(iz % res) * res + ix % res) * (1.f / 65535.f);
}

// Normalized height at world XZ: GLOBAL bilinear over texel centers,
// world-edge clamped. Sampling across tile boundaries is continuous and
// agrees with the GPU atlas and the placement-world harvest.
template <class Fetch>
[[nodiscard]] inline float SampleH01With(const TerrainHField& f, float x, float z, Fetch fetch) {
    const float texel = f.meta.hTileSize / float(f.meta.hRes);
    // Float tile coords; clamp the sample point into the world first.
    float lx = std::clamp(x - f.meta.originX, 0.0f, f.meta.worldSize - 1e-4f);
    float lz = std::clamp(z - f.meta.originZ, 0.0f, f.meta.worldSize - 1e-4f);
    // Global grid texels have centers at (i+0.5)*texel.
    const float u = lx / texel - 0.5f;
    const float v = lz / texel - 0.5f;
    int32_t x0 = static_cast<int32_t>(floorf(u));
    int32_t y0 = static_cast<int32_t>(floorf(v));
    const float fx = u - float(x0);
    const float fz = v - float(y0);
    const float h00 = fetch(f, x0, y0);
    const float h10 = fetch(f, x0 + 1, y0);
    const float h01 = fetch(f, x0, y0 + 1);
    const float h11 = fetch(f, x0 + 1, y0 + 1);
    const float hx0 = h00 + (h10 - h00) * fx;
    const float hx1 = h01 + (h11 - h01) * fx;
    return hx0 + (hx1 - hx0) * fz;
}

[[nodiscard]] inline float SampleH01(const TerrainHField& f, float x, float z) {
    return SampleH01With(f, x, z, GlobalH01At);
}

[[nodiscard]] inline float SampleHeight(const TerrainHField& f, float x, float z) {
    return f.meta.baseY + SampleH01(f, x, z) * f.meta.range;
}

[[nodiscard]] inline glm::vec3 SampleNormal(const TerrainHField& f, float x, float z) {
    const float texel = f.meta.hTileSize / float(f.meta.hRes);
    const float hL = SampleHeight(f, x - texel, z);
    const float hR = SampleHeight(f, x + texel, z);
    const float hD = SampleHeight(f, x, z - texel);
    const float hU = SampleHeight(f, x, z + texel);
    return ComputeNormalH(hL, hR, hD, hU, texel);
}

// Exact min/max world-Y over one tile (for G-block AABBs at bake time).
inline void TileMinMax(const std::vector<uint8_t>& px,
                       uint32_t res,
                       float baseY,
                       float range,
                       float& minY,
                       float& maxY) noexcept {
    minY = baseY + range;
    maxY = baseY;
    for (size_t i = 0; i < size_t(res) * size_t(res); ++i) {
        const float h = DecodeH01(px[i * 4], px[i * 4 + 1]);
        const float y = baseY + h * range;
        if (y < minY)
            minY = y;
        if (y > maxY)
            maxY = y;
    }
}

} // namespace smvk::terrain

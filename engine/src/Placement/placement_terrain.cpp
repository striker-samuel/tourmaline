// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "../../shaders/placement_shared.hlsl.h"
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Placement/placement_eval.h>
#include <Engine/Placement/placement_terrain.h>
#include <Engine/WorldPartition/EcotopeCollections.h>

#include <algorithm>
#include <cmath>

namespace tour {
using namespace ::smvk;

HeightfieldData BuildTerrainHeights(const TerrainParams& params) {
    HeightfieldData hf;
    const uint32_t res = std::clamp(params.res, 2u, 512u);
    const float size = std::max(params.size, 1.0f);
    const float height = std::max(params.height, 0.0f);
    const float freq = std::max(params.freq, 1e-4f);
    hf.width = res;
    hf.height = res;
    hf.origin = glm::vec3(params.origin.x, 0.0f, params.origin.y);
    const float sp = size / float(res - 1);
    hf.spacing = glm::vec2(sp, sp);
    hf.heights.resize((size_t)res * res);
    // Rolling hills: two value-noise octaves. Output range [0, height].
    for (uint32_t z = 0; z < res; ++z) {
        for (uint32_t x = 0; x < res; ++x) {
            const float wx = params.origin.x + float(x) * sp;
            const float wz = params.origin.y + float(z) * sp;
            const float n1 = ValueNoise2D(wx * freq, wz * freq, params.seed);
            const float n2 = ValueNoise2D(
                wx * freq * 3.7f + 11.3f, wz * freq * 3.7f + 7.1f, params.seed ^ 0x9e3779b9ULL);
            hf.heights[(size_t)z * res + x] = height * (0.7f * n1 + 0.3f * n2);
        }
    }
    return hf;
}

bool BuildTerrainUpload(const TerrainParams& params, MeshData& out) {
    // Single-node terrain == a 1x1 group tile (shared code path).
    TerrainGroupData g;
    g.params = params;
    g.tilesX = 1;
    g.tilesZ = 1;
    g.heights = BuildTerrainHeights(params);
    return BuildTerrainTileUpload(g, 0, 0, out);
}

// ---------------------------------------------------------------------------
// Terrain groups: tiles + painting
// ---------------------------------------------------------------------------

void TerrainTileRange(const TerrainGroupData& g,
                      uint32_t tx,
                      uint32_t tz,
                      uint32_t& x0,
                      uint32_t& x1,
                      uint32_t& z0,
                      uint32_t& z1) {
    const uint32_t res = g.heights.width; // global samples per side
    const uint32_t tX = std::max(1u, g.tilesX);
    const uint32_t tZ = std::max(1u, g.tilesZ);
    // Inclusive sample split of the res-1 intervals; neighbours share the
    // edge sample so heights are continuous across tile borders.
    x0 = tx * (res - 1) / tX;
    x1 = (tx + 1 == tX) ? res - 1 : (tx + 1) * (res - 1) / tX;
    z0 = tz * (res - 1) / tZ;
    z1 = (tz + 1 == tZ) ? res - 1 : (tz + 1) * (res - 1) / tZ;
}

glm::vec2 TerrainTileOrigin(const TerrainGroupData& g, uint32_t tx, uint32_t tz) {
    uint32_t x0, x1, z0, z1;
    TerrainTileRange(g, tx, tz, x0, x1, z0, z1);
    // The tile's group-local XZ offset: its actual first sample (NOT the
    // even metric split — see the header contract). Uses the same
    // per-axis spacing as BuildTerrainTileUpload so tile tx's last column
    // lands exactly on tile tx+1's first column.
    return glm::vec2(float(x0) * g.heights.spacing.x, float(z0) * g.heights.spacing.y);
}

bool BuildTerrainTileUpload(const TerrainGroupData& g, uint32_t tx, uint32_t tz, MeshData& out) {
    out = MeshData{};
    const HeightfieldData& hf = g.heights;
    const uint32_t res = hf.width;
    if (res < 2 || !hf.valid())
        return false;
    const uint32_t tX = std::max(1u, g.tilesX);
    const uint32_t tZ = std::max(1u, g.tilesZ);
    if (tx >= tX || tz >= tZ)
        return false;
    // A tile needs >= TWO samples per axis (one interval): a finer split
    // divides by w-1 == 0 for the UVs below. The interval split
    // guarantees every tile spans >= 1 interval exactly when
    // tiles <= intervals per axis.
    if (tX > res - 1 || tZ > res - 1)
        return false;
    uint32_t x0, x1, z0, z1;
    TerrainTileRange(g, tx, tz, x0, x1, z0, z1);
    const uint32_t w = x1 - x0 + 1;
    const uint32_t h = z1 - z0 + 1;
    // Belt-and-braces: never emit a one-sample tile even if the split
    // math above ever drifts.
    if (w < 2 || h < 2)
        return false;
    // Per-axis spacing (equal for every producer today; kept per-axis so
    // non-square spacing would still seam correctly).
    const float spx = hf.spacing.x;
    const float spz = hf.spacing.y;
    const float invW = 1.0f / float(w - 1);
    const float invH = 1.0f / float(h - 1);
    out.vertices.reserve((size_t)w * h);
    out.indices.reserve((size_t)(w - 1) * (h - 1) * 6);
    glm::vec3 mn(1e30f), mx(-1e30f);
    for (uint32_t z = 0; z < h; ++z) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t gx = x0 + x, gz = z0 + z;
            const float lx = float(x) * spx;
            const float lz = float(z) * spz;
            // Normals sample the GLOBAL field so edge verts match across
            // neighbouring tiles (same absolute XZ -> same central diff).
            const float wx = hf.origin.x + float(gx) * spx;
            const float wz = hf.origin.z + float(gz) * spz;
            const float hgt = hf.heights[(size_t)gz * res + gx];
            const glm::vec3 n = hf.sampleNormal(wx, wz);
            glm::vec3 t = glm::cross(glm::vec3(0, 1, 0), n);
            if (glm::dot(t, t) < 1e-8f)
                t = glm::vec3(1, 0, 0);
            t = glm::normalize(t);
            MeshVertex v{};
            v.pos = glm::vec3(lx, hgt, lz);
            v.color = glm::vec4(1.0f);
            v.texCoord = glm::vec2(float(x) * invW, float(z) * invH);
            v.normal = n;
            v.tangent = glm::vec4(t, 1.0f);
            out.vertices.push_back(v);
            mn.x = std::min(mn.x, v.pos.x);
            mn.y = std::min(mn.y, v.pos.y);
            mn.z = std::min(mn.z, v.pos.z);
            mx.x = std::max(mx.x, v.pos.x);
            mx.y = std::max(mx.y, v.pos.y);
            mx.z = std::max(mx.z, v.pos.z);
        }
    }
    for (uint32_t z = 0; z + 1 < h; ++z) {
        for (uint32_t x = 0; x + 1 < w; ++x) {
            const uint32_t a = z * w + x;
            const uint32_t b = a + 1;
            const uint32_t c = a + w;
            const uint32_t d = c + 1;
            // Up-facing winding for +Y-up counter-clockwise front faces.
            out.indices.insert(out.indices.end(), {a, c, b, b, c, d});
        }
    }
    Surface s{};
    s.firstIndex = 0;
    s.indexCount = (uint32_t)out.indices.size();
    s.baseVertex = 0;
    out.surfaces.push_back(s);
    out.aabbMin = mn;
    out.aabbMax = mx;
    return true;
}

void TerrainBrushBox(const TerrainGroupData& g,
                     float wx,
                     float wz,
                     float radius,
                     uint32_t& x0,
                     uint32_t& x1,
                     uint32_t& z0,
                     uint32_t& z1) {
    const HeightfieldData& hf = g.heights;
    const uint32_t res = hf.width;
    const float sp = hf.spacing.x;
    // Grid coords of the stamp center, rounded outward by the radius.
    const float cx = (wx - hf.origin.x) / sp;
    const float cz = (wz - hf.origin.z) / sp;
    const float r = std::max(radius, 0.0f) / sp;
    auto clampIdx = [&](int64_t v) {
        return uint32_t(std::clamp(v, int64_t(0), int64_t(res - 1)));
    };
    x0 = clampIdx(int64_t(std::floor(cx - r)));
    x1 = clampIdx(int64_t(std::ceil(cx + r)));
    z0 = clampIdx(int64_t(std::floor(cz - r)));
    z1 = clampIdx(int64_t(std::ceil(cz + r)));
}

void TerrainBrushStamp(TerrainGroupData& g,
                       TerrainBrushOp op,
                       float wx,
                       float wz,
                       float radius,
                       float strength,
                       float target,
                       const brush::Tip& tip) {
    const brush::TipSampler sampler(tip);
    HeightfieldData& hf = g.heights;
    const uint32_t res = hf.width;
    const float sp = hf.spacing.x;
    uint32_t x0, x1, z0, z1;
    TerrainBrushBox(g, wx, wz, radius, x0, x1, z0, z1);
    const float cx = (wx - hf.origin.x) / sp;
    const float cz = (wz - hf.origin.z) / sp;
    const float r = std::max(radius / sp, 1e-4f);
    const float amount = std::clamp(strength, -1e6f, 1e6f);
    const float center = tip.depth > 0 ? hf.sampleHeight(wx, wz) : 0;
    const bool displace = op == TerrainBrushOp::Raise || op == TerrainBrushOp::Lower;
    // Smooth reads a pre-stamp snapshot so one stamp's result never
    // depends on its own writes (deterministic replay, safe undo boxes).
    std::vector<float> snapshot;
    if (op == TerrainBrushOp::Smooth)
        snapshot = hf.heights;
    for (uint32_t z = z0; z <= z1; ++z) {
        for (uint32_t x = x0; x <= x1; ++x) {
            const float dx = float(x) - cx;
            const float dz = float(z) - cz;
            const float dist = std::sqrt(dx * dx + dz * dz);
            if (dist >= r)
                continue;
            float& h = hf.heights[(size_t)z * res + x];
            const float f = sampler.influence(dist / r,
                                              dx / r,
                                              dz / r,
                                              hf.origin.x + x * sp,
                                              hf.origin.z + z * sp,
                                              op == TerrainBrushOp::Rake,
                                              displace) *
                            sampler.depthMask(h - center);
            if (f == 0)
                continue;
            switch (op) {
            case TerrainBrushOp::Raise:
                h += amount * f;
                break;
            case TerrainBrushOp::Rake:
            case TerrainBrushOp::Lower:
                h -= amount * f;
                break;
            case TerrainBrushOp::Flatten: {
                const float k = f * std::clamp(amount, 0.0f, 1.0f);
                h += (target - h) * k;
                break;
            }
            case TerrainBrushOp::Smooth: {
                // 3x3 box average over the pre-stamp snapshot.
                float acc = 0.0f;
                int n = 0;
                for (int dz2 = -1; dz2 <= 1; ++dz2)
                    for (int dx2 = -1; dx2 <= 1; ++dx2) {
                        const int64_t sx = int64_t(x) + dx2;
                        const int64_t sz = int64_t(z) + dz2;
                        if (sx < 0 || sz < 0 || sx >= int64_t(res) || sz >= int64_t(res))
                            continue;
                        acc += snapshot[(size_t)sz * res + (size_t)sx];
                        ++n;
                    }
                if (n > 0) {
                    const float k = f * std::clamp(amount, 0.0f, 1.0f);
                    h += (acc / float(n) - h) * k;
                }
                break;
            }
            }
            // Terrains have no overhangs: clamp to a sane height range.
            h = std::clamp(h, -4096.0f, 4096.0f);
        }
    }
}

void TerrainBrushTouchedTiles(uint32_t x0,
                              uint32_t x1,
                              uint32_t z0,
                              uint32_t z1,
                              uint32_t res,
                              uint32_t tilesX,
                              uint32_t tilesZ,
                              std::vector<uint32_t>& outTiles) {
    outTiles.clear();
    const uint32_t tX = std::max(1u, tilesX);
    const uint32_t tZ = std::max(1u, tilesZ);
    if (res < 2 || x1 < x0 || z1 < z0)
        return;
    // A tile is touched when the box overlaps its inclusive sample range.
    for (uint32_t tz = 0; tz < tZ; ++tz) {
        for (uint32_t tx = 0; tx < tX; ++tx) {
            const uint32_t tx0 = tx * (res - 1) / tX;
            const uint32_t tx1 = (tx + 1 == tX) ? res - 1 : (tx + 1) * (res - 1) / tX;
            const uint32_t tz0 = tz * (res - 1) / tZ;
            const uint32_t tz1 = (tz + 1 == tZ) ? res - 1 : (tz + 1) * (res - 1) / tZ;
            if (x1 >= tx0 && x0 <= tx1 && z1 >= tz0 && z0 <= tz1)
                outTiles.push_back(tx | (tz << 16));
        }
    }
}

bool TerrainRaycast(const HeightfieldData& hf,
                    const glm::vec3& o,
                    const glm::vec3& d,
                    float maxDist,
                    float& t) {
    if (!hf.valid() || !(maxDist > 0.0f))
        return false;
    // Clip the segment [0, maxDist] to the heightfield's XZ domain FIRST.
    // sampleHeight() edge-clamps OUTSIDE reads, so an unclipped march
    // would hit the boundary wall extruded to infinity — a ray starting
    // outside and below the boundary height would report a false t = 0.
    // Hits only exist inside the domain.
    const float minX = hf.origin.x;
    const float maxX = hf.origin.x + float(hf.width - 1) * hf.spacing.x;
    const float minZ = hf.origin.z;
    const float maxZ = hf.origin.z + float(hf.height - 1) * hf.spacing.y;
    float sLo = 0.0f;
    float sHi = maxDist;
    const float pos[2] = {o.x, o.z};
    const float dir[2] = {d.x, d.z};
    const float lo[2] = {minX, minZ};
    const float hi[2] = {maxX, maxZ};
    for (int a = 0; a < 2; ++a) {
        if (std::abs(dir[a]) < 1e-9f) {
            if (pos[a] < lo[a] || pos[a] > hi[a])
                return false; // parallel to this wall + outside: never over
            continue;
        }
        float ta0 = (lo[a] - pos[a]) / dir[a];
        float ta1 = (hi[a] - pos[a]) / dir[a];
        if (ta0 > ta1)
            std::swap(ta0, ta1);
        sLo = std::max(sLo, ta0);
        sHi = std::min(sHi, ta1);
        if (sLo > sHi)
            return false; // the segment never enters the domain
    }
    // March in ~half-sample steps (terrain detail scale), then refine by
    // bisection. The LAST sample lands exactly on the clipped segment end
    // (the domain exit or maxDist, whichever comes first) so the endpoint
    // is ALWAYS evaluated — a ray shorter than one step, or a maxDist
    // that is not a step multiple, still tests its full length.
    const float step = std::max(hf.spacing.x * 0.5f, 0.1f);
    const glm::vec3 p0 = o + d * sLo;
    float tPrev = sLo;
    if (p0.y - hf.sampleHeight(p0.x, p0.z) <= 0.0f) {
        t = sLo;
        return true; // enters the domain at/below the surface
    }
    const uint32_t steps = uint32_t(std::max((sHi - sLo) / step, 1.0f));
    for (uint32_t i = 1; i <= steps; ++i) {
        const float ti = (i == steps) ? sHi : sLo + float(i) * step;
        const glm::vec3 p = o + d * ti;
        if (p.y - hf.sampleHeight(p.x, p.z) <= 0.0f) {
            // Bisection refine between tPrev (above) and ti (below).
            float lo2 = tPrev, hi2 = ti;
            for (int k = 0; k < 12; ++k) {
                const float mid = 0.5f * (lo2 + hi2);
                const glm::vec3 pm = o + d * mid;
                if (pm.y - hf.sampleHeight(pm.x, pm.z) <= 0.0f)
                    hi2 = mid;
                else
                    lo2 = mid;
            }
            t = hi2;
            return true;
        }
        tPrev = ti;
    }
    return false;
}

void TerrainCopyBox(const TerrainGroupData& g,
                    uint32_t x0,
                    uint32_t x1,
                    uint32_t z0,
                    uint32_t z1,
                    std::vector<float>& outBox,
                    uint32_t& boxW,
                    uint32_t& boxH) {
    const uint32_t res = g.heights.width;
    boxW = x1 - x0 + 1;
    boxH = z1 - z0 + 1;
    outBox.resize(size_t(boxW) * boxH);
    for (uint32_t z = 0; z < boxH; ++z)
        for (uint32_t x = 0; x < boxW; ++x)
            outBox[(size_t)z * boxW + x] = g.heights.heights[(size_t)(z0 + z) * res + (x0 + x)];
}

void TerrainWriteBox(TerrainGroupData& g,
                     uint32_t x0,
                     uint32_t x1,
                     uint32_t z0,
                     uint32_t z1,
                     const std::vector<float>& box,
                     uint32_t boxW) {
    const uint32_t res = g.heights.width;
    const uint32_t boxH = z1 - z0 + 1;
    for (uint32_t z = 0; z < boxH; ++z)
        for (uint32_t x = 0; x < boxW && x <= x1 - x0; ++x)
            g.heights.heights[(size_t)(z0 + z) * res + (x0 + x)] = box[(size_t)z * boxW + x];
}

// ---------------------------------------------------------------------------
// WORLD-TILE BRIDGE (see placement_terrain.h's contract block)
// ---------------------------------------------------------------------------
namespace {

// The inclusive world-texel window covering [rectMin, rectMax) (+/- halo),
// clamped to the world's texel grid. Returns false when the rect lies
// entirely outside the world.
bool WorldTexelWindow(const smvk::terrain::TerrainMeta& meta,
                      float texel,
                      const glm::vec2& rectMin,
                      const glm::vec2& rectMax,
                      int32_t halo,
                      uint32_t worldTexels,
                      int32_t& ix0,
                      int32_t& ix1,
                      int32_t& iz0,
                      int32_t& iz1) {
    ix0 = (int32_t)std::floor((rectMin.x - meta.originX) / texel) - halo;
    ix1 = (int32_t)std::ceil((rectMax.x - meta.originX) / texel) - 1 + halo;
    iz0 = (int32_t)std::floor((rectMin.y - meta.originZ) / texel) - halo;
    iz1 = (int32_t)std::ceil((rectMax.y - meta.originZ) / texel) - 1 + halo;
    ix0 = std::max(ix0, 0);
    iz0 = std::max(iz0, 0);
    ix1 = std::min(ix1, (int32_t)worldTexels - 1);
    iz1 = std::min(iz1, (int32_t)worldTexels - 1);
    return ix1 >= ix0 && iz1 >= iz0;
}

} // namespace

bool HarvestWorldHeightfield(const smvk::terrain::TerrainHField& field,
                             const glm::vec2& rectMin,
                             const glm::vec2& rectMax,
                             uint32_t halo,
                             HeightfieldData& out,
                             uint32_t stride) {
    out = HeightfieldData{};
    if (!field.valid())
        return false;
    const auto& meta = field.meta;
    const uint32_t n = field.tilesPerAxis();
    if (n == 0 || meta.hRes == 0)
        return false;
    const float texel = meta.hTileSize / float(meta.hRes);
    const uint32_t worldTexels = uint32_t(std::lround(meta.worldSize / texel));
    int32_t ix0, ix1, iz0, iz1;
    if (!WorldTexelWindow(
            meta, texel, rectMin, rectMax, int32_t(halo), worldTexels, ix0, ix1, iz0, iz1))
        return false;
    if (!stride || stride > worldTexels)
        return false;
    // Snap to the global sample lattice, including the shared halo.
    ix0 -= ix0 % int32_t(stride);
    iz0 -= iz0 % int32_t(stride);
    const uint32_t w = uint32_t(ix1 - ix0) / stride + 1;
    const uint32_t h = uint32_t(iz1 - iz0) / stride + 1;
    out.width = w;
    out.height = h;
    // +half a texel: placement texel i == world texel (base+i)'s CENTER
    // (the documented convention bridge).
    out.origin = glm::vec3(meta.originX + (float(ix0) + 0.5f) * texel,
                           0.0f,
                           meta.originZ + (float(iz0) + 0.5f) * texel);
    out.spacing = glm::vec2(texel * float(stride));
    out.heights.resize((size_t)w * h);
    for (uint32_t row = 0; row < h; ++row) {
        const uint32_t iz = uint32_t(iz0) + row * stride;
        for (uint32_t col = 0; col < w;) {
            const uint32_t ix = uint32_t(ix0) + col * stride;
            const auto& tile = field.Tile(size_t(iz / meta.hRes) * n + ix / meta.hRes);
            const uint32_t start = ix % meta.hRes;
            const size_t base = size_t(iz % meta.hRes) * meta.hRes + start;
            const uint32_t count = std::min(w - col, 1u + (meta.hRes - 1u - start) / stride);
            // Preserve the cooked height scale and the shared halo lattice.
            for (uint32_t j = 0; j < count; ++j)
                out.heights[size_t(row) * w + col + j] =
                    meta.baseY +
                    (meta.ReadHeight(tile.data(), base + j * stride) * (1.f / 65535.f)) *
                        meta.range;
            col += count;
        }
    }
    return out.valid();
}

bool HarvestWorldEcotope(const smvk::terrain::TerrainMeta& meta,
                         const WorldMaskGrid& masks,
                         const glm::vec2& rectMin,
                         const glm::vec2& rectMax,
                         EcotopeMaskData& out,
                         uint32_t halo,
                         uint32_t stride,
                         uint32_t maskChannel) {
    out = EcotopeMaskData{};
    if (!masks.Valid() || (maskChannel != UINT32_MAX && maskChannel >= 4))
        return false;
    const float texel = meta.gBlock / float(masks.tileRes);
    const uint32_t worldTexels = masks.tilesPerAxis * masks.tileRes;
    int32_t ix0, ix1, iz0, iz1;
    if (!WorldTexelWindow(
            meta, texel, rectMin, rectMax, int32_t(halo), worldTexels, ix0, ix1, iz0, iz1))
        return false;
    if (!stride || stride > worldTexels)
        return false;
    // Snap to the global sample lattice, including the shared halo.
    ix0 -= ix0 % int32_t(stride);
    iz0 -= iz0 % int32_t(stride);
    const uint32_t w = uint32_t(ix1 - ix0) / stride + 1;
    const uint32_t h = uint32_t(iz1 - iz0) / stride + 1;
    out.width = w;
    out.height = h;
    out.channels = maskChannel == UINT32_MAX ? 4u : 1u;
    out.origin = glm::vec2(meta.originX + (float(ix0) + 0.5f) * texel,
                           meta.originZ + (float(iz0) + 0.5f) * texel);
    out.spacing = glm::vec2(texel * float(stride));
    out.weights.resize(size_t(out.channels) * h * w);
    // Keep a page lease for each contiguous run, including partial tiles
    // and halos. Resolve the packed channel offsets once per column.
    const uint32_t size = masks.tileRes;
    std::vector<std::array<size_t, 4>> columns(size);
    const auto origin = masks.resolution.MaskOffsets(0, 0, size);
    for (uint32_t x = 0; x < size; ++x) {
        columns[x] = masks.resolution.MaskOffsets(x, 0, size);
        for (size_t c = 0; c < 4; ++c)
            columns[x][c] -= origin[c];
    }
    for (uint32_t row = 0; row < h;) {
        const uint32_t z = uint32_t(iz0) + row * stride;
        const uint32_t rows = std::min(h - row, 1u + (size - 1u - z % size) / stride);
        for (uint32_t col = 0; col < w;) {
            const uint32_t x = uint32_t(ix0) + col * stride;
            const auto& tile = masks.Tile(size_t(z / size) * masks.tilesPerAxis + x / size);
            const uint32_t start = x % size;
            const uint32_t count = std::min(w - col, 1u + (size - 1u - start) / stride);
            for (uint32_t r = 0; r < rows; ++r) {
                const auto line = masks.resolution.MaskOffsets(0, z % size + r * stride, size);
                for (uint32_t plane = 0; plane < out.channels; ++plane) {
                    const uint32_t c = maskChannel == UINT32_MAX ? plane : maskChannel;
                    const auto* src = tile.data() + line[c];
                    float* dst = out.weights.data() + (size_t(plane) * h + row + r) * w + col;
                    for (uint32_t j = 0; j < count; ++j)
                        dst[j] = float(src[columns[start + j * stride][c]]) * (1.f / 255.f);
                }
            }
            col += count;
        }
        row += rows;
    }
    return out.valid();
}

bool BuildWorldTileDomain(const smvk::terrain::TerrainHField& field,
                          const WorldMaskGrid& masks,
                          float tileSize,
                          int32_t tileX,
                          int32_t tileZ,
                          float haloMeters,
                          WorldTileData& out,
                          uint32_t stride,
                          uint32_t maskChannel) {
    out = WorldTileData{};
    if (tileSize <= 0.0f || !field.valid() || !masks.Valid())
        return false;
    const auto& meta = field.meta;
    const glm::vec2 rectMin(float(tileX) * tileSize, float(tileZ) * tileSize);
    const glm::vec2 rectMax = rectMin + glm::vec2(tileSize);
    // The world-rect bounds check (the harvest clamps interiors, but a
    // fully-outside tile refuses honestly).
    const glm::vec2 worldMin(meta.originX, meta.originZ);
    const glm::vec2 worldMax = worldMin + glm::vec2(meta.worldSize);
    if (rectMax.x <= worldMin.x || rectMax.y <= worldMin.y || rectMin.x >= worldMax.x ||
        rectMin.y >= worldMax.y)
        return false;
    // Heights: the tile rect + the halo (in texels — the window grows
    // so the normals' central differences stay interior).
    const float texel = meta.hTileSize / float(meta.hRes);
    const uint32_t halo = haloMeters > 0.0f ? uint32_t(std::ceil(haloMeters / texel)) : 0;
    if (!HarvestWorldHeightfield(field,
                                 rectMin,
                                 rectMax,
                                 stride > 1 ? std::max(halo, stride) : halo,
                                 out.heights,
                                 stride))
        return false;
    // The domain extent = the HALF-OPEN tile rect (candidates live in
    // [min, max); the window around it is read-only halo).
    out.domain.field = &out.heights;
    out.domain.extentMin = rectMin;
    out.domain.extentMax = rectMax;
    // Keep a paint halo too: without it, bilinear samples within the
    // last half-texel of each placement tile clamp to different edge
    // values, causing visible instance-density seams between tiles.
    const float maskTexel = meta.gBlock / float(masks.tileRes);
    const uint32_t maskHalo = haloMeters > 0.0f ? uint32_t(std::ceil(haloMeters / maskTexel)) : 1u;
    if (!HarvestWorldEcotope(meta,
                             masks,
                             rectMin,
                             rectMax,
                             out.eco,
                             std::max(maskHalo, stride),
                             stride,
                             maskChannel))
        return false;

    // A generation tile and a painted terrain block need not have the same
    // extent or origin. Sample the centre of each group of placement cells.
    if (masks.canopySource) {
        using C = worldchannels::EcotopeCollections;
        const auto& src = masks.canopySource->tiles;
        const size_t width = masks.tilesPerAxis;
        static_assert(C::StandSide * 6 == CanopyConfig::Side && CanopyConfig::Side == 192);
        if (src.size() != width * width || !(meta.gBlock > 0))
            return false;
        const auto coord = [&](float origin, uint32_t i) {
            const double p =
                (double(origin) * C::StandSide + (double(i) + .5) * tileSize) / meta.gBlock;
            return size_t(std::clamp(std::floor(p), 0., double(width * C::StandSide - 1)));
        };
        for (uint32_t j = 0; j < C::StandSide; ++j) {
            const auto z = coord(rectMin.y - worldMin.y, j);
            for (uint32_t i = 0; i < C::StandSide; ++i) {
                const auto x = coord(rectMin.x - worldMin.x, i);
                const auto& grid = src[(z / C::StandSide) * width + x / C::StandSide].stands;
                if (grid.empty())
                    continue;
                if (grid.size() != C::StandCount)
                    return false;
                if (out.stands.empty())
                    out.stands.resize(C::StandCount);
                out.stands[j * C::StandSide + i] =
                    grid[(z % C::StandSide) * C::StandSide + x % C::StandSide];
            }
        }
    }
    return true;
}

void PrioritizeCanopyTiles(std::vector<glm::vec4>& tiles, glm::vec2 eye, size_t budget) {
    if (tiles.size() <= budget)
        return;
    const auto distance = [eye](glm::vec4 rect) {
        const auto d = glm::vec2(rect.x + rect.z, rect.y + rect.w) * .5f - eye;
        return glm::dot(d, d);
    };
    std::partial_sort(
        tiles.begin(), tiles.begin() + budget, tiles.end(), [&](glm::vec4 a, glm::vec4 b) {
            const auto da = distance(a), db = distance(b);
            if (da != db)
                return da < db;
            return a.x != b.x ? a.x < b.x : a.y < b.y;
        });
}

bool CollectCanopyTiles(const smvk::terrain::TerrainMeta& meta,
                        const WorldMaskGrid& masks,
                        float haloMeters,
                        std::vector<glm::vec4>& rects) {
    rects.clear();
    const float size = CanopyConfig::TileSize(meta);
    if (!masks.Valid() || !(meta.gBlock > 0) || !(size > 0) || !meta.hRes ||
        !(meta.worldSize > 0) || !std::isfinite(meta.worldSize) || !std::isfinite(meta.originX) ||
        !std::isfinite(meta.originZ))
        return false;
    const auto stride = CanopyConfig::Stride(meta);
    const float texel = meta.gBlock / float(masks.tileRes);
    const auto halo = haloMeters > 0 ? uint32_t(std::ceil(haloMeters / texel)) : 1u;
    const int x0 = int(std::floor(meta.originX / size));
    const int z0 = int(std::floor(meta.originZ / size));
    const int x1 = int(std::ceil((meta.originX + meta.worldSize) / size));
    const int z1 = int(std::ceil((meta.originZ + meta.worldSize) / size));
    for (int z = z0; z < z1; ++z) {
        for (int x = x0; x < x1; ++x) {
            const glm::vec2 lo(float(x) * size, float(z) * size);
            EcotopeMaskData mask;
            if (!HarvestWorldEcotope(
                    meta, masks, lo, lo + size, mask, std::max(halo, stride), stride, 1)) {
                rects.clear();
                return false;
            }
            if (std::any_of(
                    mask.weights.begin(), mask.weights.end(), [](float v) { return v > 0; }))
                rects.emplace_back(lo, lo + size);
        }
    }
    return true;
}

static bool ValidCanopySource(const WorldTileData& data, uint32_t count) {
    using C = worldchannels::EcotopeCollections;
    return count && data.eco.valid() && data.heights.valid() &&
           glm::all(glm::greaterThan(data.domain.extentMax, data.domain.extentMin)) &&
           (data.stands.empty() || (count <= C::MaxCanopy && data.stands.size() == C::StandCount));
}

// Keep the reciprocal rounded before multiplying. Dividing instead can move a
// sample across a density bin. GPU harvests use plane zero, gameplay uses green.
struct CanopySampler {
    const WorldTileData& data;
    TileID tile;
    uint32_t channel = data.eco.channels == 1 ? 0u : 1u;
    glm::vec2 invSpacing = 1.f / data.eco.spacing;

    glm::uvec4 ID(uint32_t index) const {
        return placement_shared::PlacementMakeStableID(
            CanopyConfig::Seed, 0, CanopyConfig::Node, {tile.x, tile.y, tile.z}, 0, index);
    }

    glm::vec2 Position(glm::uvec4 id, uint32_t index) const {
        return placement_shared::CanopyXZ(
            id, index, CanopyConfig::Side, data.domain.extentMin, data.domain.extentMax);
    }

    float Density(glm::vec2 p) const {
        const auto texel = (p - data.eco.origin) * invSpacing;
        return data.eco.SampleTexel(channel, texel.x, texel.y);
    }

    uint32_t Mix(uint32_t index) const {
        return data.stands.empty() ? 0u : data.stands[placement_shared::CanopyStandIndex(index)];
    }
};

bool InspectCanopyCell(const WorldTileData& data,
                       TileID tile,
                       uint32_t speciesCount,
                       uint32_t index,
                       CanopyDecision& out) {
    using namespace placement_shared;
    out = {};
    if (index >= CanopyConfig::Side * CanopyConfig::Side ||
        !ValidCanopySource(data, speciesCount) ||
        speciesCount > worldchannels::EcotopeCollections::MaxCanopy)
        return false;
    const CanopySampler sampler{data, tile};
    const auto id = sampler.ID(index);
    out.id = {{id.x, id.y, id.z, id.w}};
    out.xz = sampler.Position(id, index);
    out.channel = sampler.channel;
    out.density = sampler.Density(out.xz);
    out.threshold = CanopyThreshold(out.density);
    out.draw = CanopyDensityDraw(id);
    out.accepted = CanopyAccept(id, out.density);
    if (out.accepted) {
        out.standIndex = CanopyStandIndex(index);
        out.stand = sampler.Mix(index);
        out.species = CanopySpecies(id, speciesCount, out.stand);
        out.scale = CanopyScale(id, CanopyConfig::MinScale, CanopyConfig::MaxScale);
    }
    return true;
}

// The collision query and source anchors use the same cell, density and
// stand lookup. Neither path depends on append order or on GPU readback.
template <typename Visitor>
static void VisitCanopy(const WorldTileData& data,
                        TileID tile,
                        uint32_t speciesCount,
                        glm::vec2 lo,
                        glm::vec2 hi,
                        Visitor visit) {
    using namespace placement_shared;
    const auto a = data.domain.extentMin, b = data.domain.extentMax;
    if (!ValidCanopySource(data, speciesCount) || glm::any(glm::lessThanEqual(hi, lo)) ||
        glm::any(glm::lessThanEqual(hi, a)) || glm::any(glm::greaterThanEqual(lo, b)))
        return;
    const CanopySampler sampler{data, tile};
    constexpr int side = CanopyConfig::Side;
    const auto cells = [&](glm::vec2 p) {
        return glm::ivec2(glm::clamp((p - a) / (b - a), 0.f, 1.f) * float(side));
    };
    const auto first = glm::max(cells(lo) - 1, glm::ivec2(0));
    const auto last = glm::min(cells(hi) + 1, glm::ivec2(side));
    for (int z = first.y; z < last.y; ++z)
        for (int x = first.x; x < last.x; ++x) {
            const uint32_t index = z * side + x;
            const auto id = sampler.ID(index);
            const auto p = sampler.Position(id, index);
            if (glm::any(glm::lessThan(p, lo)) || glm::any(glm::greaterThanEqual(p, hi)) ||
                !CanopyAccept(id, sampler.Density(p)))
                continue;
            const auto mix = sampler.Mix(index);
            visit(id, p, mix, CanopySpecies(id, speciesCount, mix));
        }
}

void QueryCanopy(const WorldTileData& data,
                 TileID tile,
                 std::span<const TrunkShape> prototypes,
                 glm::vec2 lo,
                 glm::vec2 hi,
                 std::vector<TreeCylinder>& out) {
    using namespace placement_shared;
    VisitCanopy(data,
                tile,
                uint32_t(prototypes.size()),
                lo,
                hi,
                [&](auto id, glm::vec2 p, uint32_t, uint32_t species) {
                    const auto scale =
                        CanopyScale(id, CanopyConfig::MinScale, CanopyConfig::MaxScale);
                    const auto y = data.heights.sampleHeight(p.x, p.y);
                    const auto& shape = prototypes[species];
                    out.push_back({{{id.x, id.y, id.z, id.w}},
                                   {p.x, y - .45f * scale, p.y},
                                   shape.radius * scale,
                                   shape.height * scale,
                                   species,
                                   scale});
                });
}

bool CanopyAnchor::Consider(const WorldTileData& data, TileID tile, uint32_t speciesCount) {
    if (!speciesMask || standMin > standMax || data.stands.empty() || !(distanceSq > 0.f))
        return false;
    const glm::vec2 center(eye.x, eye.z);
    const float radius = std::sqrt(distanceSq);
    bool closer = false;
    VisitCanopy(data,
                tile,
                speciesCount,
                center - radius,
                center + radius,
                [&](auto, glm::vec2 p, uint32_t mix, uint32_t species) {
                    const auto tint = mix >> 24u;
                    if (!mix || tint < standMin || tint > standMax ||
                        !(speciesMask & (1u << species)))
                        return;
                    const float d2 = glm::dot(p - center, p - center);
                    if (d2 >= distanceSq)
                        return;
                    const float y = data.heights.sampleHeight(p.x, p.y);
                    if (y <= minGroundY)
                        return;
                    // Sample the surface, before collision's trunk burial offset.
                    ground = {p.x, y, p.y};
                    distanceSq = d2;
                    closer = true;
                });
    return closer;
}
} // namespace tour

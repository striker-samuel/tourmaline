// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Authoring only. The cooker already decodes H/S tiles in order. Collect
// just the four taps per vertex and one mask lookup per cell while those
// tiles are resident. No full-size height or mask atlas is needed.
#include <Engine/Renderer/ray_terrain.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <set>
#include <utility>

namespace tour::ray_hulls {
// Keep the rectangular TRG1 topology and its exact vertex budget. Reassign
// some of the long intervals in an open world to the neighbourhoods of
// authored capture probes. Generated probes never feed back into this bake.
struct GroundFocus {
    float x, z, radius;
};

template <class Hierarchy, class Skip = decltype([](auto) { return false; })>
void AppendGroundFocus(std::vector<GroundFocus>& sites, const Hierarchy& scene, Skip skip = {}) {
    for (const auto& row : scene.tables.cubemaps) {
        if (row.node >= scene.globalTransform.size() || skip(row.node))
            continue;
        const auto& p = scene.globalTransform[row.node][3];
        sites.push_back({p.x, p.z, row.cubemap.radius});
    }
}

class GroundBake {
    using Meta = smvk::terrain::TerrainMeta;
    static constexpr unsigned MaskRes = smvk::terrain::kMaskTileRes;
    struct Tap {
        unsigned sample, texel, corner;
    };
    struct Axis {
        std::vector<std::vector<Tap>> height, mask;
        std::vector<float> fraction, position;
        std::vector<unsigned> start, pick;
        std::vector<bool> pinned;
    };
    Meta meta;
    unsigned heights, blocks, n;
    Axis x, z;
    std::vector<std::array<uint16_t, 4>> taps;
    std::vector<int8_t> slots;
    size_t heightTiles{}, maskTiles{};

    // Each coarse interval has a midpoint candidate. Probe neighbourhoods
    // also get a denser set, bounded by 1/8 extra lines per axis in total.
    // These are cooker scratch only. No extra H tile reads or GPU vertices.
    Axis axis(float origin,
              float GroundFocus::* coordinate,
              std::span<const GroundFocus> sites) const {
        Axis a;
        a.height.resize(heights);
        a.mask.resize(blocks);
        const float texel = meta.hTileSize / float(meta.hRes);
        const float pitch = meta.worldSize / float(n);
        a.pinned.resize(n);
        std::vector<unsigned> importance(n), divisions(n, 1);
        std::set<std::pair<float, float>> seen;
        if (pitch > texel) {
            for (const auto& p : sites) {
                if (!std::isfinite(p.radius) || !(p.radius > 0) ||
                    !(p.x >= meta.originX && p.x <= meta.originX + meta.worldSize &&
                      p.z >= meta.originZ && p.z <= meta.originZ + meta.worldSize))
                    continue;
                const float center = p.*coordinate - origin;
                const float r = std::max(3 * texel, std::min(2 * p.radius, 2 * pitch));
                if (!seen.emplace(center, r).second)
                    continue;
                const auto lo = unsigned(std::max(0.f, (center - r) / pitch));
                const auto hi = std::min(n, unsigned(std::ceil((center + r) / pitch)));
                for (auto i = lo; i < hi; ++i)
                    ++importance[i];
            }
        }
        // Spend increments in proportion to sqrt(site count) so a group
        // of interior captures wins detail without starving isolated pins.
        // Ties resolve by grid index, independent of authoring order.
        const float limit = std::ceil(1.5f * pitch / texel);
        for (unsigned line = 0; !seen.empty() && line < n / 8; ++line) {
            unsigned best = n;
            for (unsigned i = 0; i < n; ++i) {
                if (!importance[i] || divisions[i] >= limit)
                    continue;
                if (best == n || uint64_t(importance[i]) * divisions[best] * divisions[best] >
                                     uint64_t(importance[best]) * divisions[i] * divisions[i])
                    best = i;
            }
            if (best == n)
                break;
            ++divisions[best];
            a.pinned[best] = true;
        }
        for (unsigned i = 0; i <= n; ++i) {
            a.start.push_back(unsigned(a.position.size()));
            const auto steps = i == n || seen.empty() ? 1u : std::max(2u, divisions[i]);
            for (unsigned j = 0; j < steps; ++j)
                a.position.push_back(origin + meta.worldSize * ((i + float(j) / steps) / n));
        }
        // If a remote float origin collapses neighbouring taps, fall back
        // to the uniform grid instead of emitting zero area triangles.
        if (std::adjacent_find(a.position.begin(), a.position.end(), std::greater_equal<>()) !=
            a.position.end()) {
            std::fill(a.pinned.begin(), a.pinned.end(), false);
            a.position.resize(n + 1);
            for (unsigned i = 0; i <= n; ++i) {
                a.start[i] = i;
                a.position[i] = origin + meta.worldSize * (float(i) / n);
            }
        }
        // Same half-texel convention as SampleH01With, including neighbours
        // across H tile boundaries and clamping at the four world edges.
        for (unsigned i = 0; i < a.position.size(); ++i) {
            const float p = std::clamp(a.position[i] - origin, 0.f, meta.worldSize - 1e-4f);
            const float u = p / texel - .5f;
            const int j = int(std::floor(u));
            a.fraction.push_back(u - float(j));
            for (unsigned k = 0; k < 2; ++k) {
                const auto t = unsigned(std::clamp(j + int(k), 0, int(heights * meta.hRes) - 1));
                a.height[t / meta.hRes].push_back({i, t % meta.hRes, k});
            }
        }
        return a;
    }

    float sample(unsigned i, unsigned j) const {
        const auto& t = taps[j * x.position.size() + i];
        constexpr float unit = 1.f / 65535.f;
        const float h0 = t[0] * unit, h1 = t[2] * unit;
        const float a = h0 + (t[1] * unit - h0) * x.fraction[i];
        const float b = h1 + (t[3] * unit - h1) * x.fraction[i];
        return meta.baseY + (a + (b - a) * z.fraction[j]) * meta.range;
    }

    // Merge pairs on smooth stretches to pay for focus lines. Exchange
    // additional pairs for ridge midpoints only if the latter save more
    // error. The mean protects broad slopes, the peak protects narrow spurs.
    void select(Axis& a, const Axis& other, float origin) const {
        const auto& start = a.start;
        std::vector<bool> drop(n + 1), split(n);
        unsigned need = 0;
        if (a.position.size() > n + 1) {
            using Candidate = std::pair<float, unsigned>;
            std::vector<Candidate> merge, refine;
            const auto error = [&](unsigned l, unsigned m, unsigned r) {
                const auto at = [&](unsigned i, unsigned j) {
                    return &a == &x ? sample(i, j) : sample(j, i);
                };
                double sum = 0;
                float high = 0;
                for (unsigned j = 0; j < other.position.size(); ++j) {
                    const float e = std::abs(at(m, j) - .5f * (at(l, j) + at(r, j)));
                    sum += e;
                    high = std::max(high, e);
                }
                return float(sum / other.position.size()) + .05f * high;
            };
            for (unsigned i = 0; i < n; ++i) {
                const auto l = start[i], r = start[i + 1];
                if (a.pinned[i]) {
                    need += r - l - 1;
                    continue;
                }
                refine.emplace_back(-error(l, l + 1, r), i);
                if (i && !a.pinned[i - 1])
                    merge.emplace_back(error(start[i - 1], l, r), i);
            }
            std::sort(merge.begin(), merge.end());
            std::sort(refine.begin(), refine.end());
            auto best = refine.begin();
            for (auto [cost, i] : merge) {
                if (drop[i - 1] || drop[i + 1] || split[i - 1] || split[i])
                    continue;
                if (need) {
                    --need;
                } else {
                    while (best != refine.end() && (drop[best->second] || drop[best->second + 1] ||
                                                    best->second == i || best->second + 1 == i))
                        ++best;
                    if (best == refine.end() || -best->first <= cost)
                        break;
                    split[best->second] = true;
                    ++best;
                }
                drop[i] = true;
            }
        }
        for (unsigned i = 0; i <= n; ++i) {
            if (need || !drop[i])
                a.pick.push_back(start[i]);
            if (!need && i < n && (split[i] || a.pinned[i]))
                for (auto j = start[i] + 1; j < start[i + 1]; ++j)
                    a.pick.push_back(j);
        }
        const float block = meta.worldSize / float(blocks);
        for (unsigned i = 0; i < n; ++i) {
            const float center = a.position.size() == n + 1
                                     ? origin + meta.worldSize * ((i + .5f) / n)
                                     : .5f * (a.position[a.pick[i]] + a.position[a.pick[i + 1]]);
            const float m = std::clamp(center - origin, 0.f, meta.worldSize - 1e-4f);
            const auto tile = std::min(unsigned(m / block), blocks - 1);
            const auto s = int((m - float(tile) * block) / (block / float(MaskRes)));
            a.mask[tile].push_back({i, unsigned(std::clamp(s, 0, int(MaskRes) - 1)), 0});
        }
    }

  public:
    // Only constructed with validated terrain metadata.
    explicit GroundBake(const Meta& m, std::span<const GroundFocus> sites = {})
        : meta(m), heights(smvk::terrain::TilesPerAxis(m)), blocks(smvk::terrain::BlocksPerAxis(m)),
          n(std::min(blocks * smvk::terrain::kBlockLods[2], GroundHeader::Limit)),
          x(axis(m.originX, &GroundFocus::x, sites)), z(axis(m.originZ, &GroundFocus::z, sites)),
          taps(x.position.size() * z.position.size()), slots(n * n) {}

    bool Height(unsigned tx, unsigned tz, std::span<const uint8_t> data) {
        if (tx >= heights || tz >= heights || heightTiles != size_t(tz) * heights + tx ||
            data.size() != meta.HeightBytes())
            return false;
        for (const auto& b : z.height[tz])
            for (const auto& a : x.height[tx])
                taps[b.sample * x.position.size() + a.sample][2 * b.corner + a.corner] =
                    meta.ReadHeight(data.data(), b.texel * meta.hRes + a.texel);
        if (++heightTiles == size_t(heights) * heights) {
            select(x, z, meta.originX);
            select(z, x, meta.originZ);
        }
        return true;
    }

    bool Mask(unsigned tx, unsigned tz, std::span<const uint8_t> data) {
        if (heightTiles != size_t(heights) * heights || tx >= blocks || tz >= blocks ||
            maskTiles != size_t(tz) * blocks + tx ||
            data.size() != meta.resolution.MaskBytes(MaskRes))
            return false;
        for (const auto& b : z.mask[tz])
            for (const auto& a : x.mask[tx]) {
                const auto offsets = meta.resolution.MaskOffsets(a.texel, b.texel, MaskRes);
                constexpr float scale = 1.f / 255.f;
                const auto w = worldchannels::WorldPalette::Weights(data[offsets[0]] * scale,
                                                                    data[offsets[2]] * scale);
                slots[b.sample * n + a.sample] = data[offsets[3]] < 128      ? -1
                                                 : w.x >= std::max(w.y, w.z) ? 0
                                                                             : (w.y >= w.z ? 1 : 2);
            }
        ++maskTiles;
        return true;
    }

    bool Finish(std::vector<uint8_t>& output, bool unpainted = false) const {
        if (!n || heightTiles != size_t(heights) * heights ||
            maskTiles != (unpainted ? 0 : size_t(blocks) * blocks))
            return false;
        Asset mesh;
        std::vector<unsigned> palette;
        const auto height = [&](unsigned i, unsigned j, float, float) {
            return sample(x.pick[i], z.pick[j]);
        };
        const auto cell = [&](unsigned i, unsigned j, float, float) { return slots[j * n + i]; };
        if (!GroundGrid(mesh, palette, meta.originX, meta.originZ, meta.worldSize, n, height, cell))
            return false;
        for (unsigned j = 0; j <= n; ++j)
            for (unsigned i = 0; i <= n; ++i) {
                auto& p = mesh.vertices[j * (n + 1) + i];
                p.x = x.position[x.pick[i]];
                p.z = z.position[z.pick[j]];
            }
        return WriteGround(mesh, palette, n, output);
    }
};
} // namespace tour::ray_hulls

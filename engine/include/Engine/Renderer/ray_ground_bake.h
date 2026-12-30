// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Authoring only. The cooker already decodes H/S tiles in order. Collect
// just the four taps per vertex and one mask lookup per cell while those
// tiles are resident. No full-size height or mask atlas is needed.
#include <Engine/Renderer/ray_ground_grid.h>
#include <Engine/Renderer/ray_terrain.h>
#include <algorithm>
#include <cmath>

namespace tour::ray_hulls {
class GroundBake {
    using Meta = smvk::terrain::TerrainMeta;
    static constexpr unsigned MaskRes = smvk::terrain::kMaskTileRes;
    struct Tap {
        unsigned sample, texel, corner;
    };
    struct Axis {
        std::vector<std::vector<Tap>> height, mask;
        std::vector<float> fraction;
    };
    Meta meta;
    unsigned heights, blocks, n;
    Axis x, z;
    std::vector<std::array<uint16_t, 4>> taps;
    std::vector<int8_t> slots;
    size_t heightTiles{}, maskTiles{};

    Axis axis(float origin) const {
        Axis a;
        a.height.resize(heights);
        a.mask.resize(blocks);
        a.fraction.reserve(n + 1);
        const float texel = meta.hTileSize / float(meta.hRes);
        const float block = meta.worldSize / float(blocks);
        // Match the exact float coordinates emitted by GroundGrid. H uses
        // four half-texel taps, including across tile boundaries. S uses
        // nearest sampling at the cell centre, including partial blocks.
        for (unsigned i = 0; i <= n; ++i) {
            const float pos = origin + meta.worldSize * (float(i) / n);
            const float p = std::clamp(pos - origin, 0.f, meta.worldSize - 1e-4f);
            const float u = p / texel - .5f;
            const int j = int(std::floor(u));
            a.fraction.push_back(u - float(j));
            for (unsigned k = 0; k < 2; ++k) {
                const auto t = unsigned(std::clamp(j + int(k), 0, int(heights * meta.hRes) - 1));
                a.height[t / meta.hRes].push_back({i, t % meta.hRes, k});
            }
        }
        for (unsigned i = 0; i < n; ++i) {
            const float center = origin + meta.worldSize * ((i + .5f) / n);
            const float m = std::clamp(center - origin, 0.f, meta.worldSize - 1e-4f);
            const auto tile = std::min(unsigned(m / block), blocks - 1);
            const auto s = int((m - float(tile) * block) / (block / float(MaskRes)));
            a.mask[tile].push_back({i, unsigned(std::clamp(s, 0, int(MaskRes) - 1)), 0});
        }
        return a;
    }

    float sample(unsigned i, unsigned j) const {
        const auto& t = taps[size_t(j) * (n + 1) + i];
        constexpr float unit = 1.f / 65535.f;
        const float h0 = t[0] * unit, h1 = t[2] * unit;
        const float a = h0 + (t[1] * unit - h0) * x.fraction[i];
        const float b = h1 + (t[3] * unit - h1) * x.fraction[i];
        return meta.baseY + (a + (b - a) * z.fraction[j]) * meta.range;
    }

  public:
    // Only constructed with validated terrain metadata.
    explicit GroundBake(const Meta& m)
        : meta(m), heights(smvk::terrain::TilesPerAxis(m)), blocks(smvk::terrain::BlocksPerAxis(m)),
          n(GroundQuads(m)), x(axis(m.originX)), z(axis(m.originZ)), taps(size_t(n + 1) * (n + 1)),
          slots(size_t(n) * n) {}

    bool Height(unsigned tx, unsigned tz, std::span<const uint8_t> data) {
        if (tx >= heights || tz >= heights || heightTiles != size_t(tz) * heights + tx ||
            data.size() != meta.HeightBytes())
            return false;
        for (const auto& b : z.height[tz])
            for (const auto& a : x.height[tx])
                taps[size_t(b.sample) * (n + 1) + a.sample][2 * b.corner + a.corner] =
                    meta.ReadHeight(data.data(), b.texel * meta.hRes + a.texel);
        ++heightTiles;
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
        const auto height = [&](unsigned i, unsigned j, float, float) { return sample(i, j); };
        const auto cell = [&](unsigned i, unsigned j, float, float) { return slots[j * n + i]; };
        if (!GroundGrid(mesh, palette, meta.originX, meta.originZ, meta.worldSize, n, height, cell))
            return false;
        return WriteGround(mesh, palette, n, output);
    }
};
} // namespace tour::ray_hulls

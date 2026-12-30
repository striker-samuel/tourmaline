// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Rendergraph/terrain_hfield.h>
#include <cstring>

namespace tour::terrain_lod {
// Half-open in global height samples. A G-block need not contain an
// integral number of samples (102.4 on a 40 km / 4096 terrain).
struct HeightEdit {
    uint32_t x0 = UINT32_MAX, z0 = UINT32_MAX, x1 = 0, z1 = 0;
    bool empty() const {
        return x0 >= x1 || z0 >= z1;
    }
    void include(uint32_t x, uint32_t z) {
        x0 = std::min(x0, x);
        z0 = std::min(z0, z);
        x1 = std::max(x1, x + 1);
        z1 = std::max(z1, z + 1);
    }
    bool touches(uint32_t gx, uint32_t gz, float texels, int halo) const {
        const auto axis = [&](uint32_t g, uint32_t lo, uint32_t hi) {
            return int(lo) <= int(std::ceil((g + 1) * texels)) + halo &&
                   int(hi) > int(std::floor(g * texels)) - halo;
        };
        return !empty() && axis(gx, x0, x1) && axis(gz, z0, z1);
    }
};

// Copy only edited R16 spans into the renderer's CPU field and one tight
// staging rectangle. Never mutate the page decoder's immutable snapshot.
inline bool CopyHeightEdit(const smvk::terrain::TerrainHField& source,
                           smvk::terrain::TerrainHField& field,
                           HeightEdit rect,
                           std::vector<uint16_t>& pixels) {
    const auto& m = source.meta;
    const auto& old = field.meta;
    if (rect.empty() || source.pages || field.pages || !m.heightR16 || !old.heightR16 || !m.hRes ||
        m.hRes != old.hRes || m.hTileSize != old.hTileSize || m.worldSize != old.worldSize ||
        m.gBlock != old.gBlock || m.baseY != old.baseY || m.range != old.range ||
        m.originX != old.originX || m.originZ != old.originZ || !source.valid() || !field.valid())
        return false;
    const uint32_t n = source.tilesPerAxis(), r = m.hRes;
    if (rect.x1 > n * r || rect.z1 > n * r)
        return false;
    const uint32_t width = rect.x1 - rect.x0;
    pixels.resize(size_t(width) * (rect.z1 - rect.z0));
    for (uint32_t z = rect.z0; z < rect.z1; ++z) {
        for (uint32_t x = rect.x0; x < rect.x1;) {
            const size_t tile = (z / r) * n + x / r;
            const size_t offset = 2 * ((z % r) * r + x % r);
            const auto* src = source.tiles[tile].data() + offset;
            const auto span = std::min(rect.x1 - x, r - x % r);
            std::memcpy(field.tiles[tile].data() + offset, src, 2 * span);
            std::memcpy(pixels.data() + size_t(z - rect.z0) * width + (x - rect.x0), src, 2 * span);
            x += span;
        }
    }
    return true;
}
} // namespace tour::terrain_lod

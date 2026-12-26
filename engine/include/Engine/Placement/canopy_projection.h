// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/EcotopeCollections.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <glm/vec2.hpp>
#include <vector>

namespace tour {

// Expected overhead and side area per square metre at full planting.
// Density remains the live terrain channel, so a clearing needs no recook.
struct CanopyProjection {
    std::array<glm::vec2, worldchannels::EcotopeCollections::MaxCanopy> species{};
    uint32_t count = 0;

    glm::vec2 Mean(uint32_t stand = 0) const {
        glm::vec2 area{};
        uint32_t total = 0;
        if (!count || count > species.size())
            return area;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t weight = stand ? (stand >> (3 * i)) & 7u : 1u;
            area += species[i] * float(weight);
            total += weight;
        }
        return total ? area / float(total) : glm::vec2{};
    }

    struct Map {
        uint32_t width = 0;
        float range = 0.f;
        std::vector<uint8_t> rg;
    };

    // One bilinear RG8 lookup for the whole field. Average adjacent stands
    // on very large worlds to bound the resident image at 8 MiB.
    // A changed source block uses exactly the same quantization and scale
    // as the atlas, including fallback pixels on erasure of the last stand.
    Map Bake(const worldchannels::EcotopeCollections& c,
             uint32_t blocks,
             uint32_t tile = UINT32_MAX) const {
        const bool full = tile == UINT32_MAX;
        using C = worldchannels::EcotopeCollections;
        if (!blocks || blocks > 2048 || c.tiles.size() != size_t(blocks) * blocks || !count ||
            count > species.size() || count != c.canopy.size() ||
            (!full && tile >= c.tiles.size()) ||
            (full && std::none_of(c.tiles.begin(), c.tiles.end(), [](const auto& t) {
                 return !t.stands.empty();
             })))
            return {};
        Map map;
        for (uint32_t i = 0; i < count; ++i)
            map.range = std::max({map.range, species[i].x, species[i].y});
        if (!(map.range > 0) || !std::isfinite(map.range))
            return {};
        uint32_t side = C::StandSide;
        while (blocks * side > 2048)
            side /= 2;
        map.width = full ? blocks * side : side;
        map.rg.resize(size_t(map.width) * map.width * 2);
        const uint32_t step = C::StandSide / side;
        const glm::vec2 fallback = Mean();
        for (uint32_t b = full ? 0 : tile; b < (full ? c.tiles.size() : tile + 1); ++b) {
            const auto& grid = c.tiles[b].stands;
            if (!grid.empty() && grid.size() != C::StandCount)
                return {};
            for (uint32_t z = 0; z < side; ++z)
                for (uint32_t x = 0; x < side; ++x) {
                    glm::vec2 area = fallback;
                    if (!grid.empty()) {
                        area = {};
                        for (uint32_t j = 0; j < step; ++j)
                            for (uint32_t i = 0; i < step; ++i) {
                                const auto word =
                                    grid[(z * step + j) * C::StandSide + x * step + i];
                                area += word ? Mean(word) : fallback;
                            }
                        area /= float(step * step);
                    }
                    const uint32_t u = full ? (b % blocks) * side + x : x;
                    const uint32_t v = full ? (b / blocks) * side + z : z;
                    const uint32_t dst = 2 * (v * map.width + u);
                    for (int k = 0; k < 2; ++k)
                        map.rg[dst + k] =
                            uint8_t(std::clamp(area[k] / map.range, 0.f, 1.f) * 255.f + .5f);
                }
        }
        return map;
    }
};
} // namespace tour

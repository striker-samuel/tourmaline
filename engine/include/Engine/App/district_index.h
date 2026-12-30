// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Asset/pak.h>
#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace tour {

// Broad phase only. Negative coordinates use floor. Touching a cell edge counts
// on both sides, matching the inclusive AABB test in ScenePageStreamer.
class DistrictIndex {
    static constexpr int64_t kMaxCells = 256;
    static constexpr double kCell = 128.0;
    struct Bounds {
        int64_t x0, z0, x1, z1;
        bool Small() const {
            return x1 >= x0 && z1 >= z0 && x1 - x0 < kMaxCells && z1 - z0 < kMaxCells &&
                   (x1 - x0 + 1) * (z1 - z0 + 1) <= kMaxCells;
        }
    };
    static int64_t Cell(double x) {
        return std::isfinite(x)
                   ? int64_t(std::clamp(std::floor(x / kCell), -2147483648., 2147483647.))
                   : 0;
    }
    static uint64_t Key(int64_t x, int64_t z) {
        return (uint64_t(uint32_t(x)) << 32) | uint32_t(z);
    }
    std::unordered_map<uint64_t, std::vector<uint32_t>> cells_;
    std::vector<uint32_t> wide_;
    uint32_t count_ = 0, entry_ = 0;

  public:
    DistrictIndex(WorldManifestView manifest, uint32_t entry)
        : count_(manifest.sceneCount), entry_(entry) {
        for (uint32_t i = 0; i < count_; ++i) {
            if (i == entry_)
                continue;
            glm::vec3 lo, hi;
            manifest.Aabb(i, lo, hi);
            const Bounds b{Cell(lo.x), Cell(lo.z), Cell(hi.x), Cell(hi.z)};
            if (!b.Small()) {
                wide_.push_back(i);
                continue;
            }
            for (auto z = b.z0; z <= b.z1; ++z)
                for (auto x = b.x0; x <= b.x1; ++x)
                    cells_[Key(x, z)].push_back(i);
        }
    }

    void Query(glm::vec3 eye, float radius, std::vector<uint32_t>& ids) const {
        ids.clear();
        const Bounds b{
            Cell(eye.x - radius), Cell(eye.z - radius), Cell(eye.x + radius), Cell(eye.z + radius)};
        // A very large radius should not walk billions of empty cells.
        if (!b.Small() || !std::isfinite(radius)) {
            for (uint32_t i = 0; i < count_; ++i)
                if (i != entry_)
                    ids.push_back(i);
            return;
        }
        ids.insert(ids.end(), wide_.begin(), wide_.end());
        for (auto z = b.z0; z <= b.z1; ++z) {
            for (auto x = b.x0; x <= b.x1; ++x) {
                auto it = cells_.find(Key(x, z));
                if (it != cells_.end())
                    ids.insert(ids.end(), it->second.begin(), it->second.end());
            }
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }

    // A 2x2 group of cells shares a preferred decoder. Mix the high bits
    // before modulo so adjacent regions do not stripe over power-of-two bins.
    static uint32_t Region(glm::vec3 center) {
        uint32_t h = uint32_t(Cell(double(center.x) * .5)) * 73856093u ^
                     uint32_t(Cell(double(center.z) * .5)) * 19349663u;
        h ^= h >> 16;
        h *= 0x7feb352du;
        return h ^ (h >> 15);
    }
};

} // namespace tour

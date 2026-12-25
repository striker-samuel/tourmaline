// SPDX-License-Identifier: MIT
#pragma once

#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace tour::gi {

// The cache key includes the query origin and extent. A camera move within
// the same cell cannot uncover an unqueried strip along a grid edge.
struct DdgiRegion {
    double x = 0, y = 0, z = 0, extent = 0;
    bool operator==(const DdgiRegion&) const = default;
};

inline DdgiRegion ProbeRegion(double x, double y, double z, double spacing,
                              uint32_t dimension, double pathReach) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        !std::isfinite(spacing) || spacing <= 0 || !dimension ||
        !std::isfinite(pathReach) || pathReach < 0)
        return {};
    const auto snap = [](double v) { return std::floor(v / 16.0) * 16.0 + 8.0; };
    // Half a bucket plus a cell for probe relocation and lattice snapping.
    return {snap(x), snap(y), snap(z), 8.0 + (dimension * 0.5 + 1.0) * spacing + pathReach};
}

// A transform span identifies a prototype only within one published snapshot.
// Keep its local surfaces once and refer to it from each admitted placement.
// Both a future MDLAS builder and a flat TLAS expansion need these two lists.
template <class Surface> struct DdgiPrototypePlan {
    struct Placement {
        uint32_t slot, prototype;
    };
    std::unordered_map<uint32_t, std::vector<Surface>> prototypes;
    std::vector<Placement> placements;
    uint32_t emitted = 0, dropped = 0;

    template <class Build>
    void Admit(uint32_t slot, uint32_t start, uint32_t limit, Build build) {
        auto [it, fresh] = prototypes.try_emplace(start);
        if (fresh)
            build(it->second);
        const auto count = it->second.size();
        if (!count)
            return;
        if (emitted > limit || count > limit - emitted) {
            ++dropped;
            return;
        }
        placements.push_back({slot, start});
        emitted += static_cast<uint32_t>(count);
    }
};

} // namespace tour::gi

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Renderer/gpu_scene.h>

#include <cmath>

namespace tour::gpu_scene {

// A texture sees the nearest use of its material, including instances with
// offset pivots. Reduce squared distances before taking roots or looking up
// bindless slots. The two minima may come from different instances.
struct MaterialDistance {
    float pivot2 = std::numeric_limits<float>::infinity();
    float radii2 = std::numeric_limits<float>::infinity();

    [[nodiscard]] float Metres() const {
        // Match the streamer's 2 m reference object. Measure from the near
        // face of the scaled sphere, retaining close-up demand at the pivot.
        return std::min(std::sqrt(pivot2), std::max(0.f, std::sqrt(radii2) - 1.f));
    }
};

// CPU only. Cache the linear part of the transform at publication, without
// replicating the three basis vectors or rounding a large absolute position.
class TextureFootprints {
    struct Footprint {
        glm::vec3 high{}, low{}, centerOffset{};
        float radius2 = 0.f;
        uint32_t material = InvalidIndex;
    };
    std::vector<Footprint> rows_;
    uint64_t revision_ = 0;

    static Footprint Make(const Row<Instance>& row) {
        if (!row.identity.y)
            return {};
        const auto& item = row.value;
        Footprint result;
        result.high = glm::vec3(item.worldPosition.high);
        result.low = glm::vec3(item.worldPosition.low);
        result.material = item.refs.z;
        const glm::vec3 x(item.basisX), y(item.basisY), z(item.basisZ);
        const float scale2 = std::max({glm::dot(x, x), glm::dot(y, y), glm::dot(z, z)});
        const auto& sphere = item.localSphere;
        const float radius2 = sphere.w * sphere.w * scale2;
        if (sphere.w > 0.f && radius2 > 1.f && std::isfinite(radius2)) {
            result.radius2 = radius2;
            result.centerOffset = x * sphere.x + y * sphere.y + z * sphere.z;
        }
        return result;
    }

  public:
    // Called before each GPU publication. Any flight's undrained journal
    // includes every edit since our last sync, possibly with older edits too.
    // Re-reading those is harmless, including a tombstone reused in place.
    template <uint32_t N> void Sync(const Table<Instance, N>& instances, uint32_t flight) {
        if (revision_ == instances.Revision())
            return;
        const auto& source = instances.Rows();
        const auto pending = instances.PendingIndices(flight);
        if (rows_.empty() || pending.empty() || pending.size() >= source.size() / 2) {
            rows_.clear();
            rows_.reserve(source.size());
            for (const auto& row : source)
                rows_.push_back(Make(row));
        } else {
            rows_.resize(source.size());
            for (const uint32_t slot : pending)
                rows_[slot] = Make(source[slot]);
        }
        revision_ = instances.Revision();
    }

    void Accumulate(const DoubleFloat3& eye,
                    const glm::vec3& forward,
                    std::span<MaterialDistance> distances) const {
        for (const auto& row : rows_) {
            if (row.material >= distances.size())
                continue;
            auto& demand = distances[row.material];
            const DoubleFloat3 world{glm::vec4(row.high, 0.f), glm::vec4(row.low, 0.f)};
            const glm::vec3 pivot = DoubleFloatRelative(world, eye);
            demand.pivot2 = std::min(demand.pivot2, glm::dot(pivot, pivot));
            if (row.radius2 == 0.f)
                continue;
            const glm::vec3 center = pivot + row.centerOffset;
            const float depth = glm::dot(center, forward);
            if (depth < 0.f && depth * depth > row.radius2)
                continue;
            const float d2 = glm::dot(center, center);
            if (d2 < demand.radii2 * row.radius2)
                demand.radii2 = d2 / row.radius2;
        }
    }
};

} // namespace tour::gpu_scene

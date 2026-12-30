// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/world.h>
#include <Engine/Utils/parallel.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <vector>

namespace editor {

// A stationary camera can spend hundreds of demand ticks painting one patch.
// Cache only the geometry reduction. Texture slots, handles, mip chains and
// request ages can change between ticks even when every mesh stays put.
class TextureDemand {
  public:
    // Same order as the editor texture query. Only x and y in textures2
    // are slots. The remaining fields encode strength and channel selectors.
    static std::array<int, 6> Slots(const tour::MaterialValues& values) {
        const auto& t = values.textures;
        return {t.x, t.y, t.z, t.w, values.textures2.x, values.textures2.y};
    }

    std::unordered_map<uint32_t, float> BySlot(const tour::World& world, glm::vec3 eye) {
        std::unordered_map<uint32_t, float> minDist;
        minDist.reserve(256);
        const auto& nearest = Nearest(world, eye);
        auto note = [&](int slot, float dist) {
            if (slot < 0)
                return;
            const uint32_t s = static_cast<uint32_t>(slot);
            auto it = minDist.find(s);
            if (it == minDist.end() || dist < it->second)
                minDist[s] = dist;
        };
        for (uint32_t i = 0; i < nearest.size(); ++i) {
            if (!std::isfinite(nearest[i]))
                continue;
            const auto* mat = world.GetMaterial(i);
            if (!mat)
                continue;
            const float dist = std::max(1.0f, std::sqrt(nearest[i]));
            for (int slot : Slots(mat->values))
                note(slot, dist);
        }
        return minDist;
    }

    // Squared distances in world units. Missing materials stay at infinity.
    const std::vector<float>& Nearest(const tour::World& world, glm::vec3 eye) {
        const auto& models = world.m_hierarchy.globalTransform;
        const Key key{&world,
                      world.gpuSceneTopologyRevision,
                      world.m_hierarchy.globalTransformRevision,
                      world.meshBoundsRevision,
                      world.materialTopologyRevision,
                      world.drawItems.size(),
                      models.size(),
                      world.materialLocations.size(),
                      eye};
        if (key == key_)
            return nearest_;

        // ItemIndicesFor lazily fills a world cache. Resolve it before fan-out.
        const auto& indices = world.ItemIndicesFor(tour::IteratorFlagBit_Renderable);
        const size_t count = key.materials;
        const size_t grain = std::max<size_t>(16384, 4 * count);
        const size_t parts = tour::parallel::partCount(std::max<size_t>(1, indices.size() / grain));
        // Bound extra scratch to one float per four draws even for scenes
        // with very little sharing. No per-draw storage survives this call.
        std::vector<float> reduced(count * parts, std::numeric_limits<float>::infinity());
        tour::parallel::runParts(parts, [&](size_t p) {
            const size_t end = indices.size() * (p + 1) / parts;
            for (size_t i = indices.size() * p / parts; i < end; ++i) {
                const auto& item = world.drawItems[indices[i]];
                if (item.material >= count || item.node >= models.size())
                    continue;
                const glm::vec3 d = eye - glm::vec3(models[item.node][3]);
                float& min2 = reduced[p * count + item.material];
                min2 = std::min(min2, glm::dot(d, d));
            }
        });
        for (size_t p = 1; p < parts; ++p)
            for (size_t m = 0; m < count; ++m)
                reduced[m] = std::min(reduced[m], reduced[p * count + m]);
        nearest_.assign(reduced.begin(), reduced.begin() + count);
        key_ = key;
        return nearest_;
    }

  private:
    struct Key {
        const tour::World* world;
        uint64_t topology, transforms;
        uint64_t bounds; // RebuildDrawOrder also bumps this after same-size reassignments.
        uint64_t materialTopology;
        size_t draws, nodes, materials;
        glm::vec3 eye;
        bool operator==(const Key&) const = default;
    };
    Key key_{};
    std::vector<float> nearest_;
};

} // namespace editor

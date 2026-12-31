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

    // A masked leaf uses a fraction of the material atlas. Its base
    // texture defines geometry coverage, so protect the silhouette ahead
    // of the other channels. Keep the streamer's budget and distance
    // falloff: request two finer levels for masks, three for twig sheets.
    static float BaseColourDistance(float metres, bool masked, bool vegetation) {
        return masked ? metres * (vegetation ? .125f : .25f) : metres;
    }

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
    // Only skip complete runs of a single material. Blocks use the same
    // slot order and split arithmetic as the exact scan. This works for
    // moving eyes without sorting instances or reusing old mip requests.
    static constexpr size_t BlockSize = 32;
    struct Block {
        glm::vec3 highMin{}, highMax{}, lowMin{}, lowMax{}, offsetMin{}, offsetMax{};
        float maxRadius2 = 0.f;
        uint32_t material = InvalidIndex;
        bool dirty = false;

        void Build(const Footprint* rows) {
            dirty = false;
            material = rows->material;
            if (material == InvalidIndex)
                return;
            highMin = highMax = rows->high;
            lowMin = lowMax = rows->low;
            offsetMin = offsetMax = rows->centerOffset;
            maxRadius2 = rows->radius2;
            for (size_t j = 1; j < BlockSize; ++j) {
                const auto& row = rows[j];
                if (row.material != material) {
                    material = InvalidIndex;
                    return;
                }
                highMin = glm::min(highMin, row.high);
                highMax = glm::max(highMax, row.high);
                lowMin = glm::min(lowMin, row.low);
                lowMax = glm::max(lowMax, row.low);
                offsetMin = glm::min(offsetMin, row.centerOffset);
                offsetMax = glm::max(offsetMax, row.centerOffset);
                maxRadius2 = std::max(maxRadius2, row.radius2);
            }
        }

        static float Nearest2(glm::vec3 lo, glm::vec3 hi) {
            const auto v = glm::max(glm::max(lo, -hi), glm::vec3(0.f));
            return glm::dot(v, v);
        }

        bool Redundant(const DoubleFloat3& eye, const MaterialDistance& best) const {
            // Bound each half independently and subtract in exactly the
            // order used by DoubleFloatRelative. The extrema need not be
            // the same rows, which only makes these boxes more conservative.
            const auto hi = glm::vec3(eye.high);
            const auto lo = glm::vec3(eye.low);
            const auto a = (highMin - hi) + (lowMin - lo);
            const auto b = (highMax - hi) + (lowMax - lo);
            return Nearest2(a, b) >= best.pivot2 &&
                   (maxRadius2 == 0.f ||
                    Nearest2(a + offsetMin, b + offsetMax) >= best.radii2 * maxRadius2);
        }
    };
    std::vector<Block> blocks_;
    std::vector<Footprint> rows_;
    uint64_t revision_ = 0;
    DoubleFloat3 lastEye_{};
    glm::vec3 lastForward_{};
    std::vector<MaterialDistance> lastDistances_;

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
        lastDistances_.clear();
        const auto& source = instances.Rows();
        const auto pending = instances.PendingIndices(flight);
        blocks_.resize(source.size() / BlockSize);
        if (rows_.empty() || pending.empty() || pending.size() >= source.size() / 2) {
            rows_.clear();
            rows_.reserve(source.size());
            for (const auto& row : source)
                rows_.push_back(Make(row));
            for (size_t i = 0; i < blocks_.size(); ++i)
                blocks_[i].Build(rows_.data() + i * BlockSize);
        } else {
            rows_.resize(source.size());
            for (const uint32_t slot : pending) {
                rows_[slot] = Make(source[slot]);
                if (slot / BlockSize < blocks_.size())
                    blocks_[slot / BlockSize].dirty = true;
            }
            // Multiple slots can share a block. Refit once after all edits.
            for (const uint32_t slot : pending) {
                const size_t i = slot / BlockSize;
                if (i < blocks_.size() && blocks_[i].dirty)
                    blocks_[i].Build(rows_.data() + i * BlockSize);
            }
        }
        revision_ = instances.Revision();
    }

    // The editor can hold a camera still over hundreds of thousands of
    // instances. Reuse just the instance minima. The caller still merges
    // placement, resolves texture slots and chooses mips for the current
    // lens and resolution. Never cache those frame-dependent decisions.
    void Resolve(const DoubleFloat3& eye,
                 const glm::vec3& forward,
                 std::span<MaterialDistance> distances) {
        if (distances.empty())
            return;
        if (lastDistances_.size() == distances.size() && lastEye_.high == eye.high &&
            lastEye_.low == eye.low && lastForward_ == forward) {
            std::copy(lastDistances_.begin(), lastDistances_.end(), distances.begin());
            return;
        }
        std::fill(distances.begin(), distances.end(), MaterialDistance{});
        Accumulate(eye, forward, distances);
        lastDistances_.assign(distances.begin(), distances.end());
        lastEye_ = eye;
        lastForward_ = forward;
    }

    void Accumulate(const DoubleFloat3& eye,
                    const glm::vec3& forward,
                    std::span<MaterialDistance> distances) const {
        for (size_t first = 0; first < rows_.size(); first += BlockSize) {
            const size_t i = first / BlockSize;
            if (i < blocks_.size()) {
                const auto& block = blocks_[i];
                if (block.material < distances.size() &&
                    block.Redundant(eye, distances[block.material]))
                    continue;
            }
            const auto end = std::min(first + BlockSize, rows_.size());
            for (size_t slot = first; slot < end; ++slot) {
                const auto& row = rows_[slot];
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
    }
};

} // namespace tour::gpu_scene

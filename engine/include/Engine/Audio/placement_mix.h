// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>
#include <utility>

namespace tour {
// One slot per point, one slot per soundscape clip regardless of region count.
// A fixed-size top-K keeps the mixer load independent of the placement count.
struct PlacementMix {
    using Key = std::pair<uint64_t, uint64_t>; // sound id, merged node or shared bed
    struct Entry {
        Key key;
        float gain, pan;
    };
    static constexpr size_t Capacity = 24;
    std::array<Entry, Capacity> entries{};
    size_t count = 0;

    void consider(uint64_t sound,
                  uint64_t node,
                  bool spatial,
                  glm::vec3 relative,
                  glm::vec3 right,
                  float gain,
                  float inner,
                  float outer) {
        const float d2 = glm::dot(relative, relative);
        if (!sound || node == UINT32_MAX || node == UINT64_MAX ||
            !(inner >= 0 && outer > inner && std::isfinite(outer) && d2 < outer * outer &&
              gain > 0 && std::isfinite(gain)))
            return;
        const float distance = std::sqrt(d2);
        const float w = std::min(1.f, (outer - distance) / (outer - inner));
        const float level = std::min(gain, 1.f) * w * w * (3.f - 2.f * w);
        if (level < 0.0001f)
            return;
        const Key key{sound, spatial ? node : UINT64_MAX};
        const float norm2 = glm::dot(right, right);
        const float pan =
            spatial && distance > .0001f && norm2 > .000001f
                ? std::clamp(glm::dot(relative, right) / (distance * std::sqrt(norm2)), -1.f, 1.f)
                : 0.f;
        if (!spatial) {
            for (size_t i = 0; i < count; ++i)
                if (entries[i].key == key) {
                    entries[i].gain = std::max(level, entries[i].gain);
                    return;
                }
        }
        Entry item{key, level, pan};
        if (count < Capacity) {
            entries[count++] = item;
            return;
        }
        auto weaker = [](const Entry& a, const Entry& b) {
            return a.gain != b.gain ? a.gain < b.gain : a.key > b.key;
        };
        auto& weakest = *std::min_element(entries.begin(), entries.end(), weaker);
        if (weaker(weakest, item))
            weakest = item;
    }
    void normalize() {
        float power = 0;
        for (size_t i = 0; i < count; ++i)
            power += entries[i].gain * entries[i].gain;
        if (power > 1) {
            const float scale = 1.f / std::sqrt(power);
            for (size_t i = 0; i < count; ++i)
                entries[i].gain *= scale;
        }
    }
};
} // namespace tour

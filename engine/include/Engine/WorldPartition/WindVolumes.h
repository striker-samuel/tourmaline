// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <span>

namespace tour {

// Swept sphere in world metres. tail points from the source to the
// trailing end, flow is the induced air velocity at the source (m/s).
struct WindVolume {
    glm::vec3 center;
    float radius;
    glm::vec3 tail;
    float lift;
    glm::vec3 flow;
};

// Mirrored by wind_volumes.hlsli. Intersect two 32-bin occupancy masks
// before evaluating capsule distance. No world-size or camera dependency.
struct alignas(16) WindVolumes {
    static constexpr unsigned Capacity = 32;
    struct Row {
        glm::vec4 headRadius, tailInvLengthSq, flowLift;
    };
    glm::vec4 grid{};     // min xz, inverse cell size xz
    glm::vec4 response{}; // grass deflection per m/s, count
    std::array<uint32_t, 32> xMasks{}, zMasks{};
    std::array<Row, Capacity> rows{};
    bool Empty() const {
        return response.y == 0;
    }

    void Assign(std::span<const WindVolume> sources, float bend) {
        response = {bend, 0, 0, 0};
        xMasks.fill(0);
        zMasks.fill(0);
        glm::vec2 lo(1e30f), hi(-1e30f);
        unsigned count = 0;
        for (const auto& s : sources) {
            if (!(s.radius > 0.f && std::isfinite(s.radius) && std::isfinite(s.lift) &&
                  std::isfinite(glm::dot(s.center, s.center) + glm::dot(s.tail, s.tail) +
                                glm::dot(s.flow, s.flow))))
                continue;
            const glm::vec2 a(s.center.x, s.center.z), b = a + glm::vec2(s.tail.x, s.tail.z);
            lo = glm::min(lo, glm::min(a, b) - s.radius);
            hi = glm::max(hi, glm::max(a, b) + s.radius);
            rows[count++] = {{s.center, s.radius},
                             {s.tail, 1.f / std::max(1e-6f, glm::dot(s.tail, s.tail))},
                             {s.flow, s.lift}};
            if (count == Capacity)
                break;
        }
        if (!count)
            return;
        response.y = float(count);
        grid = {lo, 32.f / glm::max(hi - lo, glm::vec2(1.f))};
        for (unsigned i = 0; i < count; ++i) {
            const auto& row = rows[i];
            auto insert = [&](auto& bins, float a, float delta, float origin, float scale) {
                auto bin = [&](float v) {
                    return int(std::clamp((v - origin) * scale, 0.f, 31.f));
                };
                const int last = bin(a + std::max(delta, 0.f) + row.headRadius.w);
                for (int j = bin(a + std::min(delta, 0.f) - row.headRadius.w); j <= last; ++j)
                    bins[j] |= 1u << i;
            };
            insert(xMasks, row.headRadius.x, row.tailInvLengthSq.x, lo.x, grid.z);
            insert(zMasks, row.headRadius.z, row.tailInvLengthSq.z, lo.y, grid.w);
        }
    }
};
static_assert(offsetof(WindVolumes, xMasks) == 32 && offsetof(WindVolumes, zMasks) == 160);
static_assert(offsetof(WindVolumes, rows) == 288 && sizeof(WindVolumes::Row) == 48 &&
              sizeof(WindVolumes) == 1824);
// Each layer keeps its own grid so distant fields don't coarsen the
// broad phase. Only the active prefix is transferred. The first header
// carries the number of grids, avoiding another BDA or push constant.
struct WindLayers {
    static constexpr unsigned Capacity = 4;
    std::array<WindVolumes, Capacity> layers{};
    unsigned Count() const {
        return unsigned(layers[0].response.z);
    }
    bool Empty() const {
        return Count() == 0;
    }
    void Clear() {
        layers[0].response.z = 0;
    }
    bool Append(std::span<const WindVolume> sources, float bend) {
        const unsigned n = Count();
        if (n == Capacity)
            return false;
        layers[n].Assign(sources, bend);
        layers[0].response.z = float(n + !layers[n].Empty());
        return true;
    }
    size_t Bytes() const {
        return Count() * sizeof(WindVolumes);
    }
    bool AffectsGrass() const {
        for (unsigned i = 0; i < Count(); ++i)
            if (layers[i].response.x > 0)
                return true;
        return false;
    }
};
static_assert(sizeof(WindLayers) == WindLayers::Capacity * 1824);
} // namespace tour

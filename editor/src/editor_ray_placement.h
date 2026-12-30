// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_placement.h"
#include "editor_ray_crowns.h"
#include <bit>
#include <glm/gtc/quaternion.hpp>

namespace editor::placement {
// A ray bake consumes the same accepted transforms as the scatter evaluator.
// The prototype table is job-local. Never persist pointers or material IDs.
struct RayPrototype {
    glm::vec3 lo{}, hi{};
    const crowns::Shape* samples{};
    uint32_t material{};
};

struct RaySelection {
    struct Candidate {
        uint32_t rank;
        tour::RenderInstance instance;
        RayPrototype proto;
        bool operator<(const Candidate& other) const {
            const auto key = [](const Candidate& c) {
                const auto& i = c.instance;
                const auto& r = i.rotation;
                return std::tie(c.rank,
                                i.stableLow,
                                i.position.x,
                                i.position.z,
                                i.position.y,
                                i.prototypeId,
                                i.scale.x,
                                i.scale.y,
                                i.scale.z,
                                r.x,
                                r.y,
                                r.z,
                                r.w,
                                c.proto.material);
            };
            return key(*this) < key(other);
        }
    };
    const RayOutput& output;
    const crowns::Plan& plan;
    std::map<std::pair<int, int>, std::vector<Candidate>> tiles;
    size_t kept{}, eligible{};

    bool consider(const tour::RenderInstance& inst, const RayPrototype& proto) {
        const auto p = inst.position;
        const auto r = inst.rotation;
        if (!(std::abs(p.x) < 1.e6f && std::abs(p.z) < 1.e6f && std::abs(p.y) < 1.e6f))
            return false;
        constexpr int width = crowns::Plan::Width;
        const int x = int(std::floor(p.x / width)), z = int(std::floor(p.z / width));
        // Include complete root tiles in the halo so the same root wins the
        // density contest on either side of a district boundary.
        if (std::abs(x - plan.x) > plan.radius + 1 || std::abs(z - plan.z) > plan.radius + 1 ||
            !output.matches(inst.prototypeId))
            return true;
        if (!(glm::dot(r, r) > 1.e-8f && std::isfinite(glm::dot(r, r)) &&
              std::isfinite(glm::dot(inst.scale, inst.scale))))
            return false;
        ++eligible;
        const auto hash = [](uint32_t a, uint32_t b) {
            return tour::ray_hulls::Noise(std::bit_cast<int32_t>(a), std::bit_cast<int32_t>(b));
        };
        const uint32_t rank = hash(hash(std::bit_cast<uint32_t>(p.x), std::bit_cast<uint32_t>(p.z)),
                                   inst.stableLow ^ 0x71b5e513u);
        if (rank >= double(output.density) * 4294967296.0)
            return true;
        auto& heap = tiles[{x, z}];
        Candidate c{rank, inst, proto};
        if (output.tileLimit && heap.size() == size_t(output.tileLimit)) {
            if (!(c < heap.front()))
                return true;
            std::pop_heap(heap.begin(), heap.end());
            heap.back() = c;
        } else {
            if (kept >= crowns::Bake::MaxEntries)
                return false;
            ++kept;
            heap.push_back(c);
        }
        if (output.tileLimit)
            std::push_heap(heap.begin(), heap.end());
        return true;
    }

    bool emit(crowns::Bake& bake, crowns::Projector& projector) const {
        for (const auto& [_, candidates] : tiles) {
            for (const auto& c : candidates) {
                const auto& i = c.instance;
                const auto r = i.rotation;
                auto basis = glm::mat3_cast(glm::normalize(glm::quat(r.w, r.x, r.y, r.z)));
                for (int k = 0; k < 3; ++k)
                    basis[k] *= i.scale[k];
                const auto& proto = c.proto;
                const auto stamp =
                    [&](crowns::Bake& dest, glm::vec3 local, glm::vec3 extent, float trim) {
                        const auto p = i.position + basis * local;
                        if (!(extent.x > 0 && extent.y > 0 && extent.z > 0 &&
                              std::abs(p.x - i.position.x) + extent.x <= crowns::Plan::Width &&
                              std::abs(p.z - i.position.z) + extent.z <= crowns::Plan::Width &&
                              std::abs(p.y) + extent.y < 1.e6f))
                            return false;
                        // This is an explicit band and height interval. The legacy
                        // auto-cluster and 55% crop must not run a second time.
                        dest.Add({p.x,
                                  p.z,
                                  p.y - extent.y + 2 * extent.y * trim,
                                  p.y + extent.y,
                                  extent.x,
                                  extent.z,
                                  proto.material,
                                  output.crown,
                                  true},
                                 &plan);
                        return !dest.overflow;
                    };
                if (output.shape == RayShape::Bounds) {
                    const auto h = (proto.hi - proto.lo) * .5f;
                    const auto extent = glm::abs(basis[0]) * h.x + glm::abs(basis[1]) * h.y +
                                        glm::abs(basis[2]) * h.z;
                    if (!stamp(bake, (proto.hi + proto.lo) * .5f, extent, output.trim))
                        return false;
                } else {
                    // Project a vertical column's disk and axis separately.
                    const auto disk = glm::sqrt(basis[0] * basis[0] + basis[2] * basis[2]);
                    if (!proto.samples ||
                        !projector.project(bake,
                                           plan,
                                           *proto.samples,
                                           proto.material,
                                           output.crown,
                                           [&](crowns::Bake& temp) {
                                               for (const auto& v : proto.samples->columns) {
                                                   const auto h = (v.top - v.bottom) * .5f;
                                                   if (!stamp(temp,
                                                              {v.x, v.bottom + h, v.z},
                                                              disk * v.radius +
                                                                  glm::abs(basis[1]) * h,
                                                              0))
                                                       return false;
                                               }
                                               return true;
                                           }))
                        return false;
                }
            }
        }
        return true;
    }
};
} // namespace editor::placement

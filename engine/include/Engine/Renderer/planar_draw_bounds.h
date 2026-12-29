// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>
#include <optional>
#include <span>
#include <vector>

namespace tour {
struct World;

// Reflections only need a tightly packed rejection test for unchanged draws.
// Retain conservative distance candidates only. Never cache the winning
// draws or mesh pointers. Clip planes, materials and budgets remain live.
class PlanarDrawBounds {
  public:
    struct Key {
        const World* world = nullptr;
        uint64_t topology{}, transforms{}, bounds{}, residency{}, charts{};
        size_t drawCount{};
        // A host can opt into tracking editable draws. World transform,
        // topology and mesh changes still invalidate the whole table.
        std::optional<uint64_t> sourceRevision{};
        [[nodiscard]] bool CanCache(bool isStatic) const {
            return isStatic || sourceRevision.has_value();
        }
        bool operator==(const Key&) const = default;
    };

    // Delay allocation until consecutive captures agree. A moving or streaming
    // scene keeps the live walk without constantly rebuilding a large array.
    // The negative radius also covers untouched rows past the last draw cap.
    std::span<glm::vec4> Begin(Key key) {
        if (key != key_) {
            key_ = key;
            spheres_.clear();
            order_.clear();
            candidates_.clear();
            warmed_ = false;
            return {};
        }
        if (key.drawCount < 4096)
            return {};
        if (spheres_.empty())
            spheres_.resize(key.drawCount, glm::vec4(0.f, 0.f, 0.f, -1.f));
        return spheres_;
    }

    // Call once after Begin. Build the list only after a stable capture has
    // populated the tracked spheres. The camera can move anywhere inside the
    // guard band without exposing a rejected sphere (triangle inequality).
    // Always include uncached rows, including those past the old draw cap.
    std::span<const uint32_t> Candidates(std::span<const uint32_t> indices,
                                         glm::vec3 eye,
                                         float distance,
                                         const glm::vec4 (&planes)[6]) {
        if (spheres_.empty() || indices.size() < 4096 || !(distance > 0.f) ||
            !std::isfinite(distance) || !std::isfinite(glm::dot(eye, eye)))
            return indices;
        if (!warmed_) {
            warmed_ = true;
            return indices;
        }
        const auto delta = eye - origin_;
        if (distance == distance_ && glm::dot(delta, delta) <= guard_ * guard_ &&
            CoversPlanes(planes, eye) &&
            std::equal(order_.begin(), order_.end(), indices.begin(), indices.end()))
            return candidates_;

        // Matching the actual flag list also covers same-size material and
        // visibility changes that can leave the underlying draw table intact.
        order_.assign(indices.begin(), indices.end());
        candidates_.clear();
        origin_ = eye;
        distance_ = distance;
        guard_ = std::clamp(distance * .0625f, 1.f, 256.f);
        std::copy_n(planes, 6, planes_.begin());
        for (const auto i : indices) {
            const auto& sphere = spheres_[i];
            if (sphere.w >= 0.f) {
                const auto d = glm::vec3(sphere) - eye;
                const float reach = (distance + sphere.w + guard_) * 1.00001f;
                if (glm::dot(d, d) > reach * reach || Outside(sphere))
                    continue;
            }
            candidates_.push_back(i);
        }
        return candidates_;
    }

  private:
    // Bound the change in signed plane distance for every sphere still
    // inside the new distance limit. For a centre p and current eye e,
    // deltaPlane(p) = deltaPlane(e) + dot(deltaNormal, p - e).
    // Only positive shifts can bring a rejected centre into the frustum.
    static constexpr float PlaneTurn = .125f;
    bool CoversPlanes(const glm::vec4 (&planes)[6], glm::vec3 eye) const {
        for (size_t i = 0; i < planes_.size(); ++i) {
            const auto delta = glm::dvec4(planes[i]) - glm::dvec4(planes_[i]);
            const glm::dvec3 n(delta);
            if (!(glm::dot(n, n) <= PlaneTurn * PlaneTurn &&
                  glm::dot(delta, glm::dvec4(eye, 1.0)) <= guard_))
                return false;
        }
        return true;
    }
    bool Outside(const glm::vec4& sphere) const {
        const glm::vec3 p(sphere);
        const float slack = guard_ + PlaneTurn * (distance_ + sphere.w);
        const float rounding = .00001f * (glm::length(p) + distance_ + sphere.w + 1.f);
        for (const auto& plane : planes_) {
            if (glm::dot(glm::vec3(plane), p) + plane.w < -(sphere.w + slack + rounding))
                return true;
        }
        return false;
    }

    std::array<glm::vec4, 6> planes_{};
    Key key_;
    std::vector<glm::vec4> spheres_;
    std::vector<uint32_t> order_, candidates_;
    glm::vec3 origin_{};
    float distance_ = 0.f, guard_ = 0.f;
    bool warmed_ = false;
};
} // namespace tour

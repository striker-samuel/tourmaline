// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// CPU triangle queries for GI, light cookies and reference rendering.
// One TinyBVH owns the topology for ray, visibility and distance queries.
// Conventions:
//  - Rays are two-sided (no backface culling): rooms and thin geometry must
//    be hit from both sides; the caller flips the geometric normal to face
//    the incoming ray for shading.
//  - ClosestDistance returns the unsigned distance to the closest point on
//    any triangle (use ray parity for a signed test).

#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <glm/glm.hpp>

namespace tour {
// (self-sufficient: no smvk types referenced - no bridge needed)

namespace detail {
struct TriangleAcceleration;
}
class TriangleBvh {
  public:
    TriangleBvh();
    ~TriangleBvh();
    TriangleBvh(const TriangleBvh&) = delete;
    TriangleBvh& operator=(const TriangleBvh&) = delete;
    TriangleBvh(TriangleBvh&&) noexcept;
    TriangleBvh& operator=(TriangleBvh&&) noexcept;

    struct Hit {
        float t = 0.0f;
        uint32_t tri = 0;   // triangle index (into the build triangle list)
        glm::vec2 baryUV{}; // barycentric (v, w); u = 1 - v - w
    };

    // Triangles are consumed as a prebuilt vertex + index soup; `triCount`
    // is indices.size() / 3. Triangle k uses indices[3k..3k+2].
    void Build(std::span<const glm::vec3> positions, std::span<const uint32_t> indices);

    bool Empty() const {
        return triCount_ == 0;
    }
    uint32_t TriangleCount() const {
        return triCount_;
    }

    // Triangle IDs always address the original index soup.
    void TriangleVertices(uint32_t k, glm::vec3& v0, glm::vec3& v1, glm::vec3& v2) const;

    glm::vec3 TriangleNormal(uint32_t k) const {
        glm::vec3 v0, v1, v2;
        TriangleVertices(k, v0, v1, v2);
        // Degenerate (zero-area) triangles normalize to NaN; one NaN
        // shading normal poisons the whole probe fit (rhs -> NaN amps),
        // the error metric (NaN error subdivides forever) and the
        // smoothing passes (NaN spreads to neighbors). Fall back to +Y.
        const glm::vec3 c = glm::cross(v1 - v0, v2 - v0);
        const float l2 = glm::dot(c, c);
        if (!(l2 > 1e-20f))
            return glm::vec3(0.0f, 1.0f, 0.0f);
        return c * (1.0f / std::sqrt(l2));
    }

    // Closest hit along the ray (origin + t * dir). Returns false on miss.
    bool Raycast(const glm::vec3& origin, const glm::vec3& dir, float maxDist, Hit& out) const;

    // Occlusion query with early-out: true when any triangle is hit before
    // maxDist. Cheaper than Raycast (no closest tracking, no bookkeeping).
    bool AnyHit(const glm::vec3& origin, const glm::vec3& dir, float maxDist) const;

    // Unsigned distance from point to the closest triangle surface, plus the
    // closest point itself (optional out). Returns a large value when the
    // BVH is empty. Best-first traversal over node AABB lower bounds.
    float ClosestDistance(const glm::vec3& point, glm::vec3* outClosestPoint = nullptr) const;

  private:
    std::unique_ptr<detail::TriangleAcceleration> tree_;
    uint32_t triCount_ = 0;
};
} // namespace tour

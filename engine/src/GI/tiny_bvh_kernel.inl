// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "tiny_bvh_kernel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <queue>
#include <stdexcept>
#include <utility>

// Keep the two upstream implementations in distinct namespaces.
#ifdef TOUR_TINY_AVX2
#define tinybvh tour_tiny_avx2
#elif defined(__x86_64__) || defined(_M_X64)
#define TINYBVH_NO_SIMD
#endif
#define NO_DOUBLE_PRECISION_SUPPORT
#define NO_VOXEL_SUPPORT
#define TINYBVH_IMPLEMENTATION
#include <tiny_bvh.h>

namespace tour {
namespace {

constexpr float kInf = std::numeric_limits<float>::infinity();

inline float SafeSqrt(float v) {
    return v > 0.0f ? std::sqrt(v) : 0.0f;
}

// Ericson, Real-Time Collision Detection: closest point on triangle.
inline glm::vec3 ClosestPointOnTriangle(const glm::vec3& p,
                                        const glm::vec3& a,
                                        const glm::vec3& b,
                                        const glm::vec3& c) {
    const glm::vec3 ab = b - a;
    const glm::vec3 ac = c - a;
    const glm::vec3 ap = p - a;
    const float d1 = glm::dot(ab, ap);
    const float d2 = glm::dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f)
        return a;

    const glm::vec3 bp = p - b;
    const float d3 = glm::dot(ab, bp);
    const float d4 = glm::dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3)
        return b;

    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
        const float denom = 1.0f / (d1 - d3);
        return a + ab * (d1 * denom);
    }

    const glm::vec3 cp = p - c;
    const float d5 = glm::dot(ab, cp);
    const float d6 = glm::dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6)
        return c;

    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
        const float denom = 1.0f / (d2 - d6);
        return a + ac * (d2 * denom);
    }

    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
        const float denom = 1.0f / ((d4 - d3) + (d5 - d6));
        return b + (c - b) * ((d4 - d3) * denom);
    }

    const float denom = 1.0f / (va + vb + vc);
    const float v = vb * denom;
    const float w = vc * denom;
    return a + ab * v + ac * w;
}

inline float PointAabbDistanceSq(const glm::vec3& p,
                                 const tinybvh::bvhvec3& bmin,
                                 const tinybvh::bvhvec3& bmax) {
    float d = 0.0f;
    for (int a = 0; a < 3; ++a) {
        const float e = std::max(bmin[a] - p[a], std::max(0.0f, p[a] - bmax[a]));
        d += e * e;
    }
    return d;
}

struct Kernel final : detail::TriangleAcceleration {
    std::vector<tinybvh::bvhvec4> vertices;
    std::vector<uint32_t> indices;
#ifdef TOUR_TINY_AVX2
    tinybvh::BVH8_CPU bvh;
    const auto& binary() const {
        return bvh.bvh8.bvh;
    }
#else
    tinybvh::BVH4_CPU bvh;
    const auto& binary() const {
        return bvh.bvh4.bvh;
    }
#endif
    void TriangleVertices(uint32_t, glm::vec3&, glm::vec3&, glm::vec3&) const override;
    bool Raycast(const glm::vec3&, const glm::vec3&, float, Hit&) const override;
    bool AnyHit(const glm::vec3&, const glm::vec3&, float) const override;
    float ClosestDistance(const glm::vec3&, glm::vec3*) const override;
};

void Kernel::TriangleVertices(uint32_t k, glm::vec3& a, glm::vec3& b, glm::vec3& c) const {
    auto vertex = [&](uint32_t i) {
        const auto& v = vertices[indices[i]];
        return glm::vec3(v.x, v.y, v.z);
    };
    a = vertex(3 * k);
    b = vertex(3 * k + 1);
    c = vertex(3 * k + 2);
}

// TinyBVH uses a zero lower bound. Keep the existing parametric near clip
// without normalizing the input direction or extending the far endpoint.
constexpr float nearT = 1e-5f;
bool ValidRay(glm::vec3 o, glm::vec3 d, float limit) {
    return limit > nearT && std::isfinite(o.x + o.y + o.z + d.x + d.y + d.z) && glm::dot(d, d) > 0;
}
tinybvh::Ray MakeRay(glm::vec3 o, glm::vec3 d, float limit) {
    o += nearT * d;
    return {{o.x, o.y, o.z}, {d.x, d.y, d.z}, limit - nearT};
}

bool Kernel::Raycast(const glm::vec3& origin, const glm::vec3& dir, float maxDist, Hit& out) const {
    if (!ValidRay(origin, dir, maxDist))
        return false;
    auto ray = MakeRay(origin, dir, maxDist);
    bvh.Intersect(ray);
    if (!(ray.hit.t < maxDist - nearT))
        return false;
    out = {ray.hit.t + nearT, ray.hit.prim, {ray.hit.u, ray.hit.v}};
    return true;
}
bool Kernel::AnyHit(const glm::vec3& origin, const glm::vec3& dir, float maxDist) const {
    return ValidRay(origin, dir, maxDist) && bvh.IsOccluded(MakeRay(origin, dir, maxDist));
}

float Kernel::ClosestDistance(const glm::vec3& point, glm::vec3* outClosestPoint) const {

    const auto* nodes_ = binary().bvhNode;
    struct QueueItem {
        float distSq;
        uint32_t node;
        bool operator<(const QueueItem& o) const {
            return distSq > o.distSq;
        }
    };
    std::priority_queue<QueueItem> queue;
    queue.push({PointAabbDistanceSq(point, nodes_[0].aabbMin, nodes_[0].aabbMax), 0});

    float bestDistSq = kInf;
    glm::vec3 bestPoint(0.0f);
    glm::vec3 v0, v1, v2;

    while (!queue.empty()) {
        const QueueItem item = queue.top();
        queue.pop();
        if (item.distSq >= bestDistSq)
            break;
        const auto& node = nodes_[item.node];
        if (node.triCount > 0) {
            for (uint32_t k = 0; k < node.triCount; ++k) {
                const uint32_t tri = binary().primIdx[node.leftFirst + k];
                TriangleVertices(tri, v0, v1, v2);
                const glm::vec3 cp = ClosestPointOnTriangle(point, v0, v1, v2);
                const float dSq = glm::dot(cp - point, cp - point);
                if (dSq < bestDistSq) {
                    bestDistSq = dSq;
                    bestPoint = cp;
                }
            }
        } else {
            const uint32_t left = node.leftFirst;
            const uint32_t right = left + 1;
            const float dl = PointAabbDistanceSq(point, nodes_[left].aabbMin, nodes_[left].aabbMax);
            if (dl < bestDistSq)
                queue.push({dl, left});
            const float dr =
                PointAabbDistanceSq(point, nodes_[right].aabbMin, nodes_[right].aabbMax);
            if (dr < bestDistSq)
                queue.push({dr, right});
        }
    }
    if (outClosestPoint)
        *outClosestPoint = bestPoint;
    return SafeSqrt(bestDistSq);
}

} // namespace
#ifdef TOUR_TINY_AVX2
std::unique_ptr<detail::TriangleAcceleration> detail::BuildAvx2(
#else
std::unique_ptr<detail::TriangleAcceleration> detail::BuildPortable(
#endif
    std::span<const glm::vec3> positions,
    std::span<const uint32_t> indices) {
    const auto count = uint32_t(indices.size() / 3);
    auto next = std::make_unique<Kernel>();
    next->vertices.reserve(positions.size());
    for (auto v : positions) {
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
            throw std::invalid_argument("Non-finite BVH vertex");
        next->vertices.emplace_back(v.x, v.y, v.z, 0.f);
    }
    next->indices.assign(indices.begin(), indices.begin() + 3 * size_t(count));
    for (auto i : next->indices)
        if (i >= positions.size())
            throw std::out_of_range("Triangle BVH vertex index");
    // Indexed builds borrow both buffers. Keep them stable for the entire tree lifetime.
    next->bvh.Build(tinybvh::bvhvec4slice(next->vertices.data(), uint32_t(next->vertices.size())),
                    next->indices.data(),
                    count);
    return next;
}
} // namespace tour

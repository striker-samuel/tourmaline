// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Asset/meshlet.h>
#include <Engine/Utils/bvh.h>
#include <cmath>
#include <limits>

namespace editor::picking {

// Reuse the retained meshlet partition for object picking. The byte triples
// are meshlet-local indices, not positions in the source index buffer.
// A missing or incompatible partition requests the original triangle walk.
// The caller must discard any partial result on failure.
template <class Intersects, class Triangle>
bool VisitMeshlets(const smvk::CookedMeshlets& data,
                   size_t vertices,
                   size_t indices,
                   const glm::mat4& model,
                   Intersects intersects,
                   Triangle triangle) {
    if (data.meshlets.empty() || data.triangles.size() != indices ||
        data.maxLocalVertex >= vertices)
        return false;

    // Transform the sphere into a conservative world box. Row lengths
    // account for non-uniform scale, mirror and shear without an inverse.
    const auto rows = glm::transpose(glm::mat3(model));
    const glm::vec3 scale(glm::length(rows[0]), glm::length(rows[1]), glm::length(rows[2]));
    size_t cursor = 0;
    for (const auto& m : data.meshlets) {
        const size_t first = m.vertexOffset;
        const size_t end = cursor + size_t(m.triangleCount) * 3;
        if (m.triangleOffset != cursor || end > indices ||
            first + m.vertexCount > data.vertices.size())
            return false;
        if (m.boundRadius > 0 && std::isfinite(m.boundRadius)) {
            const glm::vec3 center(model * glm::vec4(m.boundCenter, 1.f));
            const glm::vec3 extent = scale * m.boundRadius;
            // Keep grazing hits when projecting small features far from the origin.
            const auto slack =
                (glm::abs(center) + extent + 1.f) * (8.f * std::numeric_limits<float>::epsilon());
            if (!intersects(tour::Aabb{center - extent - slack, center + extent + slack})) {
                cursor = end;
                continue;
            }
        }
        for (; cursor < end; cursor += 3) {
            uint32_t v[3];
            for (size_t j = 0; j < 3; ++j) {
                const auto local = data.triangles[cursor + j];
                if (local >= m.vertexCount)
                    return false;
                v[j] = data.vertices[first + local];
                if (v[j] >= vertices)
                    return false;
            }
            triangle(v[0], v[1], v[2]);
        }
    }
    return cursor == indices;
}

} // namespace editor::picking

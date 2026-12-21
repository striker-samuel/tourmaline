// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <Engine/GI/triangle_bvh.h>
namespace tour::detail {
// The SIMD object owns its tree and indexed buffers. Only engine types
// cross this boundary, so an AVX2 build cannot leak its layout or ISA
// into the baseline path.
struct TriangleAcceleration {
    using Hit = TriangleBvh::Hit;
    virtual ~TriangleAcceleration() = default;
    virtual void TriangleVertices(uint32_t, glm::vec3&, glm::vec3&, glm::vec3&) const = 0;
    virtual bool Raycast(const glm::vec3&, const glm::vec3&, float, Hit&) const = 0;
    virtual bool AnyHit(const glm::vec3&, const glm::vec3&, float) const = 0;
    virtual float ClosestDistance(const glm::vec3&, glm::vec3*) const = 0;
};
using BuildTriangles = std::unique_ptr<TriangleAcceleration>(std::span<const glm::vec3>,
                                                             std::span<const uint32_t>);
BuildTriangles BuildPortable;
BuildTriangles BuildAvx2;
} // namespace tour::detail

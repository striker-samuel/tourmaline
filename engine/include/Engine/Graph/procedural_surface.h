// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <vector>

namespace tour {

// Surface placement is evaluated at the GPU root or contour endpoint.
// The slot is a palette index, never a camera-sampled weight.
struct SurfaceLayer {
    // Channel terms can only attenuate, so we can skip entire strata
    // above the largest possible acceptance probability for this layer.
    uint32_t CandidatesPerBatch() const {
        float peak = std::max({weights.x, weights.y, weights.z, weights.w});
        return peak > 0 ? uint32_t(std::ceil(64.f * std::min(1.f, peak))) : 0u;
    }
    glm::vec4 weights{1.f}; // meadow, heath, wetland, alpine, pre-scaled by density
    glm::vec4 channels{0,
                       0,
                       0,
                       4}; // suitability, fertility, wind response, palette slot (4 = global)
    glm::vec4 shape{};     // mesh scale/width/bend/ceiling or foam width/variation/speed/opacity
    glm::vec4 tint{1, 1, 1, 0}; // w = mesh vertex count (zero for generated blades)
};
static_assert(sizeof(SurfaceLayer) == 64 && offsetof(SurfaceLayer, channels) == 16 &&
              offsetof(SurfaceLayer, shape) == 32 && offsetof(SurfaceLayer, tint) == 48);

struct SurfaceMesh {
    // Small detail meshes, expanded once at compile time. No mesh lookup or
    // asset I/O during evaluation. Each GPU draw shares one local vertex table.
    struct Vertex {
        glm::vec4 position, normal;
    };
    static_assert(sizeof(Vertex) == 32);
    static constexpr size_t MaxVertices = 96;
    std::vector<Vertex> vertices;
};

struct ProceduralSurfaces {
    static constexpr size_t MaxMeshes = 4, MaxFoam = 4;
    struct Mesh {
        SurfaceLayer layer;
        std::shared_ptr<const SurfaceMesh> geometry;
    };
    std::array<Mesh, MaxMeshes> meshes{};
    std::array<SurfaceLayer, MaxFoam> foam{};
    size_t meshCount = 0, foamCount = 0;
    bool Valid() const {
        if (meshCount > meshes.size() || foamCount > foam.size())
            return false;
        for (size_t i = 0; i < meshCount; ++i) {
            const auto& mesh = meshes[i];
            size_t n = mesh.geometry ? mesh.geometry->vertices.size() : 0;
            if ((mesh.geometry && n == 0) || n > SurfaceMesh::MaxVertices || n % 3 ||
                mesh.layer.tint.w != float(n))
                return false;
        }
        return true;
    }
};
} // namespace tour

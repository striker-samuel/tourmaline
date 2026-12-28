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
    // Keep the 64-byte GPU layer followed immediately by the mesh.
    // The low three integer bits select the ecotope (4 = global), the
    // next eight store the shore gain in quarter steps and four more
    // select meadow pocket strength. The fractional part carries the road
    // deposit with a half-slot guard band (at least eight bits of precision).
    void SetSite(unsigned paletteSlot,
                 float roadDeposit,
                 float shoreBoost = 0.f,
                 float meadowPockets = 0.f) {
        const auto shore = std::round(4.f * std::clamp(shoreBoost, 0.f, 32.f));
        const auto pockets = std::round(15.f * std::clamp(meadowPockets, 0.f, 1.f));
        channels.w = 2048.f * pockets + 8.f * shore + float(paletteSlot) +
                     .5f * std::clamp(roadDeposit, 0.f, 1.f);
    }
    // Ground cards use the negative tag range. Folded and upright
    // cutouts share the same 64-byte upload and depth path.
    bool GroundCards() const {
        return tint.w < 0.f;
    }
    float ShoreBoost() const {
        return .25f * float((uint32_t(channels.w) >> 3u) & 255u);
    }
    void ClearShoreBoost() {
        channels.w -= float(uint32_t(channels.w) & 0x7f8u);
    }

    // Sea and river deposits are mutually exclusive at a root.
    uint32_t CandidatesPerBatch() const {
        float peak = std::max({weights.x, weights.y, weights.z, weights.w});
        if (tint.w > 0)
            peak *= 1.f + std::max(shape.z, ShoreBoost());
        return peak > 0 ? uint32_t(std::ceil(64.f * std::min(1.f, peak))) : 0u;
    }
    glm::vec4 weights{1.f};         // meadow, heath, wetland, alpine, pre-scaled by density
    glm::vec4 channels{0, 0, 0, 4}; // suitability, fertility, wind response, packed site controls
    glm::vec4 shape{};              // scale/width/bend (rigid mesh bank boost)/ceiling or foam
                                    // width/variation/speed/opacity
    glm::vec4 tint{1, 1, 1, 0};     // w = 0 for blades, 1 + shape variation for meshes, -1 - tint
                                    // variation for ground cards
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
    int terrainMaterial = -1; // optional local terrain layer for detail meshes
};

struct ProceduralSurfaces {
    static constexpr size_t MaxMeshes = 8, MaxFoam = 4;
    struct Mesh {
        SurfaceLayer layer;
        std::shared_ptr<const SurfaceMesh> geometry;
        uint32_t siteSeed = 0;
        float patchiness = 0.f, floor = 0.f, cardDensity = 1.f;
        // A cell reserves 64 distinct root ordinals per batch. At 1x each
        // pair of crossed cards represents six individual blades. At 6x all
        // 64 roots are available. Never spill into the next batch's seed range.
        // Adjust the acceptance threshold too, using the existing GPU layer.
        uint32_t PrepareGrassCards(SurfaceLayer& upload) const {
            const float density = std::clamp(cardDensity, 1.f, 6.f);
            const uint32_t sites = upload.CandidatesPerBatch();
            upload.weights *= density;
            return uint32_t(std::ceil(sites * density / 6.f));
        }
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
            const float tag = mesh.layer.tint.w;
            const bool cutout = tag == 0.f || (tag >= -2.f && tag <= -1.f);
            if (!(mesh.cardDensity >= 1.f && mesh.cardDensity <= 6.f))
                return false;
            if (mesh.siteSeed > 0xffffffu ||
                (mesh.geometry ? !(tag >= 1.f && tag <= 2.f) : !cutout))
                return false;
            if (mesh.layer.GroundCards() &&
                (!(mesh.patchiness >= 0.f && mesh.patchiness <= 1.f) || !std::isfinite(mesh.floor)))
                return false;
            if ((mesh.geometry && n == 0) || n > SurfaceMesh::MaxVertices || n % 3)
                return false;
        }
        return true;
    }
};
} // namespace tour

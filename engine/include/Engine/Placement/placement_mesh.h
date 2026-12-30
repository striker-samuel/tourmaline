// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Asset/meshlet.h>
#include <Engine/Placement/placement_gpu.h>
#include <Engine/Renderer/gpu_scene_static.h>
#include <Engine/Renderer/mesh.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace tour {

// Placement owns only the join from a prototype to GPU Scene's immutable
// cluster window. No copy of vertices, triangles or per-instance transforms.
struct PlacementMeshRange {
    uint32_t first = 0, count = 0, permanent = 0, sheltered = 0;
    uint32_t winter = 0;
    std::array<uint32_t, 3> meshletEnds{};
};
inline constexpr uint32_t kPlacementCardBins = kPlacementCrownBins / 2;
struct PlacementMeshTable {
    uint64_t positions = 0, shading = 0, clusters = 0, vertices = 0, triangles = 0, receivers = 0;
    glm::vec3 eye{};
    uint32_t cascades = 0;
    uint64_t hiz = 0;
    uint32_t hizInfo = 0, cardCount = 0;
    PlacementMeshRange ranges[kPlacementCrownBins]{};
    uint32_t cardClusters[kPlacementCardBins]{};
};
struct PlacementTaskCommand {
    uint32_t x, y, z, firstInstance;
    // Low two bits select the last drawable tier. The remaining bits count
    // permanent meshlets at the start of this prototype, before firstCluster
    // is added. A mixed layout has no verified prefix.
    uint32_t firstCluster, count, tierAndPermanent, slice;
};
static_assert(kPlacementCrownBins == 16 && sizeof(PlacementMeshRange) == 32);
static_assert(offsetof(PlacementMeshTable, ranges) == 80 &&
              offsetof(PlacementMeshTable, cardClusters) == 592 &&
              sizeof(PlacementMeshTable) == 624);
static_assert(sizeof(PlacementTaskCommand) == 32 &&
              offsetof(PlacementTaskCommand, firstInstance) == 12);
static_assert(sizeof(ClusterConstants) == 80 && offsetof(ClusterConstants, triangleOffset) == 64);
static_assert(smvk::kMeshletMaxVertices <= 64 && smvk::kMeshletMaxTriangles <= 128);

// Only whole, single-surface, cooked prototypes can borrow the GPU Scene
// topology. A missing species must drop the complete group back to indexed.
// x = blocks of 32 clusters, y = instances in this tile and prototype bin.
struct PlacementMeshSource {
    uint32_t worldMesh = UINT32_MAX;
    uint32_t vertexCount = 0;
    std::array<uint32_t, 3> meshletEnds{};
    uint32_t clusterCount = 0;

    // One registered meshlet stream covers the complete mesh. Never
    // substitute it for one surface of a multi-material or skinned mesh.
    static PlacementMeshSource FromMesh(uint32_t id,
                                        const StaticMesh& mesh,
                                        std::array<uint32_t, 3> ends = {}) {
        const auto& geo = mesh.geometry;
        if (mesh.skinned || !mesh.meshlets || mesh.meshlets->empty() || geo.surfaces.size() != 1 ||
            geo.surfaces.front().indexCount != geo.indexCount)
            return {};
        return {id, geo.vertexCount, ends, uint32_t(mesh.meshlets->meshlets.size())};
    }
};

// A whole layer shares one material and one draw stream. A missing
// source or an unsupported counted draw keeps the per-tile indexed path.
inline bool CanBatchOpaque(std::span<const PlacementMeshSource> sources,
                           uint32_t prototypes,
                           uint32_t slots,
                           uint32_t drawLimit,
                           uint32_t meshLimit) {
    return prototypes && prototypes <= kPlacementCrownBins && sources.size() == prototypes &&
           slots && uint64_t(slots) * prototypes <= std::min(drawLimit, meshLimit) &&
           std::ranges::all_of(sources, [](const auto& source) {
               return source.worldMesh != UINT32_MAX && source.vertexCount && source.clusterCount;
           });
}

inline bool ResolvePlacementMeshRange(const StaticGeometry& geometry,
                                      PlacementMeshSource source,
                                      const PlacementIndirectCmd& seed,
                                      const glm::uvec4& seasonal,
                                      const smvk::MeshShaderLimits& limits,
                                      uint32_t capacity,
                                      PlacementMeshRange& range) {
    if (!source.vertexCount || source.worldMesh >= geometry.worldMeshMap.size() ||
        seed.vertexOffset < 0 || !seed.indexCount || !capacity)
        return false;
    const auto mesh = geometry.worldMeshMap[source.worldMesh];
    if (mesh >= geometry.meshes.size() || mesh >= geometry.indexedRanges.size() ||
        mesh >= geometry.meshMaxVertexIndex.size() ||
        geometry.indexedRanges[mesh].indexCount != seed.indexCount ||
        geometry.meshMaxVertexIndex[mesh] - uint32_t(seed.vertexOffset) >= source.vertexCount)
        return false;
    const auto& m = geometry.meshes[mesh];
    if (!m.clusterCount || m.clusterCount != source.clusterCount ||
        uint64_t(m.clusterStart) + m.clusterCount > geometry.clusters.size())
        return false;
    const uint64_t blocks = (uint64_t(m.clusterCount) + 31) / 32;
    if (blocks > limits.maxTaskWorkGroupCount[0] || capacity > limits.maxTaskWorkGroupCount[1] ||
        blocks * capacity > limits.maxTaskWorkGroupTotalCount)
        return false;
    range = {m.clusterStart, m.clusterCount, seasonal.x, seasonal.y, seasonal.z};
    const auto& ends = source.meshletEnds;
    if (seasonal.x && ends[0] && ends[0] <= (UINT32_MAX >> 2u) && ends[0] <= ends[1] &&
        ends[1] <= ends[2] && ends[2] <= m.clusterCount)
        range.meshletEnds = ends;
    return true;
}

// Fitted cards reuse the cooked strip, including its atlas UVs. A task
// spans 32 instances of a single meshlet, unlike the solid bins where
// the same 32 lanes process clusters of just one instance.
inline bool ResolvePlacementCardCluster(const StaticGeometry& geometry,
                                        PlacementMeshSource source,
                                        const PlacementIndirectCmd& seed,
                                        const smvk::MeshShaderLimits& limits,
                                        uint32_t capacity,
                                        uint32_t& cluster) {
    PlacementMeshRange range{};
    const auto tasks = (uint64_t(capacity) + 31) / 32;
    if (source.clusterCount != 1 || tasks > limits.maxTaskWorkGroupCount[0] ||
        tasks > limits.maxTaskWorkGroupTotalCount ||
        !ResolvePlacementMeshRange(geometry, source, seed, {}, limits, capacity, range))
        return false;
    const auto& c = geometry.clusters[range.first];
    if (!c.vertexCount || c.vertexCount > 64 || !c.triCount || c.triCount > 128 ||
        c.triCount * 3u != seed.indexCount)
        return false;
    cluster = range.first;
    return true;
}

// Share one diagnostic primitive query across views. Visit every view of
// an eligible layer before advancing to the next layer. Frame zero and
// unscheduled views never claim the query (including parallel recording).
constexpr uint64_t PlacementMeshSample(uint64_t frame, uint32_t view, uint32_t views) {
    if (!frame || frame % 60u || view >= views)
        return UINT64_MAX;
    const auto sample = frame / 60u - 1u;
    return sample % views == view ? sample / views : UINT64_MAX;
}

} // namespace tour

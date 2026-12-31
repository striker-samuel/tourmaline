// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Load-time STATIC geometry registration for the GPU-scene raster backends
// (task/mesh + indexed raster). This is the physical-geometry half the retired
// gfx-filter `State` used to own: the cluster/meshlet tables + the global and
// meshlet index streams, cooked once at load, uploaded once, and shared across
// frames. The GPU-scene RenderDatabase owns IDENTITY (instances/meshes/LODs/
// submeshes); this owns the cooked cluster/meshlet BYTES — one authority, no
// double bookkeeping.

#include <cstdint>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include <Engine/RHI/resource_manager.h>
#include <Engine/Rendergraph/rendergraph.h>

namespace tour {
struct MeshData;
struct World;
} // namespace tour
namespace smvk {
struct CookedMeshlets;
} // namespace smvk

namespace tour {

// Clusters (meshlets) cap: the mesh-shader workgroup covers a WHOLE meshlet,
// so a cluster bigger than this would drop geometry (see meshlet.h's
// kMeshletMaxTriangles, the tighter cook-time limit).
static constexpr uint32_t kMaxClusterTris = 128;
// World-level mesh budget (2^18). The old 8192 cap rejected large scenes
// (the island's ~162k valid meshes); the GPU buffers are sized by the actual
// registered count, so this is an admission ceiling, not a reservation.
// HLSL mirror: GFX_MAX_MESHES (gfxfilter.hlsli).
static constexpr uint32_t kMaxMeshes = 262144;

// Cluster record (CPU). The task/mesh + indexed raster backends read the GPU
// mirror (ClusterConstants below) from the cluster buffer; the filtered
// indexOffset/triCount and the meshlet vertex/triangle windows ride the SAME
// record so both backends address one cluster.
struct Cluster {
    uint32_t mesh = 0;
    uint32_t indexOffset = 0; // into StaticGeometry::filterIndices (uints)
    uint32_t triCount = 0;
    uint32_t vertexOffset = 0;   // into StaticGeometry::meshletVertices (uints)
    uint32_t vertexCount = 0;    // unique local vertices
    uint32_t triangleOffset = 0; // into StaticGeometry::meshletTriangles (uints)
    glm::vec3 boundCenter{0.0f};
    float boundRadius = 0.0f;
    glm::vec3 coneApex{0.0f};
    glm::vec3 coneAxis{0.0f, 1.0f, 0.0f};
    float coneCutoff = 1.0f;
};

struct Mesh {
    uint32_t clusterStart = 0;
    uint32_t clusterCount = 0;
};

// Physical indexed range generated alongside the static index stream.
// firstIndex is relative to clusterIndexBase until upload completes. This
// describes the SAME immutable index payload as the meshlet registrations,
// without re-walking GfxFilter's cluster table in the raster publisher.
struct IndexedRange {
    uint32_t firstIndex = 0;
    uint32_t indexCount = 0;
    int32_t vertexOffset = 0; // raw World::Surface baseVertex; meshlet form uses zero
};
static_assert(sizeof(IndexedRange) == 12);

// GPU byte-mirror of Cluster (uploaded by UploadStaticData).
struct ClusterConstants {
    uint32_t indexOffset = 0; // into the cluster-ordered index buffer (uints)
    uint32_t triCount = 0;
    uint32_t vertexOffset = 0; // into the meshlet unique-vertex buffer (uints)
    uint32_t vertexCount = 0;  // unique local vertices
    glm::vec3 boundCenter{0.0f};
    float boundRadius = 0.0f;
    glm::vec3 coneApex{0.0f};
    float coneCutoff = 1.0f;
    glm::vec3 coneAxis{0.0f, 1.0f, 0.0f};
    float conePad = 0.0f;
    uint32_t triangleOffset = 0; // into the meshlet local-triangle buffer (uints)
    uint32_t pad1[3] = {};
};
static_assert(sizeof(ClusterConstants) == 80);

// The static registration surface: plain data, one instance owned by the
// app renderer. Frozen after UploadStaticData, safe to share across frames.
struct StaticGeometry {
    struct StreamKey {
        uint64_t page;
        uint32_t index, generation, vertex;
        bool operator==(const StreamKey&) const = default;
        struct Hash {
            size_t operator()(const StreamKey& k) const {
                return size_t(k.page * 16777619u + k.generation * 31u + k.index) ^ k.vertex;
            }
        };
    };
    struct Counts {
        size_t indices = 0, clusters = 0, vertices = 0, triangles = 0, meshes = 0;
        bool fits(const Counts& cap) const {
            return indices <= cap.indices && clusters <= cap.clusters && vertices <= cap.vertices &&
                   triangles <= cap.triangles && meshes <= cap.meshes;
        }
    };
    Counts counts() const {
        return {filterIndices.size(),
                clusters.size(),
                meshletVertices.size(),
                meshletTriangles.size(),
                meshes.size()};
    }
    // A page departure changes only the live world mappings. Old table
    // entries are immutable until the next full, flight-safe compaction.
    std::unordered_map<StreamKey, uint32_t, StreamKey::Hash> registrations;
    Counts capacity{};
    bool streaming = false;
    std::vector<uint32_t> filterIndices;    // cluster-ordered global vertex ids
    std::vector<uint32_t> meshletVertices;  // unique vertex windows (global ids)
    std::vector<uint32_t> meshletTriangles; // 3 packed u8 local ids per uint
    std::vector<Cluster> clusters;
    std::vector<Mesh> meshes;
    // Per-gfx-mesh max vertex id referenced by the meshlet index stream (into
    // the global static vertex heap). Computed at REGISTRATION time (the
    // indices are already walked to build filterIndices), so the renderer's
    // capacity check is O(meshes) instead of re-scanning every index.
    std::vector<uint32_t> meshMaxVertexIndex;
    std::vector<IndexedRange> indexedRanges; // one range per mesh registration
    bool indexedRangesResident = false;      // false across reset or failed upload
    std::vector<glm::vec4> meshBounds;       // per-mesh union bound (center.xyz, radius)
    uint32_t clusterIndexBase = 0;           // region base in uint32 indices (0 = none)
    uint64_t clusterIndexAllocBits = 0;      // VMA virtual-allocation bits
    smvk::LogicalBufferHandle indexHeapLogical{};
    smvk::Holder<smvk::BufferHandle> clusterBuffer;
    smvk::LogicalBufferHandle clusterLogical{};
    smvk::Holder<smvk::BufferHandle> meshletVertexBuffer;
    smvk::LogicalBufferHandle meshletVertexLogical{};
    smvk::Holder<smvk::BufferHandle> meshletTriangleBuffer;
    smvk::LogicalBufferHandle meshletTriangleLogical{};
    smvk::Holder<smvk::BufferHandle> meshesBuffer;
    smvk::LogicalBufferHandle meshesLogical{};
    smvk::Holder<smvk::BufferHandle> meshBoundsBuffer;
    smvk::LogicalBufferHandle meshBoundsLogical{};
    // World mesh -> gfx mesh identity (UINT32_MAX = not filterable; that
    // world mesh draws direct). Filled by RegisterWorldMeshes; the
    // canonical geometry identity for the GPU-scene raster backends.
    std::vector<uint32_t> worldMeshMap;
    // world mesh -> per-LOD gfx mesh id (worldLodMeshMap[w][l];
    // UINT32_MAX = that LOD draws direct; [w][0] mirrors worldMeshMap[w]).
    std::vector<std::vector<uint32_t>> worldLodMeshMap;
};

// Registers one mesh's retained upload as clusters/meshlets (runtime path).
// Returns the mesh index, or UINT32_MAX on failure.
uint32_t RegisterMeshFromUpload(StaticGeometry& s, const MeshData& upload, uint32_t baseVertex);

// Registers a cooked meshlet set as clusters/meshlets (pak path). Returns the
// mesh index, or UINT32_MAX on failure.
uint32_t RegisterMeshFromCooked(StaticGeometry& s,
                                const smvk::CookedMeshlets& cooked,
                                uint32_t baseVertex);

// Bakes filterIndices/clusters/meshlet streams into GPU buffers (call once
// after all RegisterMeshFrom* calls).
void UploadStaticData(StaticGeometry& s, smvk::ResourceManager& ctx, smvk::RenderGraph& rg);

// Clears the load-time registration state (filterIndices/clusters/meshes/
// meshlet streams).
void ResetStaticRegistrations(StaticGeometry& s);

// Walks a World's mesh locations once: registers cooked-meshlet meshes
// (pak path) and retained-upload meshes (runtime path) into `s`, and fills
// worldMeshMap / worldLodMeshMap. Anything else maps to UINT32_MAX (direct
// draw). This is the static-geometry OWNER's registration walk — it no longer
// lives on the legacy GfxRenderer.
void RegisterWorldMeshes(StaticGeometry& s, const tour::World& world);
void RefreshStreamedMeshes(StaticGeometry& s,
                           const tour::World& world,
                           smvk::ResourceManager& ctx,
                           smvk::RenderGraph& rg);

// ---- world-mesh -> gfx-mesh identity (the canonical lookup surface) ----
[[nodiscard]] inline uint32_t GfxMeshForWorldMesh(const StaticGeometry& s, uint32_t worldMesh) {
    return worldMesh < s.worldMeshMap.size() ? s.worldMeshMap[worldMesh] : UINT32_MAX;
}
[[nodiscard]] inline uint32_t GfxMeshForLod(const StaticGeometry& s,
                                            uint32_t worldMesh,
                                            uint32_t lod) {
    if (worldMesh >= s.worldLodMeshMap.size())
        return UINT32_MAX;
    const auto& chain = s.worldLodMeshMap[worldMesh];
    if (lod >= chain.size())
        return UINT32_MAX;
    return chain[lod];
}
[[nodiscard]] inline bool IsMeshFiltered(const StaticGeometry& s, uint32_t worldMesh) {
    return worldMesh < s.worldMeshMap.size() && s.worldMeshMap[worldMesh] != UINT32_MAX;
}

} // namespace tour

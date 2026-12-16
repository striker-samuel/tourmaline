// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Cook-time meshlet path (meshoptimizer). Cooked once in the pak cooker from
// the optimized `::tour::MeshData`, persisted in the Mesh blob, loaded into
// `::tour::StaticMesh::meshlets` at runtime. Nothing in the renderer consumes this
// yet — it is the data foundation for a future indirect/mesh-shader pass.
//
// Layout mirrors meshoptimizer: each meshlet references `vertexCount`
// entries in `vertices` (global vertex ids) starting at `vertexOffset`, and
// `triangleCount * 3` bytes in `triangles` (local ids into the meshlet's
// vertex window) starting at `triangleOffset`.

#include <cstdint>
#include <string>
#include <vector>

#include <glm/glm.hpp>

// (moved: ::tour::MeshData is ENGINE-OWNED/tour:: — the smvk fwd decl
// became a using-declaration so it cannot collide with mesh.h's compat
// re-export; CookedMeshlets stays smvk::)
namespace tour {
struct MeshData;
}
namespace smvk {
struct CookedMeshlets;

// THE meshlet size limits (kMax constants — the one place the number lives).
// 64v/96t (the meshoptimizer "reasonable" profile): one mesh-shader workgroup
// (64 threads, indexed output — see gpu_scene_task_mesh.hlsli
// GS_MESH_MAX_VERTS/GS_MESH_MAX_TRIS) covers a WHOLE meshlet. For bistro the
// partitioner is vertex-limited (~41 verts avg, 26% at the 64-vertex cap),
// so the triangle budget is headroom, not the lever; 96 keeps the mesh-shader
// primitive array smaller than 124 with no meaningful tri-capping (0.6%).
// Everything defaults to these (MeshletConfig, TourCook, the cooker CLI) and
// BuildMeshletsForUpload CLAMPS over-limit configs down to them.
inline constexpr uint32_t kMeshletMaxVertices = 64;
inline constexpr uint32_t kMeshletMaxTriangles = 96;

struct MeshletConfig {
    bool enabled = false; // off by default; cooker opts in via CLI
    uint32_t maxVertices = kMeshletMaxVertices;
    uint32_t maxTriangles = kMeshletMaxTriangles;
    // Normal-cone pressure for meshopt's partition scoring. 0 (meshopt's
    // default, the canon): the facing-split repair (BuildMeshletsForUpload)
    // owns cone quality — the cone weight proved unable to stop meshopt's
    // layer mixing (its vertex-budget priority outranks the cone score,
    // and the kd-tree fallback ignores facing entirely; the knight stayed
    // ~97% degenerate at 0 / 0.5 / 1.0).
    float coneWeight = 0.0f;
    // SPATIAL LOCALITY (meshopt_buildMeshletsFlex): the classic builder
    // fills every meshlet to its triangle cap even when that means merging
    // DISCONNECTED regions — a meshlet straddling two body parts carries a
    // huge non-containing bound, which is exactly what blows the sphere/cone
    // cull and reads as holes/stretched triangles. A positive splitFactor
    // switches to the flex builder, which stops growing a meshlet when the
    // radius would have to grow too far for the extra triangles (splitFactor
    // 2.0 is meshopt's recommended value). minTriangles is the lower tri
    // budget the flex builder may stop at (0 = auto maxTriangles/4). The
    // worst-case meshlet bound uses minTriangles, not maxTriangles.
    uint32_t minTriangles = 0;
    float splitFactor = 0.0f;
};

struct MeshletStats {
    uint32_t meshletCount = 0;
    uint32_t totalTriangles = 0;
    uint32_t maxVertsUsed = 0;
    uint32_t maxTrisUsed = 0;
    // Shape-quality dashboard (the "are these meshlets well-formed" print):
    // radius is MESH-LOCAL model units; the cone cutoff is meshopt's
    // cos(half-angle) — 1 = razor-tight planar cone (best culling),
    // <=0 = hemisphere-or-worse (the cone test never fires), and a
    // degenerate cone (zero axis) keeps unconditionally (GfxConeCulled's
    // len2 < 1e-12). Ill-formed sets: big mean/max radius + mean cutoff
    // near 0 (meshlets straddling disjoint body parts). splitMeshlets =
    // how many were facing-split (the degenerate-cone repair; see
    // BuildMeshletsForUpload's block comment).
    float maxRadius = 0.0f;
    float meanRadius = 0.0f;
    float meanCutoff = 0.0f;
    uint32_t degenerateCones = 0;
    uint32_t splitMeshlets = 0;
};

struct Meshlet {
    uint32_t vertexOffset = 0;
    uint32_t vertexCount = 0;
    uint32_t triangleOffset = 0; // byte offset into CookedMeshlets::triangles
    uint32_t triangleCount = 0;

    glm::vec3 boundCenter{0.0f};
    float boundRadius = 0.0f;
    glm::vec3 coneApex{0.0f};
    glm::vec3 coneAxis{0.0f, 1.0f, 0.0f};
    float coneCutoff = 1.0f;
};

struct CookedMeshlets {
    std::vector<Meshlet> meshlets;
    std::vector<uint32_t> vertices; // global vertex ids
    std::vector<uint8_t> triangles; // 3 bytes per triangle (local ids)
    // Max vertex id referenced by `vertices` (upload-local, before the
    // runtime baseVertex lift). Computed at cook time so the loader /
    // registration can derive the heap-global max id in O(1) instead of
    // re-walking the expanded index stream.
    uint32_t maxLocalVertex = 0;

    bool empty() const {
        return meshlets.empty();
    }
    size_t byteSize() const;
};

// Builds meshlets from an (already vertex-cache-optimized) upload.
// Returns false on degenerate input / disabled config / builder failure,
// leaving `out` empty. `err` describes the failure when non-null.
bool BuildMeshletsForUpload(const ::tour::MeshData& upload,
                            const MeshletConfig& config,
                            CookedMeshlets* out,
                            MeshletStats* outStats = nullptr,
                            std::string* err = nullptr);

// ---------------------------------------------------------------------------
// Indirect-draw staging (CPU only, no renderer wiring yet).
//
// Expands each meshlet into global-vertex-id triangles appended to
// `outIndices`, and emits one DrawIndexedIndirect-style command per meshlet
// over that buffer. A future pass can upload `outIndices` once and issue the
// commands via indirect draws (one per meshlet, or multi-draw indirect).
// ---------------------------------------------------------------------------

struct MeshletDrawCommand {
    uint32_t indexCount = 0;
    uint32_t instanceCount = 1;
    uint32_t firstIndex = 0;
    int32_t baseVertex = 0; // always 0: indices are global vertex ids
    uint32_t meshletIndex = 0;
};

void BuildMeshletIndirectCommands(const CookedMeshlets& cooked,
                                  std::vector<uint32_t>& outIndices,
                                  std::vector<MeshletDrawCommand>& outCommands);

} // namespace smvk

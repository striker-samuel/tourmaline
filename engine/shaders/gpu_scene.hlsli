// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Mirrored payloads for Engine/Renderer/gpu_scene.h.
#include "gpu_table.hlsli"
#include "double_float.hlsli"

// GPU_STRUCT_NAME(GpuSceneMesh)
struct GpuSceneMesh {
    uint firstLod;
    uint lodCount;
    uint residentMask;
    uint flags;
};

// Lod flags: 1 = resident payload, 2 = bound metadata known,
// 4 = registered in the transient meshlet geometry table.
// 8 = shadow-only proxy level (the AABB box): skipped by the lit view.
// Mesh flags: 1 = conservative bounds known for ALL LODs.
// GPU_STRUCT_NAME(GpuSceneLod)
struct GpuSceneLod {
    uint firstSubmesh;
    uint submeshCount;
    float simplifyError;
    uint flags;
};
#define GPU_SCENE_LOD_SHADOW_ONLY (1u << 3)

// GPU_STRUCT_NAME(GpuSceneSubmesh)
struct GpuSceneSubmesh {
    uint geometryId;
    uint materialId;
    uint pipelineGroup;
    uint passMask;
};

// Additional GPU raster classification in Instance.refs.w.
#define GPU_SCENE_INSTANCE_DOUBLE_SIDED (1u << 12)
#define GPU_SCENE_INSTANCE_MASKED (1u << 10)
#define GPU_SCENE_INSTANCE_DITHER_CLOSEUP (1u << 13)
#define GPU_SCENE_INSTANCE_PROJECT_LIT (1u << 14)
#define GPU_SCENE_INSTANCE_SKINNED (1u << 15)
#define GPU_SCENE_INSTANCE_VEGETATION (1u << 20)
// Per-instance render overrides (mirror InstanceFlag* in gpu_scene.h).
#define GPU_SCENE_INSTANCE_FORCED_DIRECT (1u << 16)
#define GPU_SCENE_INSTANCE_FORCE_LOD0 (1u << 17)
#define GPU_SCENE_INSTANCE_HIGHLIGHT (1u << 18)
// GPU_STRUCT_NAME(GpuSceneInstance)
struct GpuSceneInstance {
    DoubleFloat3 worldPosition;
    float4 basisX;
    float4 basisY;
    float4 basisZ;
    float4 localSphere;
    uint4 refs;
    uint userData;   // resolved material-instance userData (lit input at loc 9)
    uint3 reserved;  // padding (mirrors C++ Instance reserved[3])
};

// Hierarchical (sub-hierarchy) instancing (mirror gpu_scene.h HierarchyInstance):
// one placement of a shared [hierarchyStart, +count) node range.
// GPU_STRUCT_NAME(GpuSceneHierarchyInstance)
struct GpuSceneHierarchyInstance {
    uint hierarchyStart;
    uint hierarchyCount;
    uint transformStart;
    uint flags;
    float4 translate; // xyz world translation, w reserved
    float4 rotate;    // xyz Euler degrees, w reserved
    float4 scale;     // xyz per-axis scale, w reserved
    float4 boundsMin; // aggregate AABB min (cell-root space), w reserved
    float4 boundsMax; // aggregate AABB max (cell-root space), w reserved
};

// One node of a shared sub-hierarchy range: renderable identity (mesh,
// material, bounds, flags — the fields Instance.refs/localSphere carry) plus
// its cell-root-relative transform. Indexed by HierarchyInstance.transformStart.
// GPU_STRUCT_NAME(GpuSceneHierarchyTransform)
struct GpuSceneHierarchyTransform {
    uint4 refs;         // mesh slot, mesh generation, material, flags
    float4 localSphere; // xyz mesh-local center, w radius
    float4x4 local;     // cell-root-relative transform
};

// Instance references are never draw IDs: generation must match the
// GpuSceneInstanceRow identity before GPU culling/draw expansion.
// GPU_STRUCT_NAME(GpuSceneLeafMember)
struct GpuSceneLeafMember { uint4 ref; };
// GpuSceneLeaf.range: x = first LeafMember row, y = member count,
// z bit 0 = all member bounds complete, w reserved.
// GPU_STRUCT_NAME(GpuSceneLeaf)
struct GpuSceneLeaf {
    DoubleFloat3 worldCenter;
    float4 halfExtents;
    uint4 range;
};

// Layout::WithIdentity. The published slot count includes tombstones.
// The array bound is the shader ceiling, never the number of live records.
static const uint GpuSceneMaxSlots = 4194304u;

typedef gpu::Row<GpuSceneMesh> GpuSceneMeshRow;
typedef gpu::Row<GpuSceneLod> GpuSceneLodRow;
typedef gpu::Row<GpuSceneSubmesh> GpuSceneSubmeshRow;
typedef gpu::Row<GpuSceneInstance> GpuSceneInstanceRow;
typedef gpu::Row<GpuSceneHierarchyInstance> GpuSceneHierarchyInstanceRow;
typedef gpu::Row<GpuSceneHierarchyTransform> GpuSceneHierarchyTransformRow;
typedef gpu::Row<GpuSceneLeaf> GpuSceneLeafRow;
typedef gpu::Row<GpuSceneLeafMember> GpuSceneLeafMemberRow;

typedef gpu::Table<GpuSceneMeshRow, GpuSceneMaxSlots> GpuSceneMeshes;
typedef gpu::Table<GpuSceneLodRow, GpuSceneMaxSlots> GpuSceneLods;
typedef gpu::Table<GpuSceneSubmeshRow, GpuSceneMaxSlots> GpuSceneSubmeshes;
typedef gpu::Table<GpuSceneInstanceRow, GpuSceneMaxSlots> GpuSceneInstances;
typedef gpu::Table<GpuSceneHierarchyInstanceRow, GpuSceneMaxSlots> GpuSceneHierarchyInstances;
typedef gpu::Table<GpuSceneHierarchyTransformRow, GpuSceneMaxSlots> GpuSceneHierarchyTransforms;
typedef gpu::Table<GpuSceneLeafRow, GpuSceneMaxSlots> GpuSceneLeaves;
typedef gpu::Table<GpuSceneLeafMemberRow, GpuSceneMaxSlots> GpuSceneMembers;

// CPU mirror: WorldRenderer::GpuSceneTransparentSource (resolved instance id).
struct GpuSceneTransparentSource {
    uint node;
    uint meshId;
    uint materialId;
    uint instanceSlot;
    uint instanceGeneration;
    uint leafSlot; // dense Database.leaves slot (InvalidIndex = fail open)
};
typedef gpu::Table<GpuSceneTransparentSource, GpuSceneMaxSlots> GpuSceneTransparentSources;

// The placement's LINEAR part, applied to a column vector: scale, then Z, Y,
// X rotation (degrees) — the same T*Rx*Ry*Rz*S order as the CPU
// ComposePlacement. Translation is added separately (split for precision).
float3 GpuSceneHierarchyPlacementVector(GpuSceneHierarchyInstance placement, float3 v) {
    float3 s, c;
    sincos(radians(placement.rotate.xyz), s, c);
    v *= placement.scale.xyz;
    v = float3(c.z * v.x - s.z * v.y, s.z * v.x + c.z * v.y, v.z);
    v = float3(c.y * v.x + s.y * v.z, v.y, -s.y * v.x + c.y * v.z);
    return float3(v.x, c.x * v.y - s.x * v.z, s.x * v.y + c.x * v.z);
}

// Compose one node of a hierarchy placement into a full GpuSceneInstance:
// world = placement * local. The node's renderable identity (mesh/material/
// bounds/flags) comes from the HierarchyTransform row; the placement supplies
// translate/rotate/scale. The translation is TwoSum-split so summing the cell's
// large world origin and the small node offset does not lose precision.
GpuSceneInstance GpuSceneComposeHierarchyInstance(GpuSceneHierarchyInstance placement,
                                                  GpuSceneHierarchyTransform node) {
    GpuSceneInstance result;
    result.refs = node.refs;
    result.localSphere = node.localSphere;
    result.userData = 0;
    result.reserved = uint3(0, 0, 0);
    result.basisX = float4(GpuSceneHierarchyPlacementVector(placement, mul(node.local, float4(1, 0, 0, 0)).xyz), 0);
    result.basisY = float4(GpuSceneHierarchyPlacementVector(placement, mul(node.local, float4(0, 1, 0, 0)).xyz), 0);
    result.basisZ = float4(GpuSceneHierarchyPlacementVector(placement, mul(node.local, float4(0, 0, 1, 0)).xyz), 0);
    const float3 offset = GpuSceneHierarchyPlacementVector(placement, mul(node.local, float4(0, 0, 0, 1)).xyz);
    precise float3 high = placement.translate.xyz + offset;
    precise float3 b = high - placement.translate.xyz;
    precise float3 low = (placement.translate.xyz - (high - b)) + (offset - b);
    result.worldPosition.high = float4(high, 0);
    result.worldPosition.low = float4(low, 0);
    return result;
}

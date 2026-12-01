// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Mirrored layout for Engine/Renderer/gpu_scene.h; currently declarations
// only. The subsequent GPU visibility PR will define buffer-pointer readers,
// generation validation and persistent -> transient expansion.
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
// Mesh flags: 1 = conservative bounds known for ALL LODs.
// GPU_STRUCT_NAME(GpuSceneLod)
struct GpuSceneLod {
    uint firstSubmesh;
    uint submeshCount;
    float simplifyError;
    uint flags;
};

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
};

// One node's cell-root-relative transform (the transform range indexed by
// HierarchyInstance.transformStart).
// GPU_STRUCT_NAME(GpuSceneHierarchyTransform)
struct GpuSceneHierarchyTransform {
    float4x4 local; // cell-root-relative transform
};

// The placement uses T * Rx * Ry * Rz * S (degrees), just like the CPU
// oracle. Apply scale, then Z, Y, X to a column vector.
float3 GpuSceneHierarchyPlacementVector(GpuSceneHierarchyInstance placement, float3 v) {
    float3 s, c;
    sincos(radians(placement.rotate.xyz), s, c);
    v *= placement.scale.xyz;
    v = float3(c.z * v.x - s.z * v.y, s.z * v.x + c.z * v.y, v.z);
    v = float3(c.y * v.x + s.y * v.z, v.y, -s.y * v.x + c.y * v.z);
    return float3(v.x, c.x * v.y - s.x * v.z, s.x * v.y + c.x * v.z);
}

// Expansion consumers can reuse the existing instance-space cull/LOD/raster
// math by replacing only its affine transform. Mesh/material/bounds/flags
// remain the prototype's. Keep the translation split: summing the cell's
// large world origin and small node offset into one float loses precision.
GpuSceneInstance GpuSceneComposeHierarchyInstance(
    GpuSceneInstance prototype,
    GpuSceneHierarchyInstance placement,
    GpuSceneHierarchyTransform transform) {
    prototype.basisX = float4(GpuSceneHierarchyPlacementVector(
        placement, mul(transform.local, float4(1, 0, 0, 0)).xyz), 0);
    prototype.basisY = float4(GpuSceneHierarchyPlacementVector(
        placement, mul(transform.local, float4(0, 1, 0, 0)).xyz), 0);
    prototype.basisZ = float4(GpuSceneHierarchyPlacementVector(
        placement, mul(transform.local, float4(0, 0, 1, 0)).xyz), 0);
    float3 offset = GpuSceneHierarchyPlacementVector(
        placement, mul(transform.local, float4(0, 0, 0, 1)).xyz);
    // Error-free TwoSum of the two float32 terms (without reassociation).
    precise float3 high = placement.translate.xyz + offset;
    precise float3 b = high - placement.translate.xyz;
    precise float3 low = (placement.translate.xyz - (high - b)) + (offset - b);
    prototype.worldPosition.high = float4(high, 0);
    prototype.worldPosition.low = float4(low, 0);
    return prototype;
}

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

// GPU row identity: x generation, y alive. ALWAYS validate both when
// a future GPU consumer follows a generational reference.
struct GpuSceneMeshRow { GpuSceneMesh value; uint4 identity; };
struct GpuSceneLodRow { GpuSceneLod value; uint4 identity; };
struct GpuSceneSubmeshRow { GpuSceneSubmesh value; uint4 identity; };
struct GpuSceneInstanceRow { GpuSceneInstance value; uint4 identity; };
struct GpuSceneHierarchyInstanceRow { GpuSceneHierarchyInstance value; uint4 identity; };
struct GpuSceneHierarchyTransformRow { GpuSceneHierarchyTransform value; uint4 identity; };
struct GpuSceneLeafRow { GpuSceneLeaf value; uint4 identity; };
struct GpuSceneLeafMemberRow { GpuSceneLeafMember value; uint4 identity; };

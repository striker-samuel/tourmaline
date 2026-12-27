// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
// WorldRenderer submits task and mesh work for compatible programs
// on supported devices once topology and stream residency are ready.
#include "gpu_platform.hlsli"
#include "gpu_scene_geometry_limits.hlsli"
#include "gpu_scene.hlsli"
#include "hzb.hlsli"

#define GS_TASK_THREADS 32u
#define GS_MESH_THREADS 32u
#define GS_MESH_MAX_TRIS 96u
#define GS_MESH_MAX_VERTS 64u
#define GS_MAX_TASK_GROUPS 16777216u
#define GS_MAX_WORK 1048576u
#define GS_MAX_CLUSTERS 4194304u
#define GS_MAX_VERTICES 44739242u
// Shader addressing ceiling. The launch budget can be smaller and
// the push carries the actual available index word count.
#define GS_MAX_INDEX_WORDS (2048u * 1024u * 1024u / 4u)

struct GsTaskGroup {
    uint workSlot;
    uint firstCluster;
    uint clusterCount;
    uint rasterClass;
};
typedef gpu::Table<GsTaskGroup, GS_MAX_TASK_GROUPS> GsTaskGroups;
struct GsWorkRow { uint4 identity; uint4 detail; };
typedef gpu::Table<GsWorkRow, GS_MAX_WORK> GsWork;
struct GsCluster { uint4 a; float4 b; float4 c; float4 d; uint4 e; };
typedef gpu::Table<GsCluster, GS_MAX_CLUSTERS> GsClusters;
struct GsView {
    DoubleFloat3 origin;
    float4 planes[6];
};
struct GsRasterView {
    float4x4 relativeViewProjection;
    DoubleFloat3 origin;
};
struct GsIndexedGeometry { uint indexCount; uint firstIndex; int vertexOffset; uint flags; };
typedef gpu::Table<GsIndexedGeometry, GS_MAX_GEO> GsGeometry;
struct GsAliases { uint slots[GS_MAX_GEO]; };
struct GsIndices { uint index[GS_MAX_INDEX_WORDS]; };
struct GsPositions { uint word[GS_MAX_VERTICES * 3u]; };
struct GsShading { uint word[GS_MAX_VERTICES * 4u]; };
// Indexed-meshlet streams (mesh shader): each cluster's unique local vertex
// window (global vertex ids, lifted) and its local triangle ids (3 packed u8
// ids per uint, one uint per triangle). Sized by the same vertex/index caps
// as the position/indices heaps (the unique window is a subset of each).
struct GsMeshletVerts { uint id[GS_MAX_VERTICES]; };
struct GsMeshletTris { uint tri[GS_MAX_INDEX_WORDS / 3u]; };
// Deformed heap (5 words/vertex: pos3, normalW, tangentW) — a local mirror of
// GfxSkinDeformedHeap so the task/mesh stages stay free of gfxfilter.hlsli.
struct GsSkinDeformedHeap { uint word[GS_MAX_VERTICES * 5u]; };

// All task passes in a frame address the same group list and lane order.
struct GsTemporalHistory { uint masks[GS_MAX_TASK_GROUPS]; };

// Previous-frame instance transform (the batched motion mesh shader's
// history). Indexed by PERSISTENT instance slot; generation matches the
// instance row's identity.x at snapshot time so a recycled slot never
// ghosts motion. Layout mirrors C++ GpuScenePrevTransform (96 B).
struct GsPrevTransform {
    DoubleFloat3 worldPosition;
    float4 basisX;
    float4 basisY;
    float4 basisZ;
    uint4 generation; // x = instance generation at snapshot, yzw pad
};
typedef gpu::Table<GsPrevTransform, GpuSceneMaxSlots> GsPrevTransforms;

struct GsTaskOffsets { uint values[GS_MAX_WORK + 1u]; };

// These three specializations are reachable only through the nested BDA
// block. Force their definitions here. Lazy instantiation crashes the DXC
// SPIR-V backend in Vulkan SDK 1.4.357 when lowering the task/mesh push.
template struct gpu::Table<GsTaskGroup, GS_MAX_TASK_GROUPS>;
template struct gpu::Table<GsIndexedGeometry, GS_MAX_GEO>;
template struct gpu::Table<GsPrevTransform, GpuSceneMaxSlots>;

// This struct is a GPU-addressable parameter buffer, NOT push constants.
// Both shader stages receive a short push containing its BDA, group slice
// and raster class. Do not change its member order without an ABI check.
struct GsTaskMeshParams {
    GPU_PTR_READ(GsTaskGroups) groups;
    GPU_PTR_READ(GsWork) work;
    GPU_PTR_READ(GsClusters) clusters;
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_READ(GsView) cullView;
    GPU_PTR_READ(GsRasterView) rasterView;
    GPU_PTR_READ(GsGeometry) geometry;
    GPU_PTR_READ(GsAliases) aliases;
    GPU_PTR_READ(GsIndices) indices;
    GPU_PTR_READ(GsPositions) positions;
    GPU_PTR_READ(GsShading) shading;
    GPU_PTR_READ(GsTaskOffsets) taskOffsets;
    uint workCount;
    uint instanceCount;
    uint clusterCount;
    uint geometryCount;
    uint aliasCount;
    uint indexBase;
    uint indexWordCapacity;
    uint vertexCapacity;
    uint viewValid;
    uint coneEnabled;
    uint workCapacity;
    uint debugMode; // 0 = lit, 1 = meshlet colors, 2 = LOD colors
    GPU_PTR_READ(HzbBuffer) hiz; // reversed-Z MIN Hi-Z (meshlet occlusion), null = disabled
    uint hizWidth;
    uint hizHeight;
    uint hizMips;
    uint hizValid; // 1 = run the meshlet occlusion test
    GPU_PTR_READ(GsMeshletVerts) meshletVertices; // indexed-meshlet unique vertex windows
    GPU_PTR_READ(GsMeshletTris) meshletTriangles; // indexed-meshlet local triangle ids (3 u8/uint)
    GPU_PTR_READ(GsTemporalHistory) historyPrevious;
    GPU_PTR(GsTemporalHistory) historyCurrent;
    uint historyCapacity;
    uint historyValid;
    // Motion tail (appended for the batched motion mesh shader): the previous
    // camera-relative view + previous instance transforms, generation-
    // validated. prevSlots bounds the prev read against a shrunken snapshot.
    GPU_PTR_READ(GsRasterView) prevView;
    GPU_PTR_READ(GsPrevTransforms) prevTransforms;
    uint prevValid; // 1 = previous history is usable
    uint prevSlots; // previous snapshot's instance count
    uint sampleWidth;  // 232, single-sample fill target, zero disables
    uint sampleHeight; // 236
};
struct GsTaskMeshPush {
    // Task/mesh has no per-draw model matrix. Bytes 0..64 carry direct
    // geometry addresses; scene fragment fields at 64..192 stay unchanged.
    GPU_PTR_READ(GsWork) work;
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_READ(GsClusters) clusters;
    GPU_PTR_READ(GsPositions) positions;
    GPU_PTR_READ(GsShading) shading;
    GPU_PTR_READ(GsMeshletVerts) meshletVertices;
    GPU_PTR_READ(GsMeshletTris) meshletTriangles;
    GPU_PTR_READ(GsRasterView) rasterView;
    float4x4 _scenePad1;
    float4x4 _scenePad2;
    GPU_PTR_READ(GsTaskMeshParams) params;
    uint groupBase;
    uint groupCount;
    uint rasterClass;
    uint taskGridX; // x dimension of indirect task dispatch (for 2D flattening)
    uint temporalPhase; // 0 normal, 1 seed, 2 remainder, 3 Main
    uint vertexOptFlags; // bit 0 = rigid-transform normalize elision (TOURMALINE_FAST_VERTEX)
    // Skinned tail (mirrors C++ TaskMeshGpuPush): the frame's deformed heap
    // + the skinned span's global base. Pushed AT DISPATCH (after the skinning
    // pass). skinValid = 1 only when the frame ran the skinning pass.
    GPU_PTR_READ(GsSkinDeformedHeap) skinDeformed;
    uint skinDeformedBase;
    uint skinValid;
};

// Workgroup-local payload. Each mesh workgroup reads its own compact slot.
struct GsTaskPayload {
    uint workSlot;
    uint surviving;
    uint clusterIds[GS_TASK_THREADS];
};

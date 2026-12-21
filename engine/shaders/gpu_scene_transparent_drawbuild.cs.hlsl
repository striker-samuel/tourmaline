// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: final pass of
// the ordering chain (select -> bin -> count -> scan -> scatter -> drawbuild).
// Reorders the resolved work rows into far-to-near order (for the raster VS's
// firstInstance lookup) and emits one VkDrawIndexedIndirectCommand per valid
// source in that order.
#include "gpu_table.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_GEO 1048576u
#define GPU_SCENE_INVALID 0xFFFFFFFFu

struct WorkRow { uint4 identity; uint4 detail; };
typedef gpu::Table<WorkRow, GPU_SCENE_MAX_ROW_SLOTS> WorkBuffer;
struct Ordered { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };
struct AliasBuffer { uint slots[GPU_SCENE_MAX_GEO]; };
struct IndexedGeometry { uint indexCount; uint firstIndex; int vertexOffset; uint flags; };
typedef gpu::Table<IndexedGeometry, GPU_SCENE_MAX_GEO> GeometryBuffer;
struct RasterIndirectCmd {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
typedef gpu::Table<RasterIndirectCmd, GPU_SCENE_MAX_ROW_SLOTS> CommandBuffer;
struct BucketTotals { uint values[128u]; };

struct Push {
    GPU_PTR_READ(Ordered) ordered;
    GPU_PTR_READ(WorkBuffer) work;
    GPU_PTR_WRITE(WorkBuffer) workOrdered;
    GPU_PTR_READ(AliasBuffer) aliases;
    GPU_PTR_READ(GeometryBuffer) indexedGeometry;
    GPU_PTR_WRITE(CommandBuffer) commands;
    GPU_PTR_READ(BucketTotals) bucketTotals;
    uint geometryCount;
    uint aliasCount;
    uint bucketCount;
};
GPU_PUSH(Push, pc);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint j = tid.x;
    if (j >= GPU_SCENE_MAX_ROW_SLOTS)
        return;
    // Grand total (valid source count) published by the scan at
    // bucketTotals[bucketCount].
    const uint validCount = pc.bucketTotals.Get().values[pc.bucketCount];
    if (j >= validCount)
        return;
    const uint source = pc.ordered.Get().values[j];
    if (source >= GPU_SCENE_MAX_ROW_SLOTS)
        return;
    const WorkRow w = pc.work.Get().rows[source];
    pc.workOrdered.Get().rows[j] = w;

    RasterIndirectCmd cmd;
    cmd.indexCount = 0u;
    cmd.instanceCount = 0u;
    cmd.firstIndex = 0u;
    cmd.vertexOffset = 0;
    cmd.firstInstance = j;
    if (w.identity.z != GPU_SCENE_INVALID && w.identity.z < pc.aliasCount &&
        w.identity.z < GPU_SCENE_MAX_GEO) {
        const uint geometry = pc.aliases.Get().slots[w.identity.z];
        if (geometry < pc.geometryCount && geometry < GPU_SCENE_MAX_GEO) {
            const IndexedGeometry indexed = pc.indexedGeometry.Get().rows[geometry];
            if (indexed.indexCount != 0u) {
                cmd.indexCount = indexed.indexCount;
                cmd.instanceCount = 1u;
                cmd.firstIndex = indexed.firstIndex;
                cmd.vertexOffset = indexed.vertexOffset;
            }
        }
    }
    pc.commands.Get().rows[j] = cmd;
}

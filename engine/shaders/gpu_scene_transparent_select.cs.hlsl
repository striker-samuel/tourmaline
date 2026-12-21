// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: resolve each
// compacted (surviving) transparent source to a raster work row (instance
// slot/generation + the selected single surface's geometry/material). Reads the
// dense source-index list produced by the compaction, so it is dispatched over
// validCount and never resolves culled sources. Picks the finest resident LOD
// (LOD 0 is finest) and requires exactly one submesh on that LOD; multi-submesh
// sources are marked invalid and remain on the legacy path.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GPU_SCENE_MAX_LODS 16u
#define GPU_SCENE_INVALID 0xFFFFFFFFu

struct Dense { uint values[GpuSceneMaxSlots]; };

// Matches the opaque gpu_scene_work_scatter work row: identity = instance slot,
// generation, registered geometry, material; detail = LOD, submesh slot,
// raster class (0 for the transparent bin), pass mask.
struct WorkRow { uint4 identity; uint4 detail; };
typedef gpu::Table<WorkRow, GpuSceneMaxSlots> WorkBuffer;

struct Push {
    GPU_PTR_READ(GpuSceneTransparentSources) sources;
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_READ(GpuSceneMeshes) meshes;
    GPU_PTR_READ(GpuSceneLods) lods;
    GPU_PTR_READ(GpuSceneSubmeshes) submeshes;
    GPU_PTR_READ(Dense) dense;
    GPU_PTR_WRITE(WorkBuffer) work;
    uint sourceCount;
    uint instanceSlots;
    uint meshSlots;
    uint lodSlots;
    uint submeshSlots;
};
GPU_PUSH(Push, pc);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint k = tid.x;
    if (k >= pc.sourceCount || k >= GpuSceneMaxSlots)
        return;
    const uint i = pc.dense.Get().values[k]; // surviving source index
    GpuSceneTransparentSource src;
    if (!gpu::TryLoad(pc.sources, pc.sourceCount, i, src))
        return;
    WorkRow wr;
    wr.identity = uint4(GPU_SCENE_INVALID, 0u, GPU_SCENE_INVALID, GPU_SCENE_INVALID);
    wr.detail = uint4(0u, 0u, 0u, 0u);
    GpuSceneInstance inst;
    const uint2 ref = uint2(src.instanceSlot, src.instanceGeneration);
    if (!gpu::TryResolve(pc.instances, pc.instanceSlots, gpu::MakeHandle<GpuSceneInstance>(ref), inst)) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    GpuSceneMesh mesh;
    if (!gpu::TryResolve(pc.meshes, pc.meshSlots, gpu::MakeHandle<GpuSceneMesh>(inst.refs.xy), mesh)) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    if (mesh.lodCount == 0u || mesh.lodCount > GPU_SCENE_MAX_LODS ||
        !gpu::ContainsRange(min(pc.lodSlots, GpuSceneMaxSlots), mesh.firstLod, mesh.lodCount)) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    // Finest resident LOD (LOD 0 = finest). Every resident level must carry a
    // single submesh, else the source is left to the legacy path.
    uint lodIndex = GPU_SCENE_INVALID;
    uint firstSubmesh = GPU_SCENE_INVALID;
    for (uint l = 0u; l < mesh.lodCount; ++l) {
        if ((mesh.residentMask & (1u << l)) == 0u)
            continue;
        const GpuSceneLodRow lod = pc.lods.Get().rows[mesh.firstLod + l];
        if (!gpu::IsLive(lod))
            continue;
        if (lod.value.submeshCount != 1u || lod.value.firstSubmesh >= min(pc.submeshSlots, GpuSceneMaxSlots)) {
            pc.work.Get().rows[i] = wr; // multi-surface or malformed -> legacy
            return;
        }
        lodIndex = l;
        firstSubmesh = lod.value.firstSubmesh;
        break;
    }
    if (lodIndex == GPU_SCENE_INVALID) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    GpuSceneSubmesh sub;
    if (!gpu::TryLoadLive(pc.submeshes, pc.submeshSlots, firstSubmesh, sub) ||
        sub.geometryId == GPU_SCENE_INVALID) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    wr.identity = uint4(src.instanceSlot, src.instanceGeneration, sub.geometryId,
                         sub.materialId);
    wr.detail = uint4(lodIndex, firstSubmesh, 0u, sub.passMask);
    pc.work.Get().rows[i] = wr;
}

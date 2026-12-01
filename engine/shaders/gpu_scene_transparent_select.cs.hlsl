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

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_LODS 16u
#define GPU_SCENE_INVALID 0xFFFFFFFFu

struct GpuSceneTransparentSource {
    uint node;
    uint meshId;
    uint materialId;
    uint instanceSlot;
    uint instanceGeneration;
    uint leafSlot; // dense Database.leaves slot (broad-phase cull)
};
struct TransparentSources { GpuSceneTransparentSource rows[GPU_SCENE_MAX_ROW_SLOTS]; };
struct Instances { GpuSceneInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS]; };
struct Meshes { GpuSceneMeshRow rows[GPU_SCENE_MAX_ROW_SLOTS]; };
struct Lods { GpuSceneLodRow rows[GPU_SCENE_MAX_ROW_SLOTS]; };
struct Submeshes { GpuSceneSubmeshRow rows[GPU_SCENE_MAX_ROW_SLOTS]; };
struct Dense { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };

// Matches the opaque gpu_scene_work_scatter work row: identity = instance slot,
// generation, registered geometry, material; detail = LOD, submesh slot,
// raster class (0 for the transparent bin), pass mask.
struct WorkRow { uint4 identity; uint4 detail; };
struct WorkBuffer { WorkRow rows[GPU_SCENE_MAX_ROW_SLOTS]; };

struct Push {
    GPU_PTR_READ(TransparentSources) sources;
    GPU_PTR_READ(Instances) instances;
    GPU_PTR_READ(Meshes) meshes;
    GPU_PTR_READ(Lods) lods;
    GPU_PTR_READ(Submeshes) submeshes;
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
    if (k >= pc.sourceCount || k >= GPU_SCENE_MAX_ROW_SLOTS)
        return;
    const uint i = pc.dense.Get().values[k]; // surviving source index
    WorkRow wr;
    wr.identity = uint4(GPU_SCENE_INVALID, 0u, GPU_SCENE_INVALID, GPU_SCENE_INVALID);
    wr.detail = uint4(0u, 0u, 0u, 0u);
    const GpuSceneTransparentSource src = pc.sources.Get().rows[i];
    if (src.instanceSlot >= pc.instanceSlots || src.instanceSlot >= GPU_SCENE_MAX_ROW_SLOTS) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    const GpuSceneInstanceRow inst = pc.instances.Get().rows[src.instanceSlot];
    if (inst.identity.y != 1u || inst.identity.x != src.instanceGeneration) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    const uint meshSlot = inst.value.refs.x;
    const uint meshGen = inst.value.refs.y;
    if (meshSlot >= pc.meshSlots || meshSlot >= GPU_SCENE_MAX_ROW_SLOTS) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    const GpuSceneMeshRow mesh = pc.meshes.Get().rows[meshSlot];
    if (mesh.identity.y != 1u || mesh.identity.x != meshGen || mesh.value.lodCount == 0u ||
        mesh.value.lodCount > GPU_SCENE_MAX_LODS || mesh.value.firstLod >= pc.lodSlots ||
        mesh.value.lodCount > pc.lodSlots - mesh.value.firstLod) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    // Finest resident LOD (LOD 0 = finest). Every resident level must carry a
    // single submesh, else the source is left to the legacy path.
    uint lodIndex = GPU_SCENE_INVALID;
    uint firstSubmesh = GPU_SCENE_INVALID;
    for (uint l = 0u; l < mesh.value.lodCount; ++l) {
        if ((mesh.value.residentMask & (1u << l)) == 0u)
            continue;
        const GpuSceneLodRow lod = pc.lods.Get().rows[mesh.value.firstLod + l];
        if (lod.identity.y != 1u)
            continue;
        if (lod.value.submeshCount != 1u || lod.value.firstSubmesh >= pc.submeshSlots) {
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
    const GpuSceneSubmeshRow sub = pc.submeshes.Get().rows[firstSubmesh];
    if (sub.identity.y != 1u || sub.value.geometryId == GPU_SCENE_INVALID) {
        pc.work.Get().rows[i] = wr;
        return;
    }
    wr.identity = uint4(src.instanceSlot, src.instanceGeneration, sub.value.geometryId,
                         sub.value.materialId);
    wr.detail = uint4(lodIndex, firstSubmesh, 0u, sub.value.passMask);
    pc.work.Get().rows[i] = wr;
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// One lane per work row. The count and block scans have reserved all
// groups for that row in source order within its unique raster class.
#include "gpu_scene_task_mesh.hlsli"
struct GsRanks { uint values[GS_MAX_WORK]; };
struct GsMeshRange { uint first; uint count; };
typedef gpu::Table<GsMeshRange, GS_MAX_GEO> GsMeshes;
struct Push {
    GPU_PTR_READ(GsWork) work;
    GPU_PTR_READ(GsTaskOffsets) taskOffsets;
    GPU_PTR_READ(GsRanks) ranks;
    GPU_PTR_READ(GsMeshes) meshes;
    GPU_PTR_WRITE(GsTaskGroups) groups;
    uint sceneCandidateCount;
    uint workCapacity;
    uint taskGroupCapacity;
    uint meshCount;
};
GPU_PUSH(Push,pc);

[numthreads(256,1,1)]
void mainCS(uint3 tid : SV_DispatchThreadID)
{
    uint i = tid.x;
    if (i >= pc.workCapacity || i >= GS_MAX_WORK || pc.sceneCandidateCount > GS_MAX_WORK) return;
    uint rank = pc.ranks.Get().values[i];
    if (rank == 0xffffffffu) return;

    GsWorkRow work = pc.work.Get().rows[i];
    uint cls = work.detail.z;
    uint meshId = work.identity.z;
    if (cls >= 4u || meshId >= pc.meshCount || meshId >= GS_MAX_GEO) return;
    GsMeshRange mesh = pc.meshes.Get().rows[meshId];
    uint base = pc.taskOffsets.Get().blocks[i / 256u][cls] + rank;
    uint n = mesh.count / GS_TASK_THREADS + uint(mesh.count % GS_TASK_THREADS != 0u);
    if (base > pc.taskGroupCapacity || n > pc.taskGroupCapacity - base ||
        base + n > GS_MAX_TASK_GROUPS) return;
    for (uint g = 0; g < n; ++g) {
        uint off = g * GS_TASK_THREADS;
        GsTaskGroup group;
        group.workSlot = i;
        group.firstCluster = mesh.first + off;
        group.clusterCount = min(GS_TASK_THREADS, mesh.count - off);
        group.rasterClass = cls;
        pc.groups.Get().rows[base + g] = group;
    }
}

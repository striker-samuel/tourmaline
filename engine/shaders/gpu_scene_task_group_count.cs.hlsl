// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Each work row reserves a stable span within its block and raster class.
// Invalid rows must still participate in the whole group's prefix scan.
#include "gpu_scene_task_ranges.hlsli"
#include "gpu_scene_task_scan.hlsli"
#include "gpu_table.hlsli"
#include "gpu_scene_geometry_limits.hlsli"
#define GS_MAX_WORK 1048576u
#define GS_TASK_SIZE 32u
struct WorkRow { uint4 identity; uint4 detail; };
typedef gpu::Table<WorkRow, GS_MAX_WORK> Work;
struct SceneOffsets { uint values[GS_MAX_WORK+1u]; };
struct Mesh { uint first; uint count; };
typedef gpu::Table<Mesh, GS_MAX_GEO> Meshes;
struct Aliases { uint slots[GS_MAX_GEO]; };
struct Indexed { uint indexCount; uint firstIndex; int vertexOffset; uint flags; };
typedef gpu::Table<Indexed, GS_MAX_GEO> Geometry;
struct Ranks { uint values[GS_MAX_WORK]; };
struct Push {
    GPU_PTR_READ(Work) work;
    GPU_PTR_READ(SceneOffsets) sceneOffsets;
    GPU_PTR_READ(Meshes) meshes;
    GPU_PTR_READ(Aliases) aliases;
    GPU_PTR_READ(Geometry) geometry;
    GPU_PTR_WRITE(Ranks) ranks;
    uint sceneCandidateCount;
    uint workCapacity;
    uint meshCount;
    uint aliasCount;
    uint geometryCount;
    uint clusterCount;
    GPU_PTR_WRITE(GsTaskOffsets) taskOffsets;
};
GPU_PUSH(Push,pc);
uint TaskCount(uint i, out uint cls)
{
    cls = 0u;
    if (i>=pc.workCapacity || i>=GS_MAX_WORK) return 0u;
    if (pc.sceneCandidateCount>GS_MAX_WORK) return 0u;
    const uint live=pc.sceneOffsets.Get().values[pc.sceneCandidateCount];
    if (live>pc.workCapacity || i>=live) return 0u;
    const WorkRow work=pc.work.Get().rows[i];
    const uint id=work.identity.z;
    if (work.identity.y==0u || work.detail.z>=4u ||
        id>=pc.meshCount || id>=pc.aliasCount ||
        id>=GS_MAX_GEO) return 0u;
    const uint geo=pc.aliases.Get().slots[id];
    if (geo>=pc.geometryCount || geo>=GS_MAX_GEO ||
        pc.geometry.Get().rows[geo].indexCount==0u) return 0u;
    const Mesh m=pc.meshes.Get().rows[id];
    if (m.count==0u || m.first>pc.clusterCount ||
        m.count>pc.clusterCount-m.first) return 0u;
    // Overflow-free ceil(count / 32) for any uint32 range.
    cls = work.detail.z;
    return m.count/GS_TASK_SIZE +
        ((m.count%GS_TASK_SIZE)!=0u ? 1u : 0u);
}

[numthreads(256,1,1)]
void mainCS(uint3 tid : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    uint cls;
    uint groups = TaskCount(tid.x, cls);
    uint4 counts = 0u;
    counts[cls] = groups;
    gpu::Prefix<uint4> scan = TaskClassScan(lane, counts);
    if (tid.x < pc.workCapacity && tid.x < GS_MAX_WORK)
        pc.ranks.Get().values[tid.x] = groups ? scan.exclusive[cls] : 0xffffffffu;
    if (lane == 0u && tid.x < GS_MAX_WORK)
        pc.taskOffsets.Get().blocks[tid.x / 256u] = scan.total;
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "gfxfilter.hlsli"
#include "terrain_patch.hlsli"

struct TerrainCullPush
{
    float4x4 vp;
    float3 eye;
    uint info;
    GPU_PTR_READ(TerrainPatches) patches;
    GPU_PTR_READ(HzbBuffer) hiz;
    GPU_PTR_WRITE(TerrainDraws) output;
    uint count;
    uint indexCount;
};
GPU_PUSH(TerrainCullPush, pc);

groupshared uint survivors;

// One indirect command per workgroup, with its own 64-entry slice of
// the remap table. No shared counter to clear and no CPU count readback.
[numthreads(64, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint3 lane : SV_GroupThreadID)
{
    if (lane.x == 0)
        survivors = 0;
    GroupMemoryBarrierWithGroupSync();
    uint i = group.x * 64u + lane.x;
    if (i < pc.count)
    {
        GfxHzbCtx ctx;
        ctx.viewProj = pc.vp;
        ctx.eye = pc.eye;
        ctx.width = pc.info & 0x3fffu;
        ctx.height = (pc.info >> 14u) & 0x3fffu;
        ctx.mips = pc.info >> 28u;
        ctx.hzb = pc.hiz;
        const float4x4 identity = float4x4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1);
        BoundProjection p = ProjectBound(pc.patches.Get().items[i].sphere, identity, ctx);
        bool visible = true;
        if (p.testable && p.onTarget)
            visible = !BoundHzbOccluded(p, ctx);
        if (visible)
        {
            uint slot;
            InterlockedAdd(survivors, 1u, slot);
            uint first = 5u * ((pc.count + 63u) / 64u);
            pc.output.Get().words[first + group.x * 64u + slot] = i;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane.x == 0)
    {
        uint offset = group.x * 5u;
        pc.output.Get().words[offset] = pc.indexCount;
        pc.output.Get().words[offset + 1] = survivors;
        pc.output.Get().words[offset + 2] = 0;
        pc.output.Get().words[offset + 3] = 0;
        pc.output.Get().words[offset + 4] = group.x * 64u;
    }
}

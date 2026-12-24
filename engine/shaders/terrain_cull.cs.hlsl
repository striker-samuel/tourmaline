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
    uint4 parents;
};
GPU_PUSH(TerrainCullPush, pc);

// Invert DrawRanges on the expanded instance stream. Parents are sorted
// by upload index and unused slots contain UINT_MAX.
uint TerrainInstance(uint i, uint4 parents)
{
    [unroll] for (uint k = 0; k < 4; ++k)
    {
        uint parent = parents[k];
        if (i < parent)
            break;
        if (i - parent < 256u)
            return TERRAIN_CELL_TAG | (parent << 8u) | (i - parent);
        i -= 255u;
    }
    return i;
}

bool TerrainOutsidePlane(float4 plane, float3 center, float3 extent)
{
    return dot(plane, float4(center, 1)) + dot(abs(plane.xyz), extent) < 0;
}

// Reconstruct the old subcell AABB including the negative-side apron
// for collapsed odd edge vertices. Vulkan clip depth is [0,w].
bool TerrainCellBound(TerrainPatch leaf, uint id, out float4 sphere)
{
    float spacing = leaf.region.z / 16.0f;
    float apron = (leaf.grid & 0xf0000u) ? spacing : 0.0f;
    float2 cell = float2(id & 15u, (id >> 4u) & 15u);
    float2 xz = leaf.region.xy + (cell + 0.5f) * spacing - 0.5f * apron;
    float3 center = float3(xz.x, leaf.sphere.y, xz.y);
    float halfWidth = 0.5f * (spacing + apron);
    float3 extent = float3(halfWidth, leaf.sphere.w, halfWidth);
    sphere = float4(center, length(extent));
    return !(TerrainOutsidePlane(pc.vp[3] + pc.vp[0], center, extent) ||
             TerrainOutsidePlane(pc.vp[3] - pc.vp[0], center, extent) ||
             TerrainOutsidePlane(pc.vp[3] + pc.vp[1], center, extent) ||
             TerrainOutsidePlane(pc.vp[3] - pc.vp[1], center, extent) ||
             TerrainOutsidePlane(pc.vp[3] - pc.vp[2], center, extent) ||
             TerrainOutsidePlane(pc.vp[2], center, extent));
}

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
        uint id = TerrainInstance(i, pc.parents);
        TerrainPatch leaf = pc.patches.Get().items[TerrainParentIndex(id)];
        float4 sphere = leaf.sphere;
        bool visible = true;
        [branch] if (id & TERRAIN_CELL_TAG)
            visible = TerrainCellBound(leaf, id, sphere);
        if (visible)
        {
            BoundProjection p = ProjectBound(sphere, identity, ctx);
            if (p.testable && p.onTarget)
                visible = !BoundHzbOccluded(p, ctx);
        }
        if (visible)
        {
            uint slot;
            InterlockedAdd(survivors, 1u, slot);
            uint first = 5u * ((pc.count + 63u) / 64u);
            pc.output.Get().words[first + group.x * 64u + slot] = id;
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

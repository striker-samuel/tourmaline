// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_SCATTER_MESH
#include "terrain_grass.vert.hlsl"
#include "gpu_simd.hlsli"

groupshared GrassPayload work;

[numthreads(32, 1, 1)]
void mainAS(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex)
{
    // One lane per candidate. Keep the original site ordinal for all random
    // decisions, including the partially populated final workgroup.
    uint id = gid.x * 32u + lane;
    GrassSite site = (GrassSite)0;
    bool keep = false;
    [branch] if (id < pcT.siteCount)
        keep = GrassRoot(id, vk::RawBufferLoad<SurfaceLayer>(pcT.surfaceAddress), site);
    uint mask = gpu::GroupBallot32<32>(lane, keep);
    gpu::SpanSum<uint> span = gpu::MaskSelect32(mask, lane);
    if (!lane)
        work.count = span.total;
    if (keep)
        work.sites[span.prefix] = site;
    GroupMemoryBarrierWithGroupSync();
    uint n = span.total * pcT.vertexCount;
    DispatchMesh((n + GrassGroupVertices - 1u) / GrassGroupVertices, 1, 1, work);
}

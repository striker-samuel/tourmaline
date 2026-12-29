// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define PLACEMENT_MESH
#include "placement_instanced.vert.hlsl"

[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void mainMS(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex,
            in payload PlacementTaskPayload parent,
            out vertices VSOut vertices[64],
            out indices uint3 triangles[128])
{
    PlacementMeshTable table = GPU_PTR_READ(PlacementMeshTable)(pcPV.geometry).Get();
    // GPU Scene ClusterConstants. The shared unique-vertex window already
    // contains global heap ids. Never apply the surface base a second time.
    uint64_t cluster = table.clusters + 80ull * parent.clusters[gid.x];
    uint4 header = vk::RawBufferLoad<uint4>(cluster);
    uint triangleBase = vk::RawBufferLoad<uint>(cluster + 64u);
    SetMeshOutputCounts(header.w, header.y);
    for (uint i = lane; i < header.w; i += 32u) {
        uint v = vk::RawBufferLoad<uint>(table.vertices + 4ull * (header.z + i));
        uint4 packed = vk::RawBufferLoad<uint4>(table.shading + 16ull * v);
        uint color = packed.x;
        VSIn input;
        input.position = vk::RawBufferLoad<float3>(table.positions + 12ull * v);
        input.color = float4(color & 255u, (color >> 8u) & 255u,
                             (color >> 16u) & 255u, color >> 24u) * (1.f / 255.f);
        input.uv = f16tof32(uint2(packed.y & 65535u, packed.y >> 16u));
        input.normalPacked = packed.z;
        input.tangentPacked = packed.w;
        input.instanceID = 0;
        // Meshlet order is unrelated to the index prefix. ReadRanges
        // validates that every triangle is homogeneous before enabling it.
        bool litter = CrownLitter(input.color.b, input.color.a);
        bool snow = input.color.a == 0.f && CrownSnowSolid(input.color.a, input.uv.x);
        uint part = litter ? 3u : snow ? (input.color.b >= .5f ? 1u : 2u) : 0u;
        VSOut outV = (VSOut)0;
        outV.pos = float4(0, 0, -1, 1);
        if (part <= parent.tier)
            outV = PlacementVertex(input, parent.inst, parent.slot);
        vertices[i] = outV;
    }
    for (uint t = lane; t < header.y; t += 32u) {
        uint ids = vk::RawBufferLoad<uint>(table.triangles + 4ull * (triangleBase + t));
        triangles[t] = uint3(ids & 255u, (ids >> 8u) & 255u, (ids >> 16u) & 255u);
    }
}

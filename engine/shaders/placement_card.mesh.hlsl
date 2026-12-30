// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define PLACEMENT_MESH
#define PLACEMENT_CARD_MESH
#include "placement_instanced.vert.hlsl"

[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void mainMS(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex,
            in payload PlacementCardPayload parent,
            out vertices VSOut vertices[64],
            out indices uint3 triangles[128])
{
    PlacementMeshTable table = GPU_PTR_READ(PlacementMeshTable)(pcPV.geometry).Get();
    uint64_t cluster = table.clusters + 80ull * parent.cluster;
    uint4 header = vk::RawBufferLoad<uint4>(cluster);
    uint triangleBase = vk::RawBufferLoad<uint>(cluster + 64u);
    uint first = gid.x * parent.width;
    uint n = min(parent.width, parent.count - first);
    uint debugColor = PlacementMeshletColor(parent.cluster, cluster);
    SetMeshOutputCounts(header.w * n, header.y * n);
    for (uint i = lane; i < header.w * n; i += 32u) {
        uint tree = first + i / header.w;
        VSIn input = PlacementMeshVertex(table, header.z + i % header.w);
        VSOut outV = PlacementVertex(input, parent.instances[tree], parent.slots[tree]);
        outV.lmChunk = debugColor;
        vertices[i] = outV;
    }
    for (uint t = lane; t < header.y * n; t += 32u) {
        uint ids = vk::RawBufferLoad<uint>(table.triangles + 4ull * (triangleBase + t % header.y));
        triangles[t] = uint3(ids & 255u, (ids >> 8u) & 255u, (ids >> 16u) & 255u)
                     + (t / header.y) * header.w;
    }
}

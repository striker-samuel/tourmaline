// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_SCATTER_MESH
#include "terrain_grass.vert.hlsl"

[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void mainMS(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex,
            in payload GrassPayload work,
            out vertices VSOut vertices[GrassGroupVertices],
            out indices uint3 triangles[GrassGroupVertices / 3u])
{
    uint base = gid.x * GrassGroupVertices;
    uint n = min(GrassGroupVertices, work.count * pcT.vertexCount - base);
    SetMeshOutputCounts(n, n / 3u);
    SurfaceLayer layer = vk::RawBufferLoad<SurfaceLayer>(pcT.surfaceAddress);
    for (uint i = lane; i < n; i += 32u) {
        uint index = base + i;
        vertices[i] = GrassVertex(index % pcT.vertexCount, layer, work.sites[index / pcT.vertexCount]);
    }
    if (lane < n / 3u)
        triangles[lane] = lane * 3u + uint3(0, 1, 2);
}

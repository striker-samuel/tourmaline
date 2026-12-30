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
        VSOut v = GrassVertex(index % pcT.vertexCount, layer, work.sites[index / pcT.vertexCount]);
        // Each dispatch compacts up to 32 sites. Keep fade in x, use the
        // spare y for one nonzero tag shared by all vertices in this group.
        v.crownArea.y = float(1u + ((work.sites[0].seed + gid.x) & 65535u));
        vertices[i] = v;
    }
    if (lane < n / 3u)
        triangles[lane] = lane * 3u + uint3(0, 1, 2);
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "surface_vertex.hlsli"

// Each group owns at most 8x8 cells. The extra row/column connects the
// outermost sample centres to the fixed rim. Keep partial groups dense.
groupshared uint fineMask;
uint FineNeighbours(int2 delta) {
    // Include a one-block halo so that the normal stencil and border
    // positions of every coarse tile are completely flat.
    uint bits = all(abs(delta) <= 1) ? 1u : 0u;
    if (all(abs(delta + int2(1,0)) <= 1)) bits |= 2u;  // left
    if (all(abs(delta - int2(0,1)) <= 1)) bits |= 4u;  // bottom
    if (all(abs(delta - int2(1,0)) <= 1)) bits |= 8u;  // right
    if (all(abs(delta + int2(0,1)) <= 1)) bits |= 16u; // top
    return bits;
}

[outputtopology("triangle")]
[numthreads(32,1,1)]
void mainMS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex,
            out vertices VSOut verticesOut[81], out indices uint3 indicesOut[128]) {
    uint n = surface.side;
    uint2 base = group.xy * 8u;
    uint2 size = min(8u, n + 1u - base);
    uint stride = (n + 7u) / 8u;
    if (lane == 0) fineMask = 0;
    GroupMemoryBarrierWithGroupSync();
    if (lane < 25u) {
        int2 delta = int2(lane % 5u, lane / 5u) - 2;
        int2 block = int2(group.xy) + delta;
        if (all(block >= 0) && all(block < int(stride))) {
            uint at = n*n + uint(block.y)*stride + uint(block.x);
            if (surface.depths.Get().metres[at] > 0)
                InterlockedOr(fineMask, FineNeighbours(delta));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    // Fine regions only grow within an epoch. After reset motion is
    // invalidated, so all passes can use the current grid's topology.
    bool fine = (fineMask & 1u) || any(size != 8u);
    uint edges = fineMask >> 1;
    if (((n+1u) & 7u) != 0u) {
        if (base.y + 8u == (n / 8u) * 8u) edges |= 2u;
        if (base.x + 8u == (n / 8u) * 8u) edges |= 4u;
    }
    // A flat tile next to a dense one gets a centre fan. Only split
    // shared edges that the neighbour splits. No skirts or T-junctions.
    uint perimeter = 4u + 7u * countbits(edges);
    uint nv = fine ? (size.x+1u)*(size.y+1u) : (edges ? perimeter+1u : 4u);
    uint nt = fine ? 2u*size.x*size.y : (edges ? perimeter : 2u);
    SetMeshOutputCounts(nv, nt);
    for (uint v = lane; v < nv; v += 32u) {
        uint2 offset;
        if (fine) {
            offset = uint2(v % (size.x+1u), v / (size.x+1u));
        } else if (!edges) {
            offset = uint2(v & 1u, v >> 1u) * 8u;
        } else if (v == perimeter) {
            offset = uint2(4,4);
        } else {
            uint l = (edges & 1u) ? 8u : 1u;
            uint b = l + ((edges & 2u) ? 8u : 1u);
            uint r = b + ((edges & 4u) ? 8u : 1u);
            if (v < l) offset = uint2(0,v);
            else if (v < b) offset = uint2(v-l,8);
            else if (v < r) offset = uint2(8,8-(v-b));
            else offset = uint2(8-(v-r),0);
        }
        verticesOut[v] = SurfaceVertex(base + offset);
    }
    for (uint t = lane; t < nt; t += 32u) {
        uint3 tri;
        if (!fine && edges) {
            tri = uint3(perimeter,t,t+1u == perimeter ? 0u : t+1u);
        } else {
            uint width = fine ? size.x : 1u;
            uint a = (t >> 1u) + (t >> 1u) / width;
            tri = (t & 1u) ? uint3(a+1u,a+width+1u,a+width+2u) : uint3(a,a+width+1u,a+1u);
        }
        indicesOut[t] = tri;
    }
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "gpu_platform.hlsli"

// One writer per texel. R32F in row-major storage allows a vertex fetch by
// address without a sampled/storage descriptor or a filtering requirement.
struct Depths { float metres[1024 * 1024 + 128 * 128]; };
struct StampMap { float4 axes; uint first, width, height, pad; };
struct Contacts { float4 stamps[64]; StampMap maps[64]; };
struct Palette { uint words[1024 * 1024]; };
struct Positions { float xyz[3 * 1026 * 1026]; };
struct Push {
    GPU_PTR_READ(Depths) history;
    GPU_PTR(Depths) destination;
    GPU_PTR_READ(Contacts) contacts;
    uint side;
    uint count;
    float spacing;
    uint clear;
    GPU_PTR(Positions) positions;
    uint baseVertex;
    uint mapped;
    GPU_PTR_READ(Palette) atlas;
};
GPU_PUSH(Push, pc);
float ReadPressure(uint i) {
    uint packed = pc.atlas.Get().words[i >> 2u];
    return float((packed >> ((i & 3u) * 8u)) & 255u) * (1.f / 255.f);
}
float StampPressure(StampMap stamp, float2 delta) {
    float2 uv = float2(dot(delta, stamp.axes.xy), dot(delta, stamp.axes.zw)) + 0.5f;
    if (any(uv < 0.f) || any(uv > 1.f)) return 0.f;
    uint2 end = uint2(stamp.width, stamp.height) - 1u;
    float2 xy = uv * float2(end);
    uint2 a = uint2(xy), b = min(a + 1u, end);
    float2 t = frac(xy);
    uint top = stamp.first + a.y * stamp.width, bottom = stamp.first + b.y * stamp.width;
    return lerp(lerp(ReadPressure(top+a.x), ReadPressure(top+b.x), t.x),
                lerp(ReadPressure(bottom+a.x), ReadPressure(bottom+b.x), t.x), t.y);
}
// One occupancy word per group follows the depth grid. Empty tiles stay
// coarse until the first nonzero displacement. A reset rebuilds both.
groupshared uint occupied;
[numthreads(8,8,1)]
void mainCS(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
    if (lane == 0) occupied = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < pc.side)) {
        uint index = id.y * pc.side + id.x;
        float2 p = (float2(id.xy) + 0.5f) * pc.spacing;
        float d = 0.0f;
        [branch] if (!pc.clear) d = pc.history.Get().metres[index];
        for (uint i = 0; i < pc.count; ++i) {
            float4 stamp = pc.contacts.Get().stamps[i];
            float2 delta = p - stamp.xy;
            float weight = saturate(1.0f - dot(delta, delta) / (stamp.z * stamp.z));
            [branch] if (pc.mapped && all(abs(delta) <= stamp.z)) {
                StampMap map = pc.contacts.Get().maps[i];
                if (map.width) weight = StampPressure(map, delta);
            }
            // Loose material rises above the plane until a positive cut
            // reaches it. Zero pressure leaves both kinds of relief intact.
            float contact = stamp.w * weight;
            d = (d > 0 || contact > 0) ? max(d, contact) : min(d, contact);
        }
        pc.destination.Get().metres[index] = d;
        // The RT mesh shares the raster triangulation. Only interior Y moves.
        if (pc.baseVertex != 0xffffffffu) {
            uint vertex = (id.y + 1u) * (pc.side + 2u) + id.x + 1u;
            pc.positions.Get().xyz[3u * vertex + 1u] = -d;
        }
        if (d != 0) InterlockedOr(occupied, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        uint offset = pc.side * pc.side + group.y * ((pc.side + 7u) / 8u) + group.x;
        pc.destination.Get().metres[offset] = float(occupied);
    }
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "gpu_platform.hlsli"

// One writer per texel. R32F in row-major storage allows a vertex fetch by
// address without a sampled/storage descriptor or a filtering requirement.
struct Depths { float metres[1024 * 1024]; };
struct Contacts { float4 stamps[64]; };
struct Push {
    GPU_PTR_READ(Depths) history;
    GPU_PTR(Depths) destination;
    GPU_PTR_READ(Contacts) contacts;
    uint side;
    uint count;
    float spacing;
    uint clear;
};
GPU_PUSH(Push, pc);
[numthreads(8,8,1)]
void mainCS(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= pc.side)) return;
    uint index = id.y * pc.side + id.x;
    float2 p = (float2(id.xy) + 0.5f) * pc.spacing;
    float d = 0.0f;
    [branch] if (!pc.clear) d = pc.history.Get().metres[index];
    for (uint i = 0; i < pc.count; ++i) {
        float4 stamp = pc.contacts.Get().stamps[i];
        float2 delta = p - stamp.xy;
        d = max(d, stamp.w * saturate(1.0f - dot(delta, delta) / (stamp.z * stamp.z)));
    }
    pc.destination.Get().metres[index] = d;
}

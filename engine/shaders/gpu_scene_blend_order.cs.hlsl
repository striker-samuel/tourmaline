// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stable back-to-front sort of single-surface StandardLit blends.
// One pipeline for cull/compact and all eight 4-bit LSD radix digits.
// Dispatches have compute dependencies between histogram, scan and scatter.
#include "gpu_platform.hlsli"
#include "double_float.hlsli"

#define MAX_BLEND 1048576u
#define BLOCK 256u
#define COMPACT 32u
struct Source {
    float4 sphere;
    DoubleFloat3 center;
    uint4 geometry; // indexCount, firstIndex, baseVertex bits, LOD override or ~0
    uint4 identity; // slot, generation, fragment culling class, unused
};
struct LodOverride { float4 sphere; uint4 geometry; };
struct Work { uint4 identity; uint4 detail; };
struct Draw { uint indexCount; uint instanceCount; uint firstIndex; int baseVertex; uint firstInstance; };
struct Sources { Source rows[MAX_BLEND]; };
struct Overrides { LodOverride rows[MAX_BLEND]; };
struct Keys { uint2 pairs[MAX_BLEND]; };
struct Ranks { uint values[MAX_BLEND]; };
struct Histogram { uint bins[16u * (MAX_BLEND / BLOCK)]; };
struct Commands { Draw rows[MAX_BLEND + 1u]; };
struct WorkBuffer { Work rows[MAX_BLEND]; };

// Mirrors BlendOrderPush. The count occupies the first word of the spare
// command after the maximum possible output, never a drawable slot.
struct Push {
    GPU_PTR_READ(Sources) sources;
    GPU_PTR_READ(Overrides) lods;
    GPU_PTR_READ(Keys) inputKeys;
    GPU_PTR(Keys) outputKeys;
    GPU_PTR(Ranks) ranks;
    GPU_PTR(Histogram) hist;
    GPU_PTR(Commands) commands;
    GPU_PTR(WorkBuffer) work;
    uint count;
    uint shift;
    uint phase;
    uint pad;
    DoubleFloat3 eye;
    float4 planes[6];
};
GPU_PUSH(Push, pc);
groupshared uint sharedWords[BLOCK];

bool visible(float4 sphere, float3 translation) {
    sphere.xyz += translation;
    [unroll] for (uint p=0; p<6; ++p) {
        const float4 plane = pc.planes[p];
        precise float d = plane.x*sphere.x + plane.y*sphere.y + plane.z*sphere.z + plane.w;
        if (d < -sphere.w) return false;
    }
    return true;
}

[numthreads(BLOCK,1,1)]
void mainCS(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
    const bool compact = pc.shift == COMPACT;
    const uint n = compact ? pc.count : min(pc.count, pc.commands.Get().rows[pc.count].indexCount);
    const uint blocks = (n + BLOCK - 1u) / BLOCK;
    const uint digits = compact ? 2u : 16u;
    if (pc.phase == 1u) {
        // One block scans the digit-major histogram. Each lane owns a
        // contiguous interval so the offsets preserve source block order.
        const uint total = blocks * digits;
        const uint span = (total + BLOCK - 1u) / BLOCK;
        const uint start = lane * span;
        const uint end = min(start + span, total);
        uint sum = 0u;
        for (uint j=start; j<end; ++j) sum += pc.hist.Get().bins[j];
        sharedWords[lane] = sum;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint step=1u; step<BLOCK; step*=2u) {
            uint add = lane >= step ? sharedWords[lane-step] : 0u;
            GroupMemoryBarrierWithGroupSync();
            sharedWords[lane] += add;
            GroupMemoryBarrierWithGroupSync();
        }
        uint offset = sharedWords[lane] - sum;
        for (uint k=start; k<end; ++k) {
            uint count = pc.hist.Get().bins[k];
            pc.hist.Get().bins[k] = offset;
            if (compact && k == blocks)
                pc.commands.Get().rows[pc.count].indexCount = offset;
            offset += count;
        }
        return;
    }
    if (group.x >= blocks) return;
    const uint i = id.x;
    const bool active = i < n;
    uint2 pair = uint2(0u,0u);
    if (active && compact && pc.phase == 0u) {
        Source src = pc.sources.Get().rows[i];
        const float3 d = DoubleFloatRelative(src.center, pc.eye);
        bool keep = visible(src.sphere, d);
        if (!keep && src.geometry.w != 0xffffffffu)
            keep = visible(pc.lods.Get().rows[src.geometry.w].sphere, d);
        precise float dist2 = d.x*d.x + d.y*d.y + d.z*d.z;
        // Distance is nonnegative. Inverted float bits sort far to near.
        pair = uint2(~asuint(dist2), i | (keep ? 0u : 0x80000000u));
        pc.outputKeys.Get().pairs[i] = pair;
    } else if (active) {
        pair = pc.inputKeys.Get().pairs[i];
    }
    const uint digit = compact ? pair.y >> 31u : (pair.x >> (pc.shift & 31u)) & 15u;
    if (pc.phase == 0u) {
        // Bitsets are indexed by local thread, independent of subgroup size
        // and scheduling. Counting earlier bits gives a stable local rank.
        if (lane < digits*8u) sharedWords[lane] = 0u;
        GroupMemoryBarrierWithGroupSync();
        const uint word = lane >> 5u;
        const uint bit = 1u << (lane & 31u);
        if (active) InterlockedOr(sharedWords[digit*8u+word], bit);
        GroupMemoryBarrierWithGroupSync();
        if (lane < digits) {
            uint count = 0;
            [unroll] for (uint j=0u; j<8u; ++j)
                count += countbits(sharedWords[8u*lane+j]);
            pc.hist.Get().bins[lane*blocks+group.x] = count;
        }
        if (active) {
            uint rank = countbits(sharedWords[8u*digit+word] & (bit-1u));
            [unroll] for (uint k=0u; k<7u; ++k)
                if (k < word) rank += countbits(sharedWords[8u*digit+k]);
            pc.ranks.Get().values[i] = rank;
        }
        return;
    }
    if (!active || (compact && digit != 0u)) return;
    const uint dest = pc.hist.Get().bins[digit*blocks+group.x] + pc.ranks.Get().values[i];
    if (dest >= n) return;
    if (pc.shift != 28u) {
        pc.outputKeys.Get().pairs[dest] = pair;
        return;
    }
    const Source src = pc.sources.Get().rows[pair.y];
    uint4 geom = src.geometry;
    if (geom.w != 0xffffffffu) geom = pc.lods.Get().rows[geom.w].geometry;
    Work w;
    w.identity = uint4(src.identity.xy,0u,0u);
    w.detail = uint4(0u,0u,src.identity.z,0u);
    pc.work.Get().rows[dest] = w;
    Draw cmd;
    cmd.indexCount = geom.x;
    cmd.instanceCount = 1u;
    cmd.firstIndex = geom.y;
    cmd.baseVertex = asint(geom.z);
    cmd.firstInstance = dest;
    pc.commands.Get().rows[dest] = cmd;
}

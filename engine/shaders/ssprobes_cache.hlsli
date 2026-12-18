// SPDX-License-Identifier: MIT
#pragma once
#include "ssprobes_trace.hlsli"
#include "ssprobes_common.hlsli"

// A bounded, eight-way associative cache. Only surfaces requested by depth
// acquire storage. The full signed cell, scale and oriented face identify a
// surface; a hash match is never enough to reuse lighting.
static const uint SS_WAYS = 8;
static const uint SS_RES = 4;
static const uint SS_BINS = SS_RES * SS_RES;
struct SsEntry {
    int4 key;
    float3 anchor;
    uint normal;
    uint seen;
    uint traced;
    uint updates;
    uint reserved;
    float4 irradiance[SS_BINS];
    float2 moments[SS_BINS];
};
struct SsRequest {
    float3 pos;
    uint normal;
    uint slot; // low bits = way index in the directory, high bit = matched resident
    float3 fallback;
};
struct SsDirectory { SsEntry entries[1]; };
struct SsRequests { SsRequest tiles[1]; };
struct SsClaims { uint owner[1]; };

struct SsProbesPush {
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    GPU_PTR_READ(RayMaterialBuffer) rayMaterials;
    GPU_PTR_READ(GpuPositions) positions;
    GPU_PTR_READ(GpuIndices) indices;
    GPU_PTR(SsDirectory) cache;
    GPU_PTR(SsRequests) requests;
    GPU_PTR(SsClaims) claims;
    uint depthTextureIndex;
    uint prevImageIndex;
    uint outImageIndex;
    uint prevWorldPosIndex;
    uint outWorldPosIndex;
    uint outWidth;
    uint outHeight;
    float invDepthW;
    float invDepthH;
    uint bounces;
    uint updateIndex;
    uint updateDivisor;
    float indirectScale;
    float sunScale;
    uint phase;
    uint slotMask;
    uint resetHistory;
    uint pad;
};
GPU_PUSH(SsProbesPush, sp);

// Cell sizes stay fixed in world space. Keep the fine level throughout
// an interior, then double the spacing each time viewing distance doubles.
int4 SsKey(float3 p, float3 n, float3 camera) {
    const int level = clamp(int(floor(log2(max(length(p - camera) / 32.0f, 1.0f)))), 0, 15);
    const float spacing = float(1u << level) * 0.25f;
    const float3 a = abs(n);
    const int axis = a.x >= a.y && a.x >= a.z ? 0 : (a.y >= a.z ? 1 : 2);
    // Centre a cell on the origin. A floor at y = 0 must not change
    // cell because of a sub-millimetre depth reconstruction error.
    return int4(int3(floor(p / spacing + 0.5f)), level * 8 + axis * 2 + int(n[axis] < 0.0f));
}
float SsSpacing(int4 key) { return 0.25f * float(1u << (key.w >> 3)); }
uint SsHash(int4 key) {
    const uint4 v = asuint(key);
    return DdgiMix(v.x ^ DdgiMix(v.y ^ DdgiMix(v.z ^ DdgiMix(v.w))));
}
uint SsBucket(int4 key) { return SsHash(key) & sp.slotMask & ~(SS_WAYS - 1u); }

bool SsCompatible(float3 p, float3 n, float3 anchor, uint code, float spacing) {
    const float3 an = SsUnpackNormal(float(code));
    return dot(n, an) > 0.87f && abs(dot(p - anchor, an)) < 0.12f * spacing;
}

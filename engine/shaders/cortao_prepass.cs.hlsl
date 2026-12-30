// SPDX-License-Identifier: MIT
// CORTAO prepass (Carbon Engine, MIT): depth + normal -> packed mipmapped
// buffer. SM 6.7 workaround: the packed data lives in R32_FLOAT (float bits
// of the packed uint), so it samples through the engine's float bindless set.

#define CORTAO_PACKED_NORMAL_BITS 10
#define CONTACT_SHADOW_PASS // standalone compute push (no scene pc)
#include "CORTAOPrepass.h"
#include "common.hlsli"
#include "ao.hlsli"

[[vk::binding(2, 0)]]
RWTexture2D<float> cortaoStorage[];

struct CortaoPrepassPush {
    uint depthTextureIndex;   // full-res reversed-Z D32 (bindless sampled)
    uint normalTextureIndex;  // full-res G-buffer oct normal (bindless sampled)
    uint packedResolution;    // width | height<<16
    uint randomSeed;
    float depthScale;
    float depthOffset;
    uint mipCount;
    uint pad;
    uint4 packedMipIndices[2]; // one independent storage slot per mip
    GPU_PTR_READ(FrameUniforms) frame;
};
GPU_PUSH(CortaoPrepassPush, sp);

float CortaoLoadDepth(int2 px) {
    return textures[NonUniformResourceIndex(sp.depthTextureIndex)].Load(int3(px, 0)).r;
}

float3 CortaoLoadNormal(int2 px) {
    const float2 oct =
        textures[NonUniformResourceIndex(sp.normalTextureIndex)].Load(int3(px, 0)).xy;
    const float3 worldN = AoOctDecode(oct);
    return mul((float3x3)sp.frame.Get().view, worldN);
}

void CortaoWritePackedData(int2 px, int mip, uint data) {
    // CORTAOPrepass unrolls the mip loop, so each store has a fixed push offset.
    const uint slot = sp.packedMipIndices[uint(mip) >> 2u][uint(mip) & 3u];
    cortaoStorage[NonUniformResourceIndex(slot)][px] = asfloat(data);
}

[numthreads(8, 8, 1)]
void mainCS(uint2 px : SV_DispatchThreadID) {
    CORTAOPrepassParameters params;
    params.packedResolution = sp.packedResolution;
    params.depthScale = sp.depthScale;
    params.depthOffset = sp.depthOffset;
    params.randomSeed = sp.randomSeed;
    params.mipCount = sp.mipCount;
    CortaoPrepass(px, params);
}

// SPDX-License-Identifier: MIT
#define CONTACT_SHADOW_PASS
#include "common.hlsli"
#include "ssprobes_common.hlsli"

[[vk::binding(2, 0)]]
RWTexture2D<float4> ssProbesBlurStorage[];

struct SsProbesBlurPush {
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    uint srcImageIndex;
    uint outImageIndex;
    uint outWidth;
    uint outHeight;
    uint worldPosIndex;
    uint pad;
};
GPU_PUSH(SsProbesBlurPush, sp);

// Filter in the tangent plane. Normal and world-space distance reject
// corners and silhouettes, including distant surfaces at similar NDC Z.
[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= sp.outWidth || tid.y >= sp.outHeight)
        return;

    Texture2D src = textures[NonUniformResourceIndex(sp.srcImageIndex)];
    Texture2D positions = textures[NonUniformResourceIndex(sp.worldPosIndex)];
    const float4 centre = src.Load(int3(tid.xy, 0));
    if (centre.a == 0.0f) {
        ssProbesBlurStorage[sp.outImageIndex][tid.xy] = 0.0f;
        return;
    }
    const FrameUniforms frame = sp.frameUniforms.Get();
    const float3 p = positions.Load(int3(tid.xy, 0)).xyz;
    const float3 n = SsUnpackNormal(centre.a);
    const float clipW = mul(frame.viewProj, float4(p, 1.0f)).w;
    const float step = SsFootprint(clipW, frame.proj[1][1], float(sp.outHeight));
    float3 sum = centre.rgb;
    float total = 1.0f;
    [loop] for (int dy = -2; dy <= 2; ++dy) {
        [loop] for (int dx = -2; dx <= 2; ++dx) {
            const int2 t = int2(tid.xy) + int2(dx, dy);
            if ((dx == 0 && dy == 0) || any(t < 0) || any(t >= int2(sp.outWidth, sp.outHeight)))
                continue;
            const float4 tap = src.Load(int3(t, 0));
            if (tap.a == 0.0f)
                continue;
            const float3 delta = positions.Load(int3(t, 0)).xyz - p;
            const float facing = saturate((dot(n, SsUnpackNormal(tap.a)) - 0.65f) / 0.35f);
            const float plane = dot(delta, n) / (0.008f + step * 0.20f);
            const float w = facing * exp2(-0.25f * float(dx * dx + dy * dy)
                - 0.05f * dot(delta, delta) / (step * step) - plane * plane);
            sum += tap.rgb * w;
            total += w;
        }
    }
    ssProbesBlurStorage[sp.outImageIndex][tid.xy] = float4(sum / total, centre.a);
}

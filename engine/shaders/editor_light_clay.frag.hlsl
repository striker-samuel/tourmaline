// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "common.hlsli"

// The helper writes straight to the editor target, independent of the
// live viewport's exposure, shadows, fog and postprocessing.
struct Input {
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 world : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(7)]] nointerpolation uint material : TEXCOORD5;
};
float4 mainPS(Input v) : SV_Target0 {
    FrameUniforms frame = pc.frameUniforms.Get();
    if (v.material != 0xffffffffu) {
        MaterialValues mat = pc.bMats.Get().mats[v.material];
        if (mat.params2.w == 1 && mat.layerMaterials.w <= 1) {
            float alpha = v.color.a * mat.diffuse.a;
            if (mat.tex.x >= 0)
                alpha *= textures[NonUniformResourceIndex(mat.tex.x)].Sample(samplers[0],v.uv).a;
            clip(alpha - mat.params.x);
        }
    }
    float3 n = normalize(mul((float3x3)frame.view,v.normal));
    float3 eye = normalize(mul((float3x3)frame.view,frame.cameraPos.xyz-v.world));
    if (dot(n,eye) < 0) n = -n;
    float key = saturate(dot(n, float3(-0.43,0.64,0.63)));
    float rim = 1 - saturate(dot(n,eye));
    float shade = 0.13 + 0.64 * key + 0.12 * n.y + 0.19 * rim * rim;
    return float4(float3(0.94,0.79,0.66)*shade,1);
}

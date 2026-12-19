// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#define GFXFILTERED_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"

struct SurfaceDepths { float metres[1024 * 1024]; };
struct SurfacePush {
    float4x4 rotation;
    GPU_PTR_READ(FrameUniforms) uniforms;
    uint64_t unusedLights, unusedMaterials, unusedCascades;
    uint material;
    uint3 unusedArgs;
    float4 pad[4];
    GPU_PTR_READ(RenderViewBuffer) views;
    uint mainView, view;
    // 192..239, the per-draw vertex tail of the scene push.
    GPU_PTR_READ(SurfaceDepths) depths;
    GPU_PTR_READ(SurfaceDepths) previous;
    float4 originSpacing;
    uint side;
    uint projection; // 0 main, 1 shadow, 2 planar reflection
    uint velocity; // 0 = no motion output, 1 = continuous
    uint reserved;
};
GPU_PUSH(SurfacePush, surface);
struct VSOut {
    float4 pos : SV_Position;
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(4)]] float4 tangent : TANGENT;
    [[vk::location(5)]] float2 lightmapUv : TEXCOORD3;
    [[vk::location(6)]] nointerpolation uint lmChunk : TEXCOORD4;
    [[vk::location(7)]] nointerpolation uint meshMaterial : TEXCOORD5;
    [[vk::location(8)]] nointerpolation uint ditherCloseup : TEXCOORD7;
    [[vk::location(9)]] nointerpolation uint userData : TEXCOORD8;
    [[vk::location(10)]] nointerpolation uint lightLayerMask : TEXCOORD9;
    [[vk::location(11)]] float3 cameraRelativePos : TEXCOORD10;
    [[vk::location(12)]] float4 prevClip : TEXCOORD11;
};

VSOut mainVS(uint vertex : SV_VertexID) {
    VSOut o = (VSOut)0;
    uint n = surface.side;
    uint2 v = uint2(vertex % (n+2u), vertex / (n+2u));
    bool border = any(v == 0u) || any(v > n);
    uint2 t = clamp(v, 1u, n) - 1u;
    uint i = t.y * n + t.x;
    float d = border ? 0.0f : surface.depths.Get().metres[i];
    float spacing = surface.originSpacing.w;
    // One vertex per texel centre, surrounded by an undeformed rim. All
    // passes rasterize the very same triangulation, including silhouettes.
    float2 local = clamp(float2(v) - 0.5f, 0.0f, float(n));
    float3x3 basis = (float3x3)surface.rotation;
    float3 pos = surface.originSpacing.xyz + mul(basis,float3(local.x * spacing, -d, local.y * spacing));
    if (surface.projection == 1u) {
        o.pos = mul(surface.views.Get().views[surface.view].m_viewProjectionMatrix, float4(pos, 1));
        o.pos.z = max(o.pos.z, 0.0f);
        return o;
    }
    if (surface.projection == 2u)
        o.pos = mul(surface.views.Get().views[surface.view].m_viewProjectionMatrix, float4(pos, 1));
    else
        o.pos = mul(surface.uniforms.Get().viewProj, float4(pos, 1));
    if (surface.velocity != 0u) {
        float prior = border ? 0.0f : surface.previous.Get().metres[i];
        pos = surface.originSpacing.xyz + mul(basis,float3(local.x * spacing, -prior, local.y * spacing));
        o.prevClip = mul(surface.uniforms.Get().prevViewProj, float4(pos, 1));
        return o;
    }
    float2 slope = 0.0f;
    if (!border) {
        uint2 lo = max(t, 1u) - 1u, hi = min(t + 1u, n - 1u);
        slope.x = surface.depths.Get().metres[t.y*n+hi.x] - surface.depths.Get().metres[t.y*n+lo.x];
        slope.y = surface.depths.Get().metres[hi.y*n+t.x] - surface.depths.Get().metres[lo.y*n+t.x];
        slope /= float2(hi-lo) * spacing;
    }
    o.color = 1.0f;
    o.uv = local / float(n);
    o.worldPos = pos;
    o.cameraRelativePos = pos - surface.uniforms.Get().cameraPos;
    o.normal = normalize(mul(basis,float3(slope.x, 1.0f, slope.y)));
    o.tangent = float4(normalize(mul(basis,float3(1.0f, -slope.x, 0.0f))), -1.0f);
    o.lmChunk = 0xffffffffu;
    o.meshMaterial = surface.material;
    o.lightLayerMask = 0xffffffffu;
    return o;
}

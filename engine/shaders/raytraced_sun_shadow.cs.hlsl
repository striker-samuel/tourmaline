// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Hardware ray-query directional shadows: triangle intersections against
// the RHI-owned Vulkan KHR TLAS. Unlike the contact march, casters need
// not be visible in screen-space depth. CSM/EVSM remains the fallback.
#define CONTACT_SHADOW_PASS
#include "common.hlsli"
#include "ray_origin.hlsli"
#include "dof.hlsli"
#include "gpu_platform.hlsli"

// Same storage format / visibility index / push ABI as contact shadows;
// the renderer selects exactly one producer of this image per frame.
[[vk::binding(2, 0)]]
RWTexture2D<float> contactStorage[];

[[vk::binding(8, 0)]]
RaytracingAccelerationStructure rayScene;

// Must stay byte-identical to ContactShadowPush in contact_shadow.h.
// Fields unused by hardware tracing are kept for the shared pass.
struct ContactShadowPush
{
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    uint depthTextureIndex;
    uint outImageIndex;
    uint outWidth;
    uint outHeight;
    float invDepthW;
    float invDepthH;
    float maxDistance;
    float thickness;
    float startBias;
    uint steps;
    uint samplerIndex;
    uint pad0;
};
GPU_PUSH(ContactShadowPush, sp);

[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= sp.outWidth || tid.y >= sp.outHeight)
        return;
    const FrameUniforms frame = sp.frameUniforms.Get();
    // At half resolution the output centre lies on a depth-texel boundary.
    // Reconstruct from the exact texel we read. Mixing that depth with the
    // boundary UV pushes distant receivers into their own shadow casters.
    const float2 invDepth = float2(sp.invDepthW, sp.invDepthH);
    const uint2 depthSize = uint2(round(rcp(invDepth)));
    const uint2 pixel = min(((2u * tid.xy + 1u) * depthSize) /
                            (2u * uint2(sp.outWidth, sp.outHeight)), depthSize - 1u);
    const float2 uv = (float2(pixel) + 0.5f) * invDepth;
    // Camera inspection must run over sky pixels too. Trace closest hit,
    // preserving micromaps. The sun's early-out query would show BVH order.
    if (sp.pad0 >= 2u)
    {
        float4 nearPoint = mul(frame.invViewProj, float4(uv * 2.0f - 1.0f, 1.0f, 1.0f));
        RayDesc camera;
        camera.Origin = frame.cameraPos;
        camera.Direction = normalize(nearPoint.xyz / nearPoint.w - camera.Origin);
        camera.TMin = max(frame.nearPlane, 0.001f);
        camera.TMax = max(frame.farPlane, camera.TMin + 1.0f);
        RayQuery<RAY_FLAG_NONE> hit;
        hit.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, camera);
        while (hit.Proceed()) { }
        float value = 0.0f;
        if (hit.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            uint id = hit.CommittedInstanceIndex();
            float band = id < sp.pad0 - 2u ? 1.0f : id < sp.steps ? 2.0f : 3.0f;
            float2 b = hit.CommittedTriangleBarycentrics();
            float edge = min(min(b.x, b.y), 1.0f - b.x - b.y);
            float shade = 0.25f + 0.65f / (1.0f + hit.CommittedRayT() * 0.005f);
            value = band + (edge < 0.025f ? 0.06f : shade);
        }
        contactStorage[sp.outImageIndex][tid.xy] = value;
        return;
    }
    Texture2D depthTex = textures[NonUniformResourceIndex(sp.depthTextureIndex)];
    const float depth = depthTex.Load(int3(pixel, 0)).r;

    // Skip sky, invalid depth, and empty receivers. They are always lit.
    float visibility = 1.0f;
    if (!DofIsBackgroundOrGarbage(depth))
    {
        const float2 ndc = uv * 2.0f - 1.0f;
        const float4 world = mul(frame.invViewProj, float4(ndc, depth, 1.0f));
        const float3 worldPos = world.xyz / max(world.w, 1e-9f);
        const float3 toSun = normalize(frame.env.sunDirection.xyz + 1e-9f);

        // Hardware traversal uses the complete scene TLAS. Avoid a
        // zero-distance intersection with the receiver's own triangle.
        RayDesc ray;
        ray.Origin = OffsetRayOrigin(worldPos, toSun, max(sp.startBias, 0.001f));
        ray.Direction = toSun;
        ray.TMin = 0.001f;
        ray.TMax = max(sp.maxDistance, 0.01f);

        // Do not FORCE_OPAQUE: it would override the transparent subtriangles
        // classified by attached opacity micromaps.
        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
        q.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, ray);
        while (q.Proceed()) { }
        visibility = (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ? 0.0f : 1.0f;
    }

    contactStorage[sp.outImageIndex][tid.xy] = visibility;
}

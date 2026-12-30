// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Hardware ray-query directional shadows: triangle intersections against
// the RHI-owned Vulkan KHR TLAS. Unlike the contact march, casters need
// not be visible in screen-space depth. CSM/EVSM remains the fallback.
#define CONTACT_SHADOW_PASS
#include "ddgi_trace_shared.hlsli"
#include "dof.hlsli"
#include "gpu_platform.hlsli"

// Same storage format, visibility index and push prefix as contact shadows;
// the renderer selects exactly one producer of this image per frame.
[[vk::binding(2, 0)]]
RWTexture2D<float> contactStorage[];

// RayShadowPush in contact_shadow.h. The first 56 bytes are ContactShadowPush.
struct RayShadowPush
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
    GPU_PTR_READ(RayMaterialBuffer) rayMaterials;
    GPU_PTR_READ(GpuPositions) positions;
    GPU_PTR_READ(GpuIndices) indices;
    uint mode;
    uint bounces;
    float indirectScale;
    float sunScale;
};
GPU_PUSH(RayShadowPush, sp);

// All RGB24 integers are represented exactly by R32F. Square-root coding
// retains dark leaf colours. Never reinterpret arbitrary float NaN payloads.
float EncodeCameraRGB(float3 rgb)
{
    uint3 c = uint3(round(sqrt(saturate(rgb)) * 255.0f));
    return float(c.x | (c.y << 8u) | (c.z << 16u));
}

float3 InspectHit(RayMaterial mat, uint mode)
{
    if (mode == 5u)
        return saturate(mat.pbr.y).xxx;
    float3 baseColor;
    float metallic;
    RayHitMaterial(mat, baseColor, metallic);
    if (mode == 3u)
        return baseColor * (1.0f - metallic);
    if (mode == 4u)
        return metallic.xxx;
    if (mode == 6u)
    {
        float3 emission = baseColor * max(mat.albedoEmissive.w, 0.0f);
        return emission / (1.0f + emission);
    }
    return baseColor;
}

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
        // A world-space near-plane point loses most of its bits at 131 km.
        // Form the ray in view space and rotate without translation.
        const float4 nearPoint = mul(frame.invProj, float4(uv * 2.0f - 1.0f, 1.0f, 1.0f));
        const bool ortho = frame.proj[3][3] != 0.0f;
        const float3 viewRay = ortho ? float3(0, 0, -1) : normalize(nearPoint.xyz);
        const float3 offset = ortho ? float3(nearPoint.xy / nearPoint.w, 0.0f) : 0.0f;
        RayDesc camera;
        camera.Origin = frame.cameraPos + mul((float3x3)frame.invView, offset);
        camera.Direction = normalize(mul((float3x3)frame.invView, viewRay));
        const float depthToLength = rcp(max(-viewRay.z, 1e-6f));
        camera.TMin = max(frame.nearPlane * depthToLength, 0.001f);
        camera.TMax = max(frame.farPlane * depthToLength, camera.TMin + 1.0f);
        float3 rgb = 0.0f;
        if (sp.mode == 2u)
        {
            // One path per pixel. Use a repeatable seed and the live probe
            // estimator, including sun visibility, sky misses and emission.
            uint seed = DdgiMix(tid.y * sp.outWidth + tid.x);
            DdgiRay path = TraceProbePath(frame, sp.rayMaterials, sp.positions, sp.indices,
                camera.Origin, camera.Direction, camera.TMax, seed, sp.bounces,
                sp.indirectScale, sp.sunScale);
            float3 radiance = max(path.radiance, 0.0f);
            rgb = radiance / (1.0f + radiance);
            // Keep the first hit in the same R32F as the RGB24 payload. Six
            // bins per octave, 126 for a miss. Codes 2..126 guarantee normal
            // finite floats for every color. The composite must use Load.
            float stops = clamp(log2(max(path.distance, 0.0625f)) + 4.0f, 0.0f, 20.0f);
            uint guide = path.flags == 0u ? 126u : 2u + uint(round(stops * 6.0f));
            contactStorage[sp.outImageIndex][tid.xy] =
                asfloat((guide << 24u) | uint(EncodeCameraRGB(rgb)));
            return;
        }
        else
        {
            RayQuery<RAY_FLAG_NONE> hit;
            hit.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, camera);
            while (hit.Proceed()) { }
            if (hit.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                uint id = hit.CommittedInstanceIndex();
                if (sp.mode != 0u)
                    rgb = InspectHit(sp.rayMaterials.Get().items[id], sp.mode);
                else
                {
                    // Custom ID is the original candidate ordinal. The dense
                    // committed index above addresses accepted materials only.
                    const uint source = hit.CommittedInstanceID();
                    float3 tint = source < sp.pad0 - 2u ? float3(0.6f, 0.7f, 0.85f) :
                        source < sp.steps ? float3(1.0f, 0.42f, 0.08f) : float3(0.18f, 1.0f, 0.42f);
                    float2 b = hit.CommittedTriangleBarycentrics();
                    float edge = min(min(b.x, b.y), 1.0f - b.x - b.y);
                    float shade = 0.25f + 0.65f / (1.0f + hit.CommittedRayT() * 0.005f);
                    rgb = tint * (edge < 0.025f ? 0.06f : shade);
                }
            }
        }
        contactStorage[sp.outImageIndex][tid.xy] = EncodeCameraRGB(rgb);
        return;
    }
    Texture2D depthTex = textures[NonUniformResourceIndex(sp.depthTextureIndex)];
    const float depth = depthTex.Load(int3(pixel, 0)).r;

    // Skip sky, invalid depth, and empty receivers. They are always lit.
    float visibility = 1.0f;
    if (!DofIsBackgroundOrGarbage(depth))
    {
        const float2 ndc = uv * 2.0f - 1.0f;
        // Divide before applying translation. A large translation inside
        // invViewProj can introduce rows of self-hits on a flat receiver.
        const float4 view = mul(frame.invProj, float4(ndc, depth, 1.0f));
        const float3 local = mul((float3x3)frame.invView, view.xyz / max(view.w, 1e-9f));
        precise float3 worldPos = frame.cameraOriginHigh.xyz + (frame.cameraOriginLow.xyz + local);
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

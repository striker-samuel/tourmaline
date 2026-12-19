// SPDX-License-Identifier: MIT
#pragma once
#include "common.hlsli"
#include "ddgi_common.hlsli"
#include "ddgi_terrain.hlsli"
#include "terrain_material.hlsli"

// Compact diffuse proxy shared by both ray-query paths. The coarsest
// resident mip approximates each material without per-hit UV fetches.
// Factor-only assets keep their original response. In particular, a white
// metallic factor on a mapped material is a multiplier, not a pure metal.
void RayHitMaterial(RayMaterial mat, out float3 baseColor, out float metallic) {
    baseColor = max(mat.albedoEmissive.rgb, 0.0f);
    metallic = mat.pbr.x;
    const uint base = uint(mat.pbr.z);
    const uint mr = uint(mat.pbr.w);
    if (base != 0u)
        baseColor *= textures[NonUniformResourceIndex(base - 1u)]
                         .SampleLevel(samplers[0], float2(0.5f, 0.5f), 16.0f).rgb;
    if ((mr >> 2u) != 0u) {
        const float4 sampleMR = textures[NonUniformResourceIndex((mr >> 2u) - 1u)]
                                    .SampleLevel(samplers[0], float2(0.5f, 0.5f), 16.0f);
        metallic *= MaterialChannelSample(sampleMR, int(mr & 3u));
    }
    metallic = saturate(metallic);
}

float3 DdgiSkyRadiance(FrameUniforms frame, float3 direction) {
    // Miss: evaluate the environment radiance in this direction. Sky up,
    // ground down, scaled by the UNGATED sky scale (ground.w =
    // iblIntensity = skyIntensity), never skyZenith.w (the specular sky
    // intensity) AND never fogEndAndFlags.w: that flag is the
    // diffuse-IBL-isolation gate, and it is 0 while DDGI owns the
    // ambient (IblWanted() is false) — folding it in would zero the
    // field this tracer is supposed to produce. EvaluateSpecularEnv
    // makes the same call (ungated ground.w). The DDGI field REPLACES
    // the gated analytic ambient, so it must capture the sky itself.
    const float ibl = max(frame.env.ground.w, 0.0f);
    const float exponent = max(frame.env.skyHorizon.w, 0.001f);
    const float up = saturate(direction.y);
    const float dn = saturate(-direction.y);
    const float3 skyPart =
        lerp(frame.env.skyHorizon.rgb, frame.env.skyZenith.rgb, pow(up, exponent));
    const float3 gndPart =
        lerp(frame.env.skyHorizon.rgb, frame.env.ground.rgb, saturate(dn * 1.5f));
    const float3 hemi = lerp(gndPart, skyPart, saturate(direction.y * 0.5f + 0.5f));
    return max(0, hemi * ibl);
}

DdgiRay DdgiEmptyRay(float3 direction, float maxDistance) {
    DdgiRay result;
    result.direction = direction;
    result.distance = maxDistance;
    result.radiance = 0;
    result.flags = 0;
    return result;
}

[[vk::binding(8, 0)]]
RaytracingAccelerationStructure rayScene;

// Stateless sampling at the same lattice point must agree across pages,
// solar keys and probe scrolls. Mix the ray sequence, never the light key.
uint DdgiMix(uint v) {
    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    return v ^ (v >> 16);
}

float3 DdgiCosineDirection(float3 n, uint seed) {
    float2 u = float2(DdgiMix(seed) >> 8, DdgiMix(seed ^ 0x9e3779b9u) >> 8) / 16777216.0f;
    float3 t = normalize(cross(abs(n.y) < 0.99f ? float3(0,1,0) : float3(1,0,0), n));
    float angle = 2.0f * DDGI_PI * u.y;
    return sqrt(u.x) * (t * cos(angle) + cross(n, t) * sin(angle)) + n * sqrt(1.0f - u.x);
}

// World-space and screen-space probes use the same material, visibility
// and bounce estimator. Both use primary hit distance for visibility.
DdgiRay TraceProbePath(FrameUniforms frame, GPU_PTR_READ(RayMaterialBuffer) rayMaterials,
                       GPU_PTR_READ(GpuPositions) positions, GPU_PTR_READ(GpuIndices) indices,
                       float3 origin, float3 direction, float maxDistance, uint seed,
                       uint bounces, float indirectScale, float sunScale,
                       DdgiTerrain ground, GPU_PTR_READ(FrameUniforms) framePtr,
                       bool reflection = false) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.001;
    ray.TMax = maxDistance;
    DdgiRay result = DdgiEmptyRay(direction, maxDistance);
    const float3 sun = frame.env.sunDirection.xyz;
    const float3 sunDir = sun * rsqrt(max(dot(sun, sun), 1e-8f));
    float3 throughput = 1.0f;

    // Integrate a bounded diffuse path. Secondary hits can fall outside the
    // probe volume. Only the first ray supplies moments and classification.
    [loop]
    for (uint depth = 0u; depth <= bounces; ++depth) {
        RayQuery<RAY_FLAG_NONE> q;
        q.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, ray);
        while (q.Proceed()) {}
        const bool mesh = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
        float distance = ray.TMax;
        if (mesh)
            distance = q.CommittedRayT();
        DdgiGroundHit terrain;
        const bool soil = DdgiMarchGround(ground, ray.Origin, ray.Direction, ray.TMin, distance, terrain);
        // Polished SSR misses only need a local mesh. Leave the far field
        // and ground to the prefiltered reflection probes.
        if (reflection && (!mesh || soil))
            break;
        if (!mesh && !soil) {
            result.radiance += throughput * DdgiSkyRadiance(frame, ray.Direction);
            break;
        }
        bool frontFace = true;
        if (soil)
            distance = terrain.t;
        else
            frontFace = q.CommittedTriangleFrontFace();
        if (depth == 0u) {
            result.distance = distance;
            result.flags = frontFace ? 1 : 2;
        }
        if (!frontFace)
            break;

        float3 normal, diffuse;
        const float3 hitPoint = ray.Origin + ray.Direction * distance;
        if (soil) {
            normal = terrain.normal;
            diffuse = TerrainGroundMaterial(framePtr, terrain.paint, normal.y,
                                            ground.ecotopes, hitPoint.y).rgb;
            if (ground.snowLine > 0.f) {
                float2 cover = TerrainRunCover(terrain.paint, hitPoint.y);
                float3 soilColor = WorldPaletteSample(framePtr, PALETTE_GROUND,
                    PaletteWeights(terrain.paint.rb), float4(diffuse, 1)).rgb;
                diffuse = lerp(diffuse, soilColor, saturate(cover.x + cover.y));
                diffuse = lerp(diffuse, TerrainPowder,
                               TerrainSnowCover(ground.snowLine, hitPoint.y, normal.y));
            }
        } else {
            const uint instanceId = q.CommittedInstanceIndex();
            const RayMaterial mat = rayMaterials.Get().items[instanceId];
            float3 baseColor;
            float metallic;
            RayHitMaterial(mat, baseColor, metallic);
            const float emissive = max(mat.albedoEmissive.w, 0.0f);
            diffuse = baseColor * (1.0f - metallic);

            // Hit normal from the triangle's three vertices (flat shading),
            // fetched through the same static position/index monoblocks the
            // BLAS references (firstIndex/baseVertex map the committed
            // primitive straight to its vertices).
            const uint primIndex = q.CommittedPrimitiveIndex();
            const uint i0 = indices.Get().values[mat.firstIndex + primIndex * 3u + 0u];
            const uint i1 = indices.Get().values[mat.firstIndex + primIndex * 3u + 1u];
            const uint i2 = indices.Get().values[mat.firstIndex + primIndex * 3u + 2u];
            // The fetched vertices are in OBJECT space; the ray + sun directions
            // are WORLD space. Transform the edges by the committed instance's
            // object-to-world before crossing, so the normal (and the NdotL,
            // shadow bias and bounce direction derived from it) are world
            // space. (float3x3 drops the translation — edges are directions.)
            const float3x4 objectToWorld = q.CommittedObjectToWorld3x4();
            const float3 e1 = mul((float3x3)objectToWorld,
                                  DdgiPosition(positions, mat.baseVertex + i1) -
                                      DdgiPosition(positions, mat.baseVertex + i0));
            const float3 e2 = mul((float3x3)objectToWorld,
                                  DdgiPosition(positions, mat.baseVertex + i2) -
                                      DdgiPosition(positions, mat.baseVertex + i0));
            normal = cross(e1, e2);
            const float normalLen2 = dot(normal, normal);
            normal = normalLen2 > 1e-8f ? normal * rsqrt(normalLen2) : -ray.Direction;
            if (dot(normal, ray.Direction) > 0.0f)
                normal = -normal; // face the air side (toward the ray origin)

            result.radiance += throughput * baseColor * emissive;
        }
        // One deterministic sky term for the hidden side of a reflected
        // object. Diffuse probes instead integrate their own continuations.
        if (reflection)
            result.radiance += diffuse * DdgiSkyRadiance(frame, normal);
        // Keep the offset local to the hit, independent of cascade spacing.
        const float3 start = hitPoint + normal * (soil ? .02f : .004f);
        const float ndl = saturate(dot(normal, sunDir));
        if (sunScale > 0.0f && frame.env.sunColor.w > 0.0f && ndl > 0.0f) {
            RayDesc sunRay;
            sunRay.Origin = start;
            sunRay.Direction = sunDir;
            sunRay.TMin = 0.0f;
            sunRay.TMax = maxDistance;
            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> sunQ;
            sunQ.TraceRayInline(rayScene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH,
                                0xff, sunRay);
            while (sunQ.Proceed()) {}
            DdgiGroundHit blocker;
            if (sunQ.CommittedStatus() != COMMITTED_TRIANGLE_HIT &&
                !DdgiMarchGround(ground, start, sunDir, .001f, maxDistance, blocker))
                result.radiance += throughput * diffuse * frame.env.sunColor.rgb *
                    (frame.env.sunColor.w * ndl / DDGI_PI) * sunScale;
        }
        if (depth == bounces || indirectScale <= 0.0f)
            break;
        // Cosine sampling cancels cos(theta)/pi. Apply the artistic scale
        // once to the whole indirect term, not exponentially per bounce.
        throughput *= saturate(diffuse);
        if (depth == 0u)
            throughput *= indirectScale;
        if (!any(throughput > 0.0f))
            break;
        ray.Origin = start;
        ray.Direction = DdgiCosineDirection(normal, seed + depth * 0x85ebca6bu);
    }
    return result;
}

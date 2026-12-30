// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define VOLUMETRIC_COMPOSITE_PASS
#include "common.hlsli"
#include "dof.hlsli"
#include "atmosphere.hlsli"
#include "environment.hlsli"
#include "cloud_layers.hlsli"
#include "gpu_platform.hlsli"

// Volumetric fog COMPOSITE (the full-resolution half of the perf
// split): the depth-aware bilateral upsample of the half-res
// (scatter, throughput) fog + the scene HDR reconstruction -
//
//   fog = sum_i  w_i * fogTex_i / sum_i w_i
//   w_i = bilinear_i * exp(-|z_i - z_full| / max(0.1, 0.02 * z_full))
//   out = hdr * fog.a + fog.rgb
//
// z_i = the half-res sample's representative RAY LENGTH (the
// integrate pass's R32F target - LINEAR distance, never raw
// reversed-Z, which is non-linear and would misweight the band);
// z_full = this pixel's view distance (background clamps to the fog
// max distance, matching the sky-side reps). At a silhouette, if the
// bilateral weights collapse (the neighborhood spans surfaces at very
// different depths), try the surrounding sky for a distant ray through
// foliage before falling back to the closest representative depth.
//
// The output extent is the SAME full-res HDR target the old combined
// pass wrote (the old half-res fog mode broke exposure/DLSS/tonemap
// by shrinking the HDR OUTPUT - this split keeps the output 1:1 and
// shrinks only the march). The debug views ride the integrate pass's
// (dbg, 0) outputs: transmittance 0 kills the base here, the pure
// upsampled diagnostic shows through.

struct PSIn
{
    float2 uv : TEXCOORD0;
};

struct PSOut
{
    float4 outColor : SV_Target0; // RGBA16F: hdr * throughput + scatter
};

// Must match Engine/Rendergraph/volumetric.h VolumetricCompositePush
// (64 bytes, shared cloud parameters live in FrameUniforms).
struct VolumetricCompositePush
{
    GPU_PTR_READ(FrameUniforms) frameUniforms; // invProj (view dist)
    uint hdrTextureIndex;      // the FROZEN scene HDR (pre-fog)
    uint fogTextureIndex;      // half-res (scatter.rgb, throughput.a)
    uint fogDepthTextureIndex; // half-res rep view distance (R32F)
    uint depthTextureIndex;    // full-res scene depth
    uint samplerIndex;         // linear clamp (the HDR tap)
    float invDepthW;           // 1 / full-res depth extent
    float invDepthH;
    float maxDistance;         // the sky clamp (matches the integrate)
    float depthFalloff;        // the bilateral band scale (0.02: the
                               // falloff grows with distance)
    float aerialPerspective;
    uint compositeFog;
    float heatPixels, waterY;
    uint pad;
};

GPU_PUSH(VolumetricCompositePush, cp);

PSOut mainPS(float4 pos : SV_Position, PSIn IN)
{
    PSOut OUT;
    FrameUniforms frame = cp.frameUniforms.Get();
    Texture2D hdrTex = textures[NonUniformResourceIndex(cp.hdrTextureIndex)];
    Texture2D depthTex = textures[NonUniformResourceIndex(cp.depthTextureIndex)];
    SamplerState smp = samplers[NonUniformResourceIndex(cp.samplerIndex)];

    float2 colorUV = IN.uv;

    // This pixel's view distance (the bilateral key): background
    // clamps to the fog max distance - the same value the sky-side
    // half-res reps carry, so sky neighborhoods weight coherently.
    float2 depthSize = float2(1.0 / max(cp.invDepthW, 1e-9),
                              1.0 / max(cp.invDepthH, 1e-9));
    int2 fullPx = int2(pos.xy);
    const float ndcDepth = depthTex.Load(int3(fullPx, 0)).r;
    // Use the finite surface distance before the local fog clamp. Far
    // terrain may have positive reversed depth below the DoF threshold.
    // Clear sky already contains the full atmospheric column.
    bool surface = ndcDepth > 0.0 && ndcDepth <= 1.0;
    float3 toHit = 0;
    bool clouds = frame.clouds.cloudUvScale > 0;
    [branch]
    if (((cp.compositeFog != 0u || cp.aerialPerspective > 0.0 || cp.heatPixels > 0.0) && surface) || clouds)
    {
        float3 v = DofUnprojectView(IN.uv * 2.0 - 1.0, surface ? ndcDepth : 1.0, frame.invProj);
        toHit = mul(frame.invView, float4(v, 0.0)).xyz;
    }

    // Refract the existing HDR tap only through a long path over hot ground.
    // Leave sky, sea level and foreground objects crisp. Reject taps that
    // cross a depth edge before compositing the undistorted fog column.
    [branch] if (cp.heatPixels > 0.f && surface)
    {
        float dist = max(length(toHit), 1.e-4);
        float strength = cp.heatPixels * smoothstep(55.f, 170.f, dist * frame.airScale.x)
            * smoothstep(2.f, 14.f, (frame.cameraPos.y + toHit.y - cp.waterY) * frame.airScale.y)
            * (1.f - smoothstep(.5f, .95f, abs(toHit.y) / dist));
        [branch] if (strength > .01f)
        {
            float3 p = frame.cameraPos + toHit;
            float2 waves = sin(float2(dot(p.xz, float2(.23, .15)), dot(p.xz, float2(-.11, .26)))
                               + p.y * float2(.73, 1.32) + frame.time * float2(4.2, -6.5));
            float2 offset = float2(.32 * waves.x, .6 * waves.y + .4 * waves.x);
            float2 uv = clamp(IN.uv + strength * offset / depthSize, .5 / depthSize, 1. - .5 / depthSize);
            float displaced = depthTex.Load(int3(int2(uv * depthSize), 0)).r;
            float edge = abs(displaced - ndcDepth) / max(ndcDepth, 1.e-8);
            colorUV = lerp(IN.uv, uv, 1. - smoothstep(.015, .06, edge));
        }
    }
    float3 hdr = SanitizeHdr(hdrTex.SampleLevel(smp, colorUV, 0).rgb);
    if ((cp.aerialPerspective > 0.0 && surface) || clouds)
    {
        if (cp.aerialPerspective > 0.0 && surface)
            hdr = AtmosphereAerial(hdr, toHit, frame.env.skyZenith, frame.env.sunDirection.xyz,
                frame.env.sunColor, frame.atmosphere, frame.airScale, cp.aerialPerspective);
        [branch]
        if (clouds)
        {
            float dist = max(length(toHit), 1e-6);
            float3 ray = toHit / dist;
            float hit = surface ? dist : 1e8;
            float3 sunDisc = 0.;
            // Surface pixels keep the sampled color as the haze feed. Sky
            // pixels recompute the disc-excluded sky at full precision so the
            // cloud haze does not lose red to the disc's RGBA16F clip.
            float3 diffuseSky = hdr;
            [branch] if (!surface && frame.env.fogEndAndFlags.y >= .5 && cp.aerialPerspective > 0.)
            {
                // Match the dome's parallel rays and horizon fog in sky.vert/frag.
                float3 skyRay = frame.proj[3][3] != 0.
                    ? normalize(mul((float3x3)frame.invView, float3(0., 0., -1.))) : ray;
                sunDisc = AtmosphereSunDisc(skyRay, frame.env.sunDirection, frame.env.sunColor,
                                            frame.atmosphere, frame.airScale.zw);
                // Match the sky pass's environment-zone tint (EnvCameraSky) so
                // the recomputed diffuse sky agrees with the stored dome.
                float3 zoneScale = 1.0;
                {
                    EnvZoneLook zoneLook;
                    float zoneWeight;
                    if (frame.envZoneCount > 1u &&
                        EnvZoneAt(frame.cameraPos.xyz, frame, zoneWeight, zoneLook)) {
                        const float baseIntensity = frame.env.skyZenith.w;
                        const float tintRatio = baseIntensity > 0.0
                            ? max(zoneLook.ambientI, 0.0) / baseIntensity : 1.0;
                        zoneScale = lerp(1.0.xxx, zoneLook.skyTint * tintRatio, zoneWeight);
                    }
                }
                float4 zoneZenith = frame.env.skyZenith;
                zoneZenith.rgb *= zoneScale;
                diffuseSky = AtmosphereSky(skyRay, zoneZenith, frame.env.ground.rgb * zoneScale,
                                           frame.env.sunDirection, frame.env.sunColor,
                                           frame.atmosphere, frame.airScale.zw) - sunDisc;
                if (frame.env.fogEndAndFlags.z > .5)
                    sunDisc *= 1. - .5 * saturate(1. - abs(skyRay.y) * 4.);
            }
            hdr = CloudLayers(hdr, diffuseSky, sunDisc, frame.cameraPos, ray, hit, frame.time,
                              frame.airScale.x * cp.aerialPerspective, frame.env, frame.clouds);
        }
    }
    [branch]
    if (cp.compositeFog == 0u)
    {
        OUT.outColor = float4(SanitizeHdr(hdr), 1.0);
        return OUT;
    }

    Texture2D fogTex = textures[NonUniformResourceIndex(cp.fogTextureIndex)];
    Texture2D fogDepthTex = textures[NonUniformResourceIndex(cp.fogDepthTextureIndex)];
    // Integration stores distance along the ray. Using axial depth (-Z)
    // here can reject every correct tap near the edges of a wide view.
    const float limit = max(cp.maxDistance, 1.f);
    const float zFull = DofIsBackgroundOrGarbage(ndcDepth) ? limit : min(length(toHit), limit);

    // The four neighboring half-res texels (the 2x2 tent addressing of
    // the SSR/AO upsamples): half-res grid position of this pixel.
    // Integration uses ceil(full / 2) and groups by fullPx / 2, even
    // when the final block is only one pixel wide or high.
    float2 halfSize = ceil(round(depthSize) * 0.5);
    float2 prevPx = pos.xy * 0.5 - 0.5;
    int2 p0 = int2(floor(prevPx));
    float2 f = frac(prevPx);
    const int2 halfMax = int2(halfSize) - 1;

    // The bilateral band: the falloff grows with distance (2% of z),
    // floored at 0.1 m so near-surface edges stay tight.
    const float band = max(0.1, cp.depthFalloff * max(zFull, 1e-3));

    float4 fogAcc = float4(0.0, 0.0, 0.0, 0.0);
    float wSum = 0.0;
    float bestDz = 1e30;
    float4 bestFog = float4(0.0, 0.0, 0.0, 1.0);
    [unroll]
    for (int ty = 0; ty < 2; ++ty)
    {
        [unroll]
        for (int tx = 0; tx < 2; ++tx)
        {
            int2 hp = p0 + int2(tx, ty);
            if (hp.x < 0 || hp.y < 0 || hp.x > halfMax.x || hp.y > halfMax.y)
                continue; // border candidate: skip, the normalization absorbs
            // Point taps (the four-texel tent is the filter - a linear
            // sample would double-blur across the same neighborhood).
            const float4 tapFog = fogTex.Load(int3(hp, 0));
            const float zTap = fogDepthTex.Load(int3(hp, 0)).r;

            const float dz = abs(zTap - zFull);
            // The silhouette fallback tracker: the nearest-depth tap.
            if (dz < bestDz)
            {
                bestDz = dz;
                bestFog = tapFog;
            }

            const float wBilinear = (tx ? f.x : 1.0 - f.x)
                * (ty ? f.y : 1.0 - f.y);
            const float wDepth = exp(-dz / band);
            const float w = wBilinear * wDepth;
            fogAcc += tapFog * w;
            wSum += w;
        }
    }

    // A small gap between needles can have no matching sky tap. Every
    // 2x2 block picked the nearest leaf, leaving the bright sky behind
    // it with only a few metres of extinction. Search only for missing
    // far samples. Never put a long column of fog in front of a leaf.
    [branch] if (wSum <= 1.e-4f && zFull >= limit && bestDz > band)
    {
        const int2 center = fullPx >> 1;
        // An isolated gap can sit more than 16 full-res pixels inside
        // a 4K crown. Expand only until we find matching distant taps.
        [loop] for (int radius = 2; radius <= 32; radius *= 2)
        {
            float4 sameDepth = 0.f;
            float count = 0.f;
            [unroll] for (int axis = 0; axis < 4; ++axis)
            {
                const int2 offsets[4] = {int2(-1,0), int2(1,0), int2(0,-1), int2(0,1)};
                int2 tap = clamp(center + radius * offsets[axis], int2(0,0), halfMax);
                float z = fogDepthTex.Load(int3(tap, 0)).r;
                if (abs(zFull - z) <= band)
                {
                    sameDepth += fogTex.Load(int3(tap, 0));
                    count += 1.f;
                }
            }
            if (count > 0.f)
            {
                bestFog = sameDepth / count;
                break;
            }
        }
    }
    const float4 fog = (wSum > 1e-4) ? fogAcc / wSum : bestFog;

    const float3 outColor = max(
        hdr * saturate(fog.a) + fog.rgb,
        float3(0.0, 0.0, 0.0));
    OUT.outColor = float4(SanitizeHdr(outColor), 1.0);
    return OUT;
}

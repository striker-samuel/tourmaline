// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define VOLUMETRIC_PASS
#include "common.hlsli"
#include "shadows.hlsli" // SelectCascadeGpu + the cascade meta reads (pc-free guards)
#include "environment.hlsli"
#include "sggi.hlsli"
#include "sg_regular.hlsli"
#include "sg_gi_volume.hlsli"
#include "dof.hlsli"
#include "world_field.hlsli"
#include "gpu_platform.hlsli"

// Volumetric fog INTEGRATION (the half-resolution half of the perf
// split - see Engine/Rendergraph/volumetric.h): the raymarch ONLY,
// producing (scatter.rgb, throughput.a) + the pixel's representative
// VIEW DISTANCE (R32F, MRT target1) for the full-res composite's
// depth-aware upsample. NO scene HDR read, NO composite - the HDR
// stays full-resolution end to end (the old half-res fog mode broke
// exposure/DLSS/tonemap because it shrank the HDR OUTPUT; this split
// shrinks only the MARCH - 75% fewer integration pixels at 1080p, the
// composite re-expands with a bilateral that cannot bleed across
// silhouettes).
//
// HALF-RES COORDINATE RULE (the plan's flagged hazard): every
// FULL-resolution-grid lookup that keys on pixel coordinates (the
// Forward+ fog tile lists, the GI-volume tile mask) must use the
// FULL-res pixel reconstructed from IN.uv - IN.pos.xy is half-res
// here. UV-keyed lookups (the depth tap) are resolution-agnostic.
//
// The march body is the former volumetric.frag.hlsl verbatim except:
//   - the 2x2 nearest-valid receiver block scan (the rep the composite
//     weights against - same discipline as the SSR/AO block reps);
//   - the world-field density CADENCE (the perf plan item 3): the
//     virtual field lookup runs every fieldCadence meters along the
//     ray, two cached samples linearly interpolated per segment - the
//     field is spatially low-frequency at the march's sampling rate,
//     and a virtual page-table + trilinear 3D fetch PER SEGMENT was
//     the dominant per-segment cost after the march itself;
//   - kVolGiRefreshDist from the push (the perf plan item 4: 0.75 m ->
//     a configurable 1.5 m default; the baked GI base is low-frequency
//     ambient radiance, not extinction - unlike the density cadence it
//     may run coarser without optical-depth error).
// Debug views (fogGiDebug 1/2/3) output (dbg, 0): the composite's
// hdr*a + rgb then shows the PURE upsampled debug view (transmittance
// 0 kills the base) - the FOG_GI_DEBUG discipline preserved through
// the split.

struct PSIn
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

struct PSOut
{
    float4 outFog : SV_Target0;   // RGBA16F: rgb scatter, a throughput
    float4 outDepth : SV_Target1; // R32F: the representative view distance
};

// Mirrors VolumetricPush in Engine/Rendergraph/volumetric.h.
struct VolumetricPush
{
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    uint terrainShadowIndex;
    uint depthTextureIndex;
    uint samplerIndex;
    uint steps;
    // The CSM cascade buffer (the god-ray leg): SelectCascadeGpu's
    // splitEnd walk + the selected tile's lightVP/uv*/bias reads.
    GPU_PTR_READ(DirectionalCascadeBuffer) cascadeBuffer; // 0 = off
    float2 depthTexelSize;  // full-res depth texel (1/depthExtent)
    float maxDistance;
    float density;
    float intensity;
    float anisotropy;
    float sunScale;
    float giScale;
    uint shadowDepthIndex;  // the fog sun-shadow depth atlas - the raw
                            // MAIN CSM atlas (cascade tap) or the
                            // DEDICATED volumetric atlas (coarse tile;
                            // never the EVSM moments);
                            // 0xffffffff = unshadowed sun leg
    uint useSun;
    uint useGiVolumes;     // 1 = the convex GI volumes stack into the fog
                           //     GI (0 = the quality bypass: NO volume
                           //     walks — the world-field/sky fog-GI base
                           //     still samples, independent sources)
    float jitterStrength;
    float heightFalloff;
    float heightBase;
    uint numCascades;      // 0 = no CSM fog shadowing (the unshadowed leg)
    uint fogGiSource;      // 0=worldfield (default), [1 retired], 2=sky-only
    GPU_PTR_READ(ForwardPlusFogTileCountBuffer) fogTileCounts; // 0 = stale
    GPU_PTR_READ(ForwardPlusFogTileIndexBuffer) fogTileIndices; // 0 = stale
    GPU_PTR_READ(ForwardPlusLightBuffer) fpLights;
    uint fpLightCount;      // lights-only bound (probes sort after)
    uint fogMaxPerTile;     // fog list stride (matches the cull push)
    uint fogGiDebug;        // 0 = off, 1 = the coverage debug view
                            //     (grayscale), 2 = the TRANSMITTANCE view
                            //     (throughput.xxx), 3 = the GOD-RAY
                            //     sun-visibility view
    float giRefreshDist;    // the baked-GI base refresh cadence (m;
                            //     was the hardcoded 0.75 - low-frequency
                            //     ambient radiance, coarser is safe)
    float fieldCadence;     // the world-field DENSITY sampling interval
                            //     (m; two cached samples, lerped per
                            //     segment - extinction-grade accuracy)
    float terrainStartX;
    float terrainStartZ;
    float terrainInvSpan;
    float terrainBaseY;
    float terrainRange;
    float terrainSoftness;
};

GPU_PUSH(VolumetricPush, vp);

// Interleaved gradient noise: march-origin dither against banding.
float VolIgn(float2 px)
{
    return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
}

// Henyey-Greenstein phase (normalized-ish, 1/(4pi) convention folded into
// artist intensity; g in [-0.9, 0.9], +forward).
float VolPhaseHg(float cosT, float g)
{
    float g2 = g * g;
    // x^1.5 = x * sqrt(x): skips the generic pow's log2/exp2 SFU pair. The
    // phase is evaluated once per pixel (the sun) AND once per light per
    // march refresh, so the transcendental was on the hot per-segment path.
    float x = max(1.0 + g2 - 2.0 * g * cosT, 1e-4);
    float denom = x * sqrt(x);
    return (1.0 - g2) / max(denom, 1e-4);
}

// Isotropic mean radiance of the SG probe field: integral over the sphere
// divided by 4pi. Integral of one unit SG lobe = 2pi/l*(1-e^-2l); with the
// fixed sharpness 4 the mean weight is (1-e^-8)/8 ~= 0.125 per lobe.
float3 VolGiMean(float3 amps[SG_GI_LOBES])
{
    float3 sum = float3(0.0, 0.0, 0.0);
    [unroll]
    for (uint i = 0; i < SG_GI_LOBES; ++i)
        sum += amps[i];
    return sum * 0.124959f;
}

// Vulkan specialization 34 mirrors tour::FogIntegration. Both sky
// variants keep authored zones, terrain and caster shadows. The local
// light variant still evaluates the full Forward+ fog lists.
[[vk::constant_id(34)]] const uint fogIntegration = 0u;
static const uint kFogFull = 0u;
static const uint kFogSunSky = 1u;
static const uint kFogCompact = 3u;

static const float kVolPi = 3.14159265359;

// One light's in-scatter radiance contribution at pos (candela convention:
// intensity * window / (4pi r^2), spots add the cone angular fade).
float3 VolLightInScatter(ForwardPlusLight pl, float3 pos, float3 rayDir)
{
    float3 toLight = pl.position - pos;
    float dist2 = dot(toLight, toLight);
    if (pl.range > 0.0f && dist2 > pl.range * pl.range)
        return float3(0.0, 0.0, 0.0);
    const float dist = sqrt(dist2);
    const float3 L = toLight / max(dist, 1e-6f);
    float window_ = 1.0f;
    if (pl.range > 0.0f)
    {
        const float x = dist / max(pl.range, 1e-6f);
        // Frostbite windowed falloff (1 - x^4)^2, the multiply form: pow
        // with a constant integer exponent may not fold to multiplies, and
        // this runs once per light per march refresh.
        const float t = saturate(1.0f - (x * x) * (x * x));
        window_ = t * t;
    }
    const float atten = window_ / max(4.0f * kVolPi * dist * dist, 1e-2f);
    float3 plColor = pl.color.rgb * pl.intensity;
    if (pl.type == 1) // spot: cone angular fade
    {
        const float cosA = dot(-L, pl.direction);
        const float cosOuter = cos(pl.outerAngle);
        if (cosA < cosOuter)
            return float3(0.0, 0.0, 0.0);
        const float cosInner = cos(pl.innerAngle);
        plColor *= smoothstep(cosOuter, cosInner, cosA);
    }
    const float phase = VolPhaseHg(dot(rayDir, L), vp.anisotropy) * 0.0795775f;
    return plColor * (atten * phase);
}

// All forward+ lights' in-scatter at pos: the DEDICATED fog tile lists
// when fresh (cull ran this frame), else the unculled light head.
// pix is the FULL-resolution pixel (the half-res coordinate rule: the
// tile grid is full-res).
float3 VolForwardPlusLights(FrameUniforms frame, float3 pos, float3 rayDir,
    uint2 pix)
{
    const uint nLights = min(vp.fpLightCount, (uint)MAX_FP_LIGHTS);
    if (nLights == 0u)
        return float3(0.0, 0.0, 0.0);
    if (frame.giVolumeTileCountX != 0u)
    {
        const uint ts = max(frame.giVolumeTileSize, 1u);
        const uint tx = (uint)(pix.x / (float)ts);
        if (tx < frame.giVolumeTileCountX)
        {
            const uint ty = (uint)(pix.y / (float)ts);
            const uint tile = ty * frame.giVolumeTileCountX + tx;
            if (tile < (uint)MAX_FP_TILES)
            {
                const uint fSlots = min(vp.fogMaxPerTile,
                    (uint)MAX_FP_TILE_SORT_SLOTS);
                const uint listCount = min(
                    vp.fogTileCounts.Get().counts[tile], fSlots);
                const uint baseIdx = tile * fSlots;
                float3 acc = float3(0.0, 0.0, 0.0);
                [loop]
                for (uint s = 0u; s < listCount; ++s)
                {
                    const uint li = vp.fogTileIndices.Get().indices[baseIdx + s];
                    if (li >= nLights)
                        continue;
                    acc += VolLightInScatter(vp.fpLights.Get().lights[li],
                        pos, rayDir);
                }
                return acc;
            }
        }
    }
    float3 acc = float3(0.0, 0.0, 0.0);
    [loop]
    for (uint li = 0u; li < nLights; ++li)
        acc += VolLightInScatter(vp.fpLights.Get().lights[li], pos, rayDir);
    return acc;
}

// ---------------------------------------------------------------------------
// CSM fog sun shadowing (the god-ray leg): ONE unfiltered depth-delta
// tap per active fog segment against the RAW CSM atlas (see the former
// volumetric.frag.hlsl header - the surface path's conventions, the
// depth-delta soft penumbra, the fallthrough).
// FORM NOTE: the tap samples with NORMALIZED atlas UV (SampleLevel,
// PCFShadowAtlas's form), never a texel Load scaled by physical dims -
// the descriptors carry uvScale/uvBias/clamps and the normalized form
// respects them exactly (a texel form would re-derive them and drift).
// ---------------------------------------------------------------------------
float SampleFogSunCSM(float3 wpos, float4x4 view)
{
    float viewDepth = max(-mul(view, float4(wpos, 1.0)).z, 0.0);
    // Match the surface handoff at the last split. Terrain occlusion is
    // sampled separately and continues beyond the local caster atlas.
    float fade = vp.cascadeBuffer.Get().dir.finalCascadeFade;
    float lastEnd = vp.cascadeBuffer.Get().dir.cascades[vp.numCascades - 1u].splitEnd;
    if (fade > 0.0 && viewDepth >= lastEnd)
        return 1.0;
    // Fog samples the always-resident root, independent of surface page churn.
    int first = (vp.cascadeBuffer.Get().dir.flags & 1) != 0
                    ? 3 : SelectCascadeGpu(viewDepth, vp.cascadeBuffer, vp.numCascades);

    // BDA discipline (see shadows.hlsli SelectCascadeGpu): do NOT hoist
    // vp.cascadeBuffer.Get() into a by-value local - DirectionalCascadeBuffer
    // carries a 512 B dynamically-indexed cascade array, which forces the
    // aggregate into local/scratch storage (the "Local Memory Load/Store"
    // stall). Read the selected cascade's fields through the pointer
    // (narrow computed-offset loads) instead.
    SamplerState smp = samplers[NonUniformResourceIndex(vp.samplerIndex)];

    [loop]
    for (int k = first; k < int(vp.numCascades); ++k)
    {
        float4 clip = mul(
            vp.cascadeBuffer.Get().dir.cascades[k].lightVP,
            float4(wpos, 1.0));

        if (clip.w <= 0.0)
            continue;

        float3 ndc = clip.xyz / clip.w;
        float2 uv = ndc.xy * 0.5 + 0.5;

        if (ndc.z <= 0.0 || ndc.z >= 1.0 ||
            any(uv < 0.0) || any(uv > 1.0))
            continue;

        float2 atlasUV =
            uv * vp.cascadeBuffer.Get().dir.cascades[k].uvScale +
            vp.cascadeBuffer.Get().dir.cascades[k].uvBias;
        atlasUV = clamp(
            atlasUV,
            vp.cascadeBuffer.Get().dir.cascades[k].uvClampMin,
            vp.cascadeBuffer.Get().dir.cascades[k].uvClampMax);

        float storedDepth = textures[vp.shadowDepthIndex]
            .SampleLevel(smp, atlasUV, 0.0).r;

        float bias =
            vp.cascadeBuffer.Get().dir.cascades[k].bias * 0.3;
        float receiver = ndc.z - bias;

        static const float kFogSunSoften = 16.0;
        float soft = max(
            vp.cascadeBuffer.Get().dir.cascades[k].bias * kFogSunSoften,
            1e-6);
        float delta = storedDepth - receiver;
        float visibility = saturate(delta / soft + 0.5);
        if (fade > 0.0 && k + 1 == int(vp.numCascades))
        {
            float start = k > 0 ? vp.cascadeBuffer.Get().dir.cascades[max(k - 1, 0)].splitEnd : 0.0;
            float fadeStart = lastEnd - fade * (lastEnd - start);
            visibility = lerp(visibility, 1.0, smoothstep(fadeStart, lastEnd, viewDepth));
        }
        return visibility;
    }

    return 1.0;
}

// ---------------------------------------------------------------------------
// The COARSE volumetric shadow atlas (the perf plan item 5): the
// dedicated sun-oriented ortho over the camera fog frustum with ONLY
// the marked large occluders rendered (RecordVolumetricShadowCasters)
// into its OWN half-res D32 image (fogShadowRect = the identity
// (0,0,1,1) over that atlas - kept as a rect so the mapping stays
// source-agnostic). ONE depth fetch, NO cascade selection loop, NO
// PCF - the depth-delta soft ramp (the CSM tap's twin, on the atlas's
// own bias). enabled = 0 OR an unbound feed index (no atlas / no
// marked casters / mode off) returns fully lit - never sample an
// out-of-range descriptor. Works under EVSM: the atlas renders through
// its own RAW depth pass, never the EVSM moment path.
// ---------------------------------------------------------------------------
float SampleVolumetricShadow(float3 wpos, FrameUniforms frame)
{
    if (frame.fogShadowEnabled == 0u
        || vp.shadowDepthIndex == 0xFFFFFFFFu)
        return 1.0;

    float4 clip = mul(frame.fogShadowVP, float4(wpos, 1.0));
    if (clip.w <= 0.0)
        return 1.0;

    float3 ndc = clip.xyz / clip.w;
    float2 uv = ndc.xy * 0.5 + 0.5;
    // Reject positions outside the receiver volume (the ortho fit over
    // the fog frustum): never read as shadowed.
    if (ndc.z <= 0.0 || ndc.z >= 1.0 ||
        any(uv < 0.0) || any(uv > 1.0))
        return 1.0;

    float2 atlasUV = frame.fogShadowRect.xy
        + uv * frame.fogShadowRect.zw;
    atlasUV = clamp(atlasUV, frame.fogShadowRect.xy,
        frame.fogShadowRect.xy + frame.fogShadowRect.zw);

    // Strict MIN pyramid: neither bilinear nor trilinear interpolation
    // preserves the nearest blocker. Select a discrete mip and fetch
    // one exact texel; Load ignores the unrelated fog linear sampler.
    Texture2D shadowPyramid = textures[vp.shadowDepthIndex];
    uint shadowWidth, shadowHeight, shadowMips;
    shadowPyramid.GetDimensions(0, shadowWidth, shadowHeight, shadowMips);
    float dist = length(wpos - frame.cameraPos);
    uint lod = min((uint)floor(log2(max(1.0, dist * 0.04))),
        max(shadowMips, 1u) - 1u);
    uint mipWidth, mipHeight, ignoredMips;
    shadowPyramid.GetDimensions(lod, mipWidth, mipHeight, ignoredMips);
    int2 texel = int2(clamp(atlasUV * float2(mipWidth, mipHeight),
        float2(0.0, 0.0), float2(mipWidth, mipHeight) - 1.0));
    float storedDepth = shadowPyramid.Load(int3(texel, int(lod))).r;

    float receiver = ndc.z - frame.fogShadowBias * 0.3;
    static const float kFogSunSoften = 16.0;
    float soft = max(frame.fogShadowBias * kFogSunSoften, 1e-6);
    float delta = storedDepth - receiver;
    return saturate(delta / soft + 0.5);
}

// When the far list contains every authored OBB, every detailed cell
// is a conservative subset in exactly that priority order. Intersect the
// complete list once per ray and pack up to eight 4-bit non-base ids.
// Only reject definite misses. Every segment still evaluates exact OBB
// falloff at its midpoint, including overlapping zones.
uint FogRayCandidates(FrameUniforms frame, float3 origin, float3 delta)
{
    uint packed = 0u;
    uint shift = 0u;
    [loop]
    for (uint i = 0; i < frame.envTileFarCount; ++i)
    {
        const uint id = GPU_PTR(uint)(
            frame.envTileFarIndices + uint64_t(i) * 4u).Get();
        if (id == 0u) break; // all-infinite base wins over all following zones
        if (id >= frame.envZoneCount) continue;
        const EnvZoneShape s = GPU_PTR(EnvZoneShape)(
            frame.envTileShapes + uint64_t(id) * 144u).Get();
        if (!(s.shape.y > 0.0)) continue;
        const float3 extent = asfloat(s.halfAndMask.xyz);
        float lo = 0.0;
        float hi = 1.0;
        [unroll]
        for (uint a = 0; a < 3; ++a)
        {
            const float o = dot(s.worldToLocal[a], float4(origin, 1));
            const float d = dot(s.worldToLocal[a].xyz, delta);
            // The expanded box encloses the rounded feathered boundary.
            // Keep near-parallel axes conservative, including signed zero.
            const float radius = 1.0001 + max(s.shape.z, 0.0) / extent[a];
            if (abs(d) > 1e-6)
            {
                const float2 t = (float2(-radius, radius) - o) / d;
                lo = max(lo, min(t.x, t.y));
                hi = min(hi, max(t.x, t.y));
            }
        }
        if (lo > hi) continue;
        packed |= id << shift;
        shift += 4u;
    }
    return packed;
}

EnvZoneLook FogRayLook(FrameUniforms frame, uint packed, float3 p, out float weight)
{
    // Match EnvZoneSegment(localOnly). With no local volume the pass
    // already has the weather-adjusted base extinction and scattering.
    weight = 0.0;
    [loop]
    while (packed != 0u)
    {
        const uint id = packed & 15u;
        packed >>= 4;
        const EnvZoneShape s = GPU_PTR(EnvZoneShape)(
            frame.envTileShapes + uint64_t(id) * 144u).Get();
        const float4 p4 = float4(p, 1.0);
        const float3 local = float3(dot(s.worldToLocal[0], p4),
                                    dot(s.worldToLocal[1], p4),
                                    dot(s.worldToLocal[2], p4));
        const float3 outside = max(abs(local) - 1.0, 0.0) * asfloat(s.halfAndMask.xyz);
        const float d2 = dot(outside, outside);
        const float radius = max(s.shape.z, 0.0);
        const float f = saturate(sqrt(d2) / max(radius, 1e-20));
        const float fade = d2 == 0.0 ? 1.0 : (radius > 0.0 ? 1.0 - f*f*(3.0 - 2.0*f) : 0.0);
        const float w = saturate(s.shape.y) * fade;
        if (w > 0.0)
        {
            weight = w;
            EnvTileRecord record = {s.sky, s.fog, s.vol};
            EnvZoneLook look;
            EnvTileUnpack(record, look);
            return look;
        }
    }
    return (EnvZoneLook)0;
}

// One unblended set with at most two six-plane hulls. Keep only the
// interval and the cadenced mean live across iterations. Recomputing the
// six ramps avoids retaining 24 extra plane coefficients across the march.
struct FogHull
{
    float2 interval;
    float3 mean;
    float sampleT;
};

FogHull PrepareFogHull(GPU_PTR(FrameUniforms) frame, uint mask, uint index,
    float3 origin, float3 direction, float rayLen)
{
    FogHull hull = (FogHull)0;
    hull.sampleT = -1e30;
    hull.interval.y = -1.0;
    if ((mask & (1u << index)) != 0u && index < frame.Get().giVolumeCount)
        hull.interval = SgGiVolumeRayInterval(frame.Get().giVolumes.Get().volumes[index],
            origin, direction, rayLen);
    return hull;
}

void BlendFogHull(GPU_PTR(FrameUniforms) frame, uint index, inout FogHull hull,
    float3 direction, float t, float refresh, float3 pos, inout float3 acc, inout float trans)
{
    if (t < hull.interval.x || t > hull.interval.y || trans <= 0.0)
        return;
    const uint2 planes = frame.Get().giVolumes.Get().volumes[index].planeCountBase.xy;
    float ramp = 1.0;
    [unroll]
    for (uint p = 0; p < 6; ++p)
    {
        if (p >= planes.x)
            break;
        const float4 eq = frame.Get().giVolumes.Get().planes[planes.y + p].weightEquation;
        const float base = dot(eq.xyz, frame.Get().cameraPos) + eq.w;
        ramp = min(ramp, saturate(base + dot(eq.xyz, direction) * t));
    }
    const float w = ramp * ramp * (3.0 - 2.0 * ramp);
    if (w <= 0.0)
        return;
    if (t - hull.sampleT >= refresh)
    {
        SgGiVolumeSampleMean(frame, index, pos, hull.mean);
        hull.sampleT = t;
    }
    acc += hull.mean * (trans * w);
    trans *= 1.0 - w;
}

PSOut mainPS(PSIn IN)
{
    PSOut OUT;
    FrameUniforms frame = vp.frameUniforms.Get();
    Texture2D depthTex = textures[vp.depthTextureIndex];

    float density = max(vp.density, 0.0f);
    float intensity = max(vp.intensity, 0.0f);
    // The passthrough fog (no scatter, full transmittance) every early
    // exit writes - the composite's upsample consumes it like any fog
    // texel.
    const float4 passthrough = float4(0.0, 0.0, 0.0, 1.0);

    const bool zoneFogPossible = (frame.envZoneFlags & 2u) != 0u;
    if ((density <= 1e-6 && frame.worldFieldCount == 0u && !zoneFogPossible)
        || intensity <= 1e-6)
    {
        // Still need the representative depth for the upsample weights.
        float2 depthSize = float2(1.0 / max(vp.depthTexelSize.x, 1e-9),
                                  1.0 / max(vp.depthTexelSize.y, 1e-9));
        int2 depthPx = int2(clamp(IN.uv * depthSize - 0.5,
            float2(0.0, 0.0), depthSize - 1.0));
        float ndcDepth = depthTex.Load(int3(depthPx, 0)).r;
        OUT.outFog = passthrough;
        OUT.outDepth = float4(DofIsBackgroundOrGarbage(ndcDepth)
            ? max(vp.maxDistance, 1.0)
            : min(length(DofUnprojectView(IN.uv * 2.0 - 1.0, ndcDepth, frame.invProj)),
                max(vp.maxDistance, 1.0)), 0.0, 0.0, 1.0);
        return OUT;
    }

    // ---- The receiver block: the 2x2 FULL-res texels this half-res
    // pixel covers; the NEAREST VALID (reverse-Z max) is the
    // representative - the same block-rep discipline as the SSR/AO
    // chains, never a fabricated center across a silhouette. The
    // composite's bilateral weights key on THIS depth (outDepth).
    float2 depthSize = float2(1.0 / max(vp.depthTexelSize.x, 1e-9),
                              1.0 / max(vp.depthTexelSize.y, 1e-9));
    int2 halfPx = int2(IN.pos.xy);
    int2 fullBase = halfPx * 2;
    float dBest = 0.0;
    int2 repPx = fullBase;
    {
        static const int2 kOff[4] = {
            int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };
        [unroll]
        for (int j = 0; j < 4; ++j)
        {
            const int2 tap = min(fullBase + kOff[j], int2(round(depthSize)) - 1);
            const float d = depthTex.Load(int3(tap, 0)).r;
            if (!DofIsBackgroundOrGarbage(d) && d > dBest)
            {
                dBest = d;
                repPx = tap;
            }
        }
    }
    // The representative UV: the SELECTED texel's center (fallback: the
    // block's uv - an all-background block).
    float2 repUv = IN.uv;
    if (!DofIsBackgroundOrGarbage(dBest))
        repUv = (float2(repPx) + 0.5) / depthSize;
    float ndcDepth = dBest;

    // Camera ray in world space (exact through invViewProj, off the
    // representative UV - the ray the march actually integrates).
    float2 ndcXY = repUv * 2.0 - 1.0;
    float4 farH = mul(frame.invViewProj, float4(ndcXY, 0.0, 1.0)); // reversed-Z far
    float3 worldFar = farH.xyz / max(farH.w, 1e-9);
    float3 camPos = frame.cameraPos;
    float3 rayDir = worldFar - camPos;
    float farLen = length(rayDir);
    rayDir = (farLen > 1e-6) ? rayDir / farLen : float3(0.0, 0.0, 1.0);

    float rayLen;
    float repDist; // the representative view distance (the upsample key)
    if (DofIsBackgroundOrGarbage(ndcDepth))
    {
        rayLen = max(vp.maxDistance, 1.0);
        repDist = rayLen;
    }
    else
    {
        // Match the composite's radial distance without subtracting
        // two large world positions at the edge of a map.
        float3 hitV = DofUnprojectView(ndcXY, ndcDepth, frame.invProj);
        rayLen = min(length(hitV), max(vp.maxDistance, 1.0));
        repDist = rayLen;
    }
    if (rayLen <= 1e-3)
    {
        OUT.outFog = passthrough;
        OUT.outDepth = float4(max(repDist, 1e-3), 0.0, 0.0, 1.0);
        return OUT;
    }

    // On long terrain marches, short rays can stop partway through the
    // same quadratic distribution. Hold the sample positions fixed as
    // depth changes and clip only the last segment to the actual hit.
    // Keep at least a quarter of the budget on very close surfaces.
    float budget = float(clamp(vp.steps, 4u, 128u));
    float marchSpan = rayLen;
    if (vp.terrainShadowIndex != 0xffffffffu)
        marchSpan = max(rayLen, min(512.0, vp.maxDistance));
    float stepCount = clamp(budget * sqrt(rayLen / marchSpan), 4.0, budget);
    stepCount = max(stepCount, budget * 0.25);
    uint nSteps = uint(ceil(stepCount));
    float invSteps = rcp(stepCount);
    // Static IGN dither for the march origin (banding guard), hashed at
    // the NATIVE (half-res) pixel grid - the grain rides the half-res
    // lattice and the composite's upsample smooths it.
    float2 halfPxF = IN.pos.xy;
    float jitter = VolIgn(halfPxF) * clamp(vp.jitterStrength, 0.0, 1.0);

    float3 sunDir = normalize(frame.env.sunDirection.xyz + 1e-9);
    float3 sunHdr = frame.env.sunColor.rgb * max(frame.env.sunColor.w, 0.0f);
    float sunOn = (vp.useSun != 0) ? 1.0 : 0.0;
    float cosSun = dot(rayDir, sunDir);
    float phase = VolPhaseHg(cosSun, vp.anisotropy) * 0.0795775; // /4pi
    float giStrength = max(frame.giIntensity, 0.0f) * max(vp.giScale, 0.0f);

    // ---- Fog sun-shadow prep (loop-invariant): the shadow atlas index
    // bound. Two lookup forms, SELECTABLE (never combined - the fog
    // sun-shadow mode): the COARSE tile (frame.fogShadowEnabled, the
    // dedicated marked-caster atlas - works under EVSM) takes priority;
    // the CSM cascade tap (vp.numCascades, PCF mode only) is the
    // fallback; neither bound = the unshadowed sun leg. BOTH legs
    // require the atlas index: an unbound feed (0xffffffff) must NEVER
    // sample - an out-of-range descriptor fetch is undefined garbage
    // that can change per frame (the pre-feed-wiring coarse leg did
    // exactly that: visibly "jumping" fog shadows).
    // ----
    const bool coarseShadowSun = frame.fogShadowEnabled != 0u
        && vp.shadowDepthIndex != 0xFFFFFFFFu;
    const bool csmShadowSun =
        !coarseShadowSun
        && vp.numCascades > 0u
        && vp.shadowDepthIndex != 0xFFFFFFFFu;
    const bool shadowSun = (coarseShadowSun || csmShadowSun)
        && vp.useSun != 0u;

    // The FULL-resolution pixel for the pixel-keyed lookups (the tile
    // lists + the GI-volume tile mask - the half-res coordinate rule).
    float2 fullPxF = repUv * depthSize - 0.5;
    const uint2 fullPxU = uint2(clamp(fullPxF, float2(0.0, 0.0),
        depthSize - 1.0));

    const float3 skyMean =
        EvaluateIrradiance(float3(0.0, 1.0, 0.0), frame.env) * 0.31831;
    const bool compact = fogIntegration == kFogCompact;
    const bool volumeGiOn = (compact || fogIntegration == kFogFull) && vp.useGiVolumes != 0u
        && frame.giVolumesEnabled != 0u;
    uint volMask = 0u;
    if (volumeGiOn)
        volMask = SgGiVolumeTileMask(vp.frameUniforms, fullPxU);

    // ---- Analytic env zones. Cull complete lists per ray, otherwise use the tile cache.
    const bool zonesLive = frame.envZoneCount > 1u
        && (frame.envZoneFlags & 1u) != 0u;
    EnvZoneMarchCache zoneCache = (EnvZoneMarchCache)0;

    const bool completeList = zonesLive && (compact ||
        ((frame.envZoneFlags & 4u) != 0u && frame.envZoneCount <= 9u));
    uint rayCandidates = 0u;
    const float3 fogColor = frame.env.fogColor.rgb;
    const float3 invFogColor = rcp(max(fogColor, 0.001));
    if (completeList)
        rayCandidates = FogRayCandidates(frame, camPos, rayDir * rayLen);

    // GI refresh cadence: CONFIGURABLE (the push's giRefreshDist - was
    // the hardcoded 0.75; the baked world-field/sky GI base is
    // low-frequency AMBIENT RADIANCE, so a coarser cadence costs no
    // optical accuracy - unlike the density cadence below). The volume
    // BLEND WEIGHTS stay exact per segment (SgGiVolumeRayComposite
    // runs every segment regardless).
    const float giRefreshDist = max(vp.giRefreshDist, 0.1);
    float giT = -1e30; // distance of the last refresh (expired -> seg 0)

    // Light refresh cadence: DECOUPLED from the GI cadence (unchanged).
    // At the highest march budget a 3 m hold breaks narrow lamp cones
    // into detached bands. Evaluate these lights at every sample.
    const float kVolLightRefreshDist = vp.steps == 128u ? 0.0 : 3.0;
    float lightT = -1e30;

    // ---- World-field DENSITY cadence (the perf plan item 3): the
    // virtual field lookup (page table + trilinear 3D fetch) runs
    // every fieldCadence meters; the two bracketing samples lerp per
    // segment. Density controls OPTICAL DEPTH, so the cadence stays
    // tight (1 m default) and the lerp is linear in the field value -
    // the segment integration itself still uses the interpolated
    // density EXACTLY (the exact (1-e^-tau) form absorbs it). Zone
    // blending, height falloff and extinction all run per segment as
    // before - only the FIELD FETCH is cadenced.
    const float fieldCadence = max(vp.fieldCadence, 0.1);
    const bool fieldFogOn = (compact || fogIntegration == kFogFull) && frame.worldFieldCount > 0u;
    WorldFieldRayCache fieldCache = (WorldFieldRayCache)0;
    fieldCache.voxelSize = -1.0;
    // Prime the first endpoint at the same jittered position as segment
    // zero so the loop needs only one density fetch when it advances.
    float fieldDistB = jitter * max(rayLen * invSteps * invSteps, 1e-6);
    float fieldDistA = fieldDistB;
    float fieldValA = 0.0;
    float fieldValB = 0.0;
    if (fieldFogOn)
        fieldValB = SampleWorldFogDensity(frame, camPos + rayDir * fieldDistB, fieldCache);

    // ---- The fog-GI COVERAGE debug view (fogGiDebug == 1):
    // (dbg, 0) - the composite shows the pure upsampled view.
    if (vp.fogGiDebug == 1u) {
        const FogGiSample gi =
            SampleFogGi(frame, camPos + rayDir * rayLen, 0u);
        float3 dbg;
        if (!gi.resident)
            dbg = float3(0.9, 0.1, 0.1);
        else if (!gi.coverageResident)
            dbg = float3(0.1, 0.9, 0.2);
        else
            dbg = float3(gi.coverage, gi.coverage, gi.coverage);
        OUT.outFog = float4(dbg, 0.0);
        OUT.outDepth = float4(repDist, 0.0, 0.0, 1.0);
        return OUT;
    }

    // Ray-space volume prep (once per pixel).
    GiVolumeRayPrep rayPrep;
    GiVolumeRayPrep rayPrepB;
    float3 baseHeld = skyMean;
    FogHull high, low;
    if (compact)
    {
        high = PrepareFogHull(vp.frameUniforms, volMask, 1u, camPos, rayDir, rayLen);
        low = PrepareFogHull(vp.frameUniforms, volMask, 0u, camPos, rayDir, rayLen);
    }
    else if (volumeGiOn)
        SgGiVolumeRayPrep(vp.frameUniforms, volMask, camPos, rayDir, rayLen, rayPrep);
    // GI BLEND: the B set's own ray table (its own volumes/grids);
    // per segment the two composites are evaluated independently and
    // the RESULTING ambient is interpolated (docs/content_as_code.md).
    const bool giBlendOn = !compact && volumeGiOn && frame.giBlendEnabled != 0u && frame.giBlendAlpha > 0.0;
    const float giBlendA = saturate(frame.giBlendAlpha);
    if (giBlendOn)
        SgGiVolumeRayPrepB(vp.frameUniforms, camPos, rayDir, rayLen, rayPrepB);

    float3 lightsHeld = float3(0.0, 0.0, 0.0);
    bool fogLightsOn = fogIntegration != kFogSunSky && vp.fpLightCount > 0u;
    if (fogLightsOn && frame.giVolumeTileCountX != 0u)
    {
        // The representative pixel never changes along a ray. Preserve
        // the direct fallback if there is no addressable tile.
        const uint2 tileXY = uint2(float2(fullPxU) / float(max(frame.giVolumeTileSize, 1u)));
        const uint tile = tileXY.y * frame.giVolumeTileCountX + tileXY.x;
        if (tileXY.x < frame.giVolumeTileCountX && tile < (uint)MAX_FP_TILES)
            fogLightsOn = vp.fogTileCounts.Get().counts[tile] != 0u;
    }

    float3 ambient = skyMean * giStrength;

    // Affine lookup along the ray. The 2D ceiling is shared across all
    // fog segments, including samples beyond the last shadow cascade.
    float2 terrainUv = (camPos.xz - float2(vp.terrainStartX, vp.terrainStartZ)) * vp.terrainInvSpan;
    float2 terrainUvStep = rayDir.xz * vp.terrainInvSpan;
    float throughput = 1.0;
    float3 scatter = float3(0.0, 0.0, 0.0);
    // The god-ray leg's visibility accumulators (fogGiDebug==3 the CSM
    // map, ==5 the coarse-tile map - the ground-truth instruments).
    float visSum = 0.0;
    uint visCount = 0u;
    float coarseVisSum = 0.0;
    uint coarseVisCount = 0u;

    [loop]
    for (uint i = 0; i < 128; ++i)
    {
        if (i >= nSteps)
            break;
        float fj0 = float(i) * invSteps;
        float fj1 = min(float(i + 1u) * invSteps, 1.0);
        float s0 = rayLen * fj0 * fj0;
        float s1 = rayLen * fj1 * fj1;
        float segW = max(s1 - s0, 1e-6);
        float t = s0 + jitter * segW;
        float3 wpos = camPos + rayDir * t;

        // ---- Zone volumetrics, exact midpoint falloff on both paths.
        float segIntensity = intensity;
        float fogRatio = 1.0;
        float3 scatterTint = 1.0;
        float globalHeight = vp.heightFalloff > 0.0
            ? exp(-max(wpos.y - vp.heightBase, 0.0) * (vp.heightFalloff * frame.airScale.y)) : 1.0;
        float sigma = density * globalHeight;
        if (zonesLive)
        {
            float3 segMid = camPos + rayDir * ((s0 + s1) * 0.5);
            float zoneW;
            EnvZoneLook look;
            if (completeList)
                look = FogRayLook(frame, rayCandidates, segMid, zoneW);
            else
                EnvZoneSegment(segMid, frame, true, zoneCache, zoneW, look);

            fogRatio = lerp(1.0, max(look.volumetrics, 0.0), zoneW);
            segIntensity *= fogRatio;
            // Blend extinction at the sampled height. Interpolating two
            // reference altitudes would move the fog bank along its edge.
            float localHeight = globalHeight;
            if (look.heightProfile.y != 0.0)
                localHeight = exp(-max(wpos.y - look.heightProfile.x, 0.0)
                                  * (max(look.heightProfile.y, 0.0) * frame.airScale.y));
            sigma = lerp(sigma, max(look.volumetricDensity, 0.0) * localHeight, zoneW);
            // Equal colors keep the existing GI/sun lighting exactly neutral.
            scatterTint = clamp(1.0 + zoneW * (look.fogColor - fogColor) * invFogColor, 0.0, 2.0);
        }

        // ---- World-field voxel fog ON THE CADENCE: advance the sample
        // bracket while the segment is past sample B, then lerp. The
        // first segment primes both samples at t and t+cadence.
        if (fieldFogOn)
        {
            if (i == 0u || fieldDistB < t - 1e-4)
            {
                fieldDistA = fieldDistB;
                fieldValA = fieldValB;
                fieldDistB = fieldDistA + fieldCadence;
                fieldValB = SampleWorldFogDensity(frame, camPos + rayDir * fieldDistB, fieldCache);
            }
            const float fFrac = saturate(
                (t - fieldDistA) / max(fieldDistB - fieldDistA, 1e-4));
            sigma += lerp(fieldValA, fieldValB, fFrac) * fogRatio;
        }

        // ---- Ambient: EXACT per-segment volume weights (unchanged) +
        // the cadenced base refresh.
        float3 volAcc = float3(0.0, 0.0, 0.0);
        float volTrans = 1.0;
        if (compact)
        {
            BlendFogHull(vp.frameUniforms, 1u, high, rayDir, t, giRefreshDist, wpos, volAcc, volTrans);
            BlendFogHull(vp.frameUniforms, 0u, low, rayDir, t, giRefreshDist, wpos, volAcc, volTrans);
        }
        else if (volumeGiOn)
            SgGiVolumeRayComposite(vp.frameUniforms, rayPrep, t, giRefreshDist, wpos,
                volAcc, volTrans);
        // GI BLEND: evaluate the B set's composite independently and
        // interpolate the RESULT (the volAcc/transmission pair).
        if (giBlendOn)
        {
            float3 volAccB = float3(0.0, 0.0, 0.0);
            float volTransB = 1.0;
            SgGiVolumeRayCompositeB(vp.frameUniforms, rayPrepB, t, giRefreshDist,
                wpos, volAccB, volTransB);
            volAcc = lerp(volAcc, volAccB, giBlendA);
            volTrans = lerp(volTrans, volTransB, giBlendA);
        }
        if (fogIntegration == kFogFull && t - giT >= giRefreshDist)
        {
            giT = t;
            if (volTrans > 0.0) {
                if (vp.fogGiSource == 2u) {
                    baseHeld = skyMean;
                }
                else {
                    const FogGiSample gi =
                        SampleFogGi(frame, wpos, 0u);
                    if (gi.resident && gi.coverage > 0.02)
                        baseHeld = gi.radiance;
                    else
                        baseHeld = skyMean;
                }
            }
        }
        ambient = (volAcc + baseHeld * volTrans) * giStrength;

        // ---- Forward+ light in-scatter (own cadence, unchanged; the
        // tile walk keys on the FULL-res pixel).
        if (fogLightsOn && t - lightT >= kVolLightRefreshDist) {
            lightT = t;
            lightsHeld = VolForwardPlusLights(frame, wpos, rayDir,
                fullPxU);
        }

        float3 source = ambient + lightsHeld;
        // ---- The sun leg, SHADOWED by the SELECTED fog sun-shadow
        // mode (never both - multiplying two occlusion forms would
        // darken the fog twice): the COARSE tile first (the dedicated
        // marked-caster pass), else the CSM cascade tap. A BLOCKED
        // segment is NOT skipped: visibility gates ONLY the
        // directional sun term (under a roof the sun shaft dies, the
        // ambient fog stays).
        if (sunOn > 0.5)
        {
            float visibility = 1.0;
            if (shadowSun && sigma > 1e-6 && segIntensity > 1e-6)
            {
                if (coarseShadowSun)
                {
                    visibility = SampleVolumetricShadow(wpos, frame);
                    coarseVisSum += visibility;
                    coarseVisCount += 1u;
                }
                else
                {
                    visibility = SampleFogSunCSM(wpos, frame.view);
                    visSum += visibility;
                    visCount += 1u;
                }
            }
            if (vp.terrainShadowIndex != 0xffffffffu)
            {
                float ceiling = textures[vp.terrainShadowIndex].SampleLevel(
                    samplers[vp.samplerIndex], terrainUv + t * terrainUvStep, 0).r;
                float clearance = wpos.y - (vp.terrainBaseY + ceiling * vp.terrainRange);
                // Combine overlapping blockers once. Extinction, ambient
                // lighting and local lights are independent of sun visibility.
                visibility = min(visibility, smoothstep(-vp.terrainSoftness,
                                                       vp.terrainSoftness, clearance));
            }
            source += sunHdr * (phase * max(vp.sunScale, 0.0f)) * visibility;
        }
        source = SanitizeHdr(source * scatterTint);

        // ---- Exact segment integration (unchanged) + the zone-off
        // pass-through skip.
        if (segIntensity > 1e-6)
        {
            // Scale the optical path once, after local, global and
            // streamed densities combine. Sampling and shadows stay in world units.
            const float trans = exp(-sigma * (segW * frame.airScale.x));
            const float scatterWeight =
                throughput * segIntensity * (1.0 - trans);
            scatter += SanitizeHdr(source * scatterWeight);
            throughput *= trans;
        }

        if (throughput < 3.333333e-4f)
        {
            throughput = 0.0;
            break;
        }
    }

    // ---- The TRANSMITTANCE view (fogGiDebug==2): (dbg, 0).
    if (vp.fogGiDebug == 2u) {
        OUT.outFog = float4(throughput.xxx, 0.0);
        OUT.outDepth = float4(repDist, 0.0, 0.0, 1.0);
        return OUT;
    }
    // ---- The GOD-RAY visibility view (fogGiDebug==3): the CSM taps.
    if (vp.fogGiDebug == 3u) {
        const float meanVis = visCount > 0u
            ? visSum / float(visCount) : 1.0;
        const float dbgGain = 1.0 / max(frame.exposure, 1e-6);
        OUT.outFog = float4((meanVis * dbgGain).xxx, 0.0);
        OUT.outDepth = float4(repDist, 0.0, 0.0, 1.0);
        return OUT;
    }
    // ---- The COARSE-ATLAS views (fogGiDebug==4/5 - the perf plan
    // item 5's diagnostics): 4 = the raw atlas DEPTH at each pixel's
    // fog-shadow projection (the atlas's own content; the standard-Z
    // stored value, bright = far/lit), 5 = the coarse fog-shadow
    // VISIBILITY (the march's mean SampleVolumetricShadow - the
    // mode-3 twin for the atlas).
    if (vp.fogGiDebug == 4u) {
        const float dbgGain = 1.0 / max(frame.exposure, 1e-6);
        float dbg = 1.0;
        if (frame.fogShadowEnabled != 0u
            && vp.shadowDepthIndex != 0xFFFFFFFFu) {
            float4 clip = mul(frame.fogShadowVP,
                float4(camPos + rayDir * rayLen, 1.0));
            if (clip.w > 0.0) {
                float3 ndc = clip.xyz / clip.w;
                float2 uv = ndc.xy * 0.5 + 0.5;
                if (ndc.z > 0.0 && ndc.z < 1.0
                    && all(uv >= float2(0.0, 0.0))
                    && all(uv <= float2(1.0, 1.0))) {
                    float2 atlasUV = frame.fogShadowRect.xy
                        + uv * frame.fogShadowRect.zw;
                    atlasUV = clamp(atlasUV, frame.fogShadowRect.xy,
                        frame.fogShadowRect.xy + frame.fogShadowRect.zw);
                    SamplerState smp =
                        samplers[NonUniformResourceIndex(vp.samplerIndex)];
                    dbg = textures[vp.shadowDepthIndex]
                        .SampleLevel(smp, atlasUV, 0.0).r;
                }
            }
        }
        OUT.outFog = float4((dbg * dbgGain).xxx, 0.0);
        OUT.outDepth = float4(repDist, 0.0, 0.0, 1.0);
        return OUT;
    }
    if (vp.fogGiDebug == 5u) {
        const float meanVis = coarseVisCount > 0u
            ? coarseVisSum / float(coarseVisCount) : 1.0;
        const float dbgGain = 1.0 / max(frame.exposure, 1e-6);
        OUT.outFog = float4((meanVis * dbgGain).xxx, 0.0);
        OUT.outDepth = float4(repDist, 0.0, 0.0, 1.0);
        return OUT;
    }

    // The integration result: (scatter, throughput). The composite
    // applies hdr * a + rgb at full resolution.
    OUT.outFog = float4(SanitizeHdr(scatter), saturate(throughput));
    OUT.outDepth = float4(repDist, 0.0, 0.0, 1.0);
    return OUT;
}

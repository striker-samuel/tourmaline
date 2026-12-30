// SPDX-License-Identifier: MIT
#pragma once
// DDGI sampling (Rendergraph/ddgi.h + docs/ddgi_static_rendergraph.md §6):
// the lit shader's diffuse-ambient reader. The world is divided into
// 64 m subcell probe VOLUMES; the lit shader finds the volume containing
// the pixel (via the DdgiParams slab's volume-descriptor list), walks
// the 8 neighboring grid probes, weights them by trilinear falloff +
// normal-facing cosine + Chebyshev visibility (from the published
// distance moments), and returns the directionally-sampled irradiance E
// (NOT outgoing radiance — the caller multiplies by kD*baseColor/pi).
//
// Two normals are taken: the GEOMETRIC normal (geomN) drives every
// spatial decision (receiver bias, probe selection, facing, visibility);
// the SHADING normal (N, after normal mapping) only selects the
// directional irradiance bin. Normal-map detail must not move the
// receiver or re-weight neighbors, or a brick wall stipples.

#include "ddgi_common.hlsli"
#include "ddgi_visibility.hlsl.h"

struct DdgiSampleResult
{
    float3 irradiance;
    float valid; // 0 = outside/invalid -> caller keeps the baked/sky slice
};

static const float DDGI_NORMAL_BIAS = 0.25; // probe-space bias along geomN (spacing units)

// Both directions share the same receiver, probe offsets and visibility.
// Keep separate weights because directional bins can have different validity.
struct DdgiSamplePair
{
    DdgiSampleResult diffuse;
    DdgiSampleResult specular;
};

DdgiSampleResult DdgiNormalizeSample(float3 weighted, float weight)
{
    DdgiSampleResult result = (DdgiSampleResult)0;
    if (weight > 1e-5f) {
        result.irradiance = weighted / weight;
        result.valid = 1.0f;
    }
    return result;
}

DdgiSamplePair DdgiSampleVolumePair(DdgiVolumeDesc desc, uint slot, float3 worldPos,
                                    float3 geomN, float3 N, float3 R, bool wantSpecular,
                                    uint2 keyOffsets, float keyWeight,
                                    uint2 oppositeOffsets, float oppositeWeight, bool bakedPage)
{
    const float spacing = max(desc.spacing, 1e-4f);
    const float3 origin = float3(desc.originX, desc.originY, desc.originZ);
    const int3 dims = int3(desc.dimX, desc.dimY, desc.dimZ);
    // Bias the receiver along the GEOMETRIC normal and trilinear on the
    // BIASED position (the standard DDGI walk). The probes sit at the grid
    // CORNERS (origin + integer*spacing); a surface lying exactly on the
    // lattice would otherwise sample two embedded/same-side probes
    // (facing ~0) and read invalid, never reaching the open-air probe on
    // its normal side.
    const float3 biasedPos = worldPos + geomN * (DDGI_NORMAL_BIAS * spacing);
    const float3 local = clamp((biasedPos - origin) / spacing, 0.0f, float3(dims - 1));
    const int3 base = int3(floor(local));
    const float3 frac = local - float3(base);

    const uint irrStride = DDGI_IRR_STRIDE;
    const uint distStride = DDGI_DIST_RES * DDGI_DIST_RES;

    // Directional irradiance taps for the SHADING normal (computed once).
    uint irrBin[4];
    float irrW[4];
    DdgiOctBilinearTaps(N, DDGI_IRR_RES, irrBin, irrW);

    uint specBin[4];
    float specW[4];
    DdgiOctBilinearTaps(R, DDGI_IRR_RES, specBin, specW);

    float3 acc = 0.0f, specAcc = 0.0f;
    float wSum = 0.0f, specSum = 0.0f;

    [loop]
    for (uint c = 0; c < 8; ++c)
    {
        const int3 off = int3(c & 1u, (c >> 1) & 1u, (c >> 2) & 1u);
        const int3 coord = base + off;
        if (coord.x < 0 || coord.y < 0 || coord.z < 0 ||
            coord.x >= dims.x || coord.y >= dims.y || coord.z >= dims.z)
            continue;

        const uint probe = uint(coord.x) + uint(coord.y) * uint(dims.x)
            + uint(coord.z) * uint(dims.x * dims.y);

        // Trilinear weight.
        const float3 w = lerp(1.0f - frac, frac, float3(off));
        const float tri = w.x * w.y * w.z;
        if (tri <= 0.0)
            continue;

        const float3 probePos = origin + float3(coord) * spacing
            + DdgiHistoryOffset(desc.irradiance[slot].address, probe);

        // Bilinear irradiance toward the surface normal; .w = validity.
        float4 irr = 0.0f;
        float4 spec = 0.0f;
        [unroll]
        for (uint t = 0; t < 4; ++t) {
            const uint index = probe * irrStride + irrBin[t];
            float4 value = desc.irradiance[slot].address.Get().values[keyOffsets.x + index];
            if (keyWeight > 0.0f) {
                const float4 other = desc.irradiance[slot].address.Get().values[keyOffsets.y + index];
                value.rgb = lerp(value.rgb, other.rgb, keyWeight);
            }
            // All solar endpoints share validity, relocation and visibility.
            [branch]
            if (oppositeWeight > 0.0f) {
                const float3 a = desc.irradiance[slot].address.Get().values[oppositeOffsets.x + index].rgb;
                const float3 b = desc.irradiance[slot].address.Get().values[oppositeOffsets.y + index].rgb;
                value.rgb = lerp(value.rgb, lerp(a, b, keyWeight), oppositeWeight);
            }
            irr += value * irrW[t];
        }
        if (wantSpecular) {
            [unroll]
            for (uint j = 0; j < 4; ++j)
                spec += desc.irradiance[slot].address.Get().values[probe * irrStride + specBin[j]] * specW[j];
        }
        if (irr.w <= 0.0f && spec.w <= 0.0f)
            continue;

        // Chebyshev visibility toward the receiver (from the actual probe),
        // with bilinear distance moments.
        const float3 toReceiver = biasedPos - probePos;
        const float dist = length(toReceiver);
        const float3 recDir = dist > 1e-5f ? toReceiver / dist : geomN;
        float2 moments = 0.0f;
        uint distBin[4];
        float distW[4];
        DdgiOctBilinearTaps(recDir, DDGI_DIST_RES, distBin, distW);
        [unroll]
        for (uint t = 0; t < 4; ++t)
            moments += desc.distance[slot].address.Get().values[probe * distStride + distBin[t]] * distW[t];
        float visibility = DdgiVisibility(moments, dist);
        // Only offline pages accumulate a stable distribution over the
        // complete sweep. Short, changing live histories can produce
        // spurious confidence contours along beams. This flag is a literal
        // at each call site, including the manual live fallback.
        if (bakedPage)
            visibility = min(visibility, DdgiSurfaceConfidence(moments.x, moments.y, dist));

        // Facing uses the unbiased receiver; visibility alone uses the bias.
        const float facing = DdgiFacing(geomN, probePos - worldPos);

        const float weight = tri * facing * visibility;
        if (irr.w > 0.0f) {
            acc += irr.rgb * weight;
            wSum += weight;
        }
        if (spec.w > 0.0f) {
            specAcc += spec.rgb * weight;
            specSum += weight;
        }
    }

    DdgiSamplePair result;
    result.diffuse = DdgiNormalizeSample(acc, wSum);
    result.specular = DdgiNormalizeSample(specAcc, specSum);
    return result;
}

DdgiSampleResult DdgiSampleVolume(DdgiVolumeDesc desc, uint slot, float3 worldPos,
                                  float3 geomN, float3 N)
{
    return DdgiSampleVolumePair(desc, slot, worldPos, geomN, N, N, false, uint2(0, 0), 0.0f, uint2(0, 0), 0.0f, false).diffuse;
}

// Keep the blend continuous when the world-locked lattice scrolls. Its
// center trails or leads the eye by at most half a cell. Reserve that
// margin plus the normal bias so entering and retiring planes have zero
// weight at the crossing. Clamp the anchor for a frozen diagnostic grid.
float DdgiCascadeReach(DdgiVolumeDesc d, float3 cameraPos, float3 worldPos)
{
    const float3 halfExtent = 0.5f * (float3(d.dimX, d.dimY, d.dimZ) - 1.0f) * d.spacing;
    const float3 center = float3(d.originX, d.originY, d.originZ) + halfExtent;
    const float halfCell = 0.5f * d.spacing;
    const float3 anchor = clamp(cameraPos, center - halfCell, center + halfCell);
    const float3 safeExtent = max(halfExtent - (0.5f + DDGI_NORMAL_BIAS) * d.spacing, 1e-4f);
    const float3 edge = abs(worldPos - anchor) / safeExtent;
    return max(length(worldPos - cameraPos) / max(halfExtent.x, 1e-4f),
               max(edge.x, max(edge.y, edge.z)));
}

// Fade the dynamic field into the world-space baked/sky base at the
// outermost dynamic cascade's faces and radial reach. Never read a missing
// descriptor, and keep the weight zero outside the grid.
float DdgiOuterWeight(DdgiParams params, float3 cameraPos, float3 worldPos)
{
    if (params.enabled == 0u || params.volumeCount == 0u)
        return 0.0f;
    // The two constant indices avoid materializing a dynamically indexed
    // array of BDA-bearing descriptors in per-fragment private memory.
    DdgiVolumeDesc d = params.volumes[0];
    if (params.volumeCount > 1u)
        d = params.volumes[1];
    const float reach = DdgiCascadeReach(d, cameraPos, worldPos);
    // Keep the baked->dynamic handoff WIDE: the live field lags the camera
    // (EMA re-convergence on scroll) while the baked pages are a frozen
    // snapshot, so the two differ at the seam. A tight fade turns that
    // mismatch into a moving brightness pop; a wide one spreads it out.
    const float start = params.volumeCount == 1u ? saturate(params.crossFade)
                                                : 0.55f * min(saturate(params.crossFade), 0.8f);
    return 1.0f - smoothstep(start, 1.0f, reach);
}

DdgiSampleResult DdgiCombineSamples(DdgiSampleResult fine, DdgiSampleResult coarse, float t)
{
    if (fine.valid <= 0.0f)
        return coarse;
    if (coarse.valid > 0.0f)
        fine.irradiance = lerp(fine.irradiance, coarse.irradiance, t);
    else
        fine.valid *= 1.0f - t; // Fade to baked or sky if coarse history is missing.
    return fine;
}

// Use the padded live atlas for hardware bilinear filtering. Manual history
// and baked pages keep their own full-resolution taps above.
DdgiSamplePair DdgiGatherAtlas(DdgiVolumeDesc d, uint slot, float3 worldPos,
                               float3 geomN, float3 N, float3 R, bool wantSpecular)
{
#if defined(DDGI_QUAD)
    // Only share within an intact 2x2 pixel quad. A lane can have left
    // this cascade (bounds, invalid fine sample, cutout or helper). Require
    // four votes in this dynamic instance before consuming any shared data.
    const uint lane = WaveGetLaneIndex();
    const float3 p0 = QuadReadLaneAt(worldPos, 0);
    const float3 n0 = QuadReadLaneAt(N, 0);
    const float3 g0 = QuadReadLaneAt(geomN, 0);
    const float3 r0 = QuadReadLaneAt(R, 0);
    const bool coherent = all(abs(worldPos - p0) < d.spacing * 0.015f) &&
                          dot(n0, N) > 0.999f && dot(g0, geomN) > 0.9995f &&
                          dot(r0, R) > 0.996f;
    const uint4 valid = WaveActiveBallot(coherent);
    const bool share = ((valid[lane >> 5] >> (lane & 28u)) & 15u) == 15u;
    if (share)
    {
        // Center the receiver on the diagonal. Oct encoding normalizes
        // the two direction sums, so they do not need unit length.
        worldPos = 0.5f * (p0 + QuadReadLaneAt(worldPos, 3));
        geomN = 0.5f * (g0 + QuadReadLaneAt(geomN, 3));
        N = n0 + QuadReadLaneAt(N, 3);
        R = r0 + QuadReadLaneAt(R, 3);
    }
#else
    const uint lane = 0u;
    const bool share = false;
#endif

    const float3 origin = float3(d.originX, d.originY, d.originZ);
    const uint3 dims = uint3(d.dimX, d.dimY, d.dimZ);
    const float spacing = max(d.spacing, 1e-4f);
    const float3 biased = worldPos + geomN * (DDGI_NORMAL_BIAS * spacing);
    const float3 local = clamp((biased - origin) / spacing, 0.0f, float3(dims - 1u));
    const uint3 base = uint3(local);
    const float3 f = local - float3(base);
    const float2 texel = rcp(float2(DDGI_TILE * uint2(d.dimX, d.dimY * d.dimZ)));
    const float2 irrStart = float2(DDGI_DIST_RES + 2u, 0);
    const float2 diffuseUV = irrStart + DdgiOctEncode(N) * DDGI_IRR_RES;
    const float2 specUV = irrStart + DdgiOctEncode(R) * DDGI_IRR_RES;
    Texture2D atlas = textures[NonUniformResourceIndex(d.atlasPlusOne - 1u)];
    float4 sum = 0.0f, reflected = 0.0f;
    GPU_PTR_READ(DdgiIrrBuffer) history = d.irradiance[0].address;
    if (slot != 0u)
        history = d.irradiance[1].address;
    // Each cooperating lane takes a pair of corners along Z. At edges
    // each pixel walks all eight, issuing two independent reads at a time.
    [loop]
    for (uint g = 0u; g < (share ? 2u : 8u); g += 2u)
    [unroll]
    for (uint i = 0u; i < 2u; ++i)
    {
        const uint c = share ? (lane & 3u) + i * 4u : g + i;
        const uint3 off = uint3(c & 1u, (c >> 1u) & 1u, c >> 2u);
        // Clamp the zero-weight upper tap on a volume boundary.
        const uint3 cell = min(base + off, dims - 1u);
        const uint row = cell.y + cell.z * d.dimY;
        const uint probe = cell.x + d.dimX * row;
        const float3 offset = DdgiHistoryOffset(history, probe);
        const float2 tile = float2(DDGI_TILE * uint2(cell.x, row)) + 1.0f;
        const float4 irr = atlas.SampleLevel(samplers[0], (tile + diffuseUV) * texel, 0);
        // A neighbor can need reflection even if this lane does not.
        const float4 spec = atlas.SampleLevel(samplers[0], (tile + specUV) * texel, 0);
        const float3 pos = origin + float3(cell) * spacing + offset;
        const float3 delta = biased - pos;
        const float dist = length(delta);
        const float3 dir = dist > 1e-5f ? delta : geomN;
        const float2 uv = (tile + DdgiOctEncode(dir) * DDGI_DIST_RES) * texel;
        const float2 moments = atlas.SampleLevel(samplers[0], uv, 0).xy;
        const float3 w = lerp(1.0f - f, f, float3(off));
        const float weight = w.x * w.y * w.z * DdgiFacing(geomN, pos - worldPos)
                             * DdgiVisibility(moments, dist);
        sum += float4(irr.xyz, 1.0f) * (irr.w > 0.0f ? weight : 0.0f);
        reflected += float4(spec.xyz, 1.0f) * (spec.w > 0.0f ? weight : 0.0f);
    }
#if defined(DDGI_QUAD)
    if (share)
    {
        sum += QuadReadAcrossX(sum);
        sum += QuadReadAcrossY(sum);
        reflected += QuadReadAcrossX(reflected);
        reflected += QuadReadAcrossY(reflected);
    }
#endif
    DdgiSamplePair result = (DdgiSamplePair)0;
    result.diffuse = DdgiNormalizeSample(sum.xyz, sum.w);
    if (wantSpecular)
        result.specular = DdgiNormalizeSample(reflected.xyz, reflected.w);
    return result;
}

// A receiver flush with a probe plane can lose every fine tap at a
// wall/ceiling intersection. Sample slightly toward the eye, on the
// visible segment, to retain support from the room side. Use the same
// position in the atlas, buffer path and cascade inspector. Bounds and
// handoff weights still use the real surface. Baked pages stay world fixed.
float3 DdgiLiveReceiver(float3 worldPos, float3 eye, float fineSpacing)
{
    const float3 toEye = eye - worldPos;
    const float reach = min(0.08f * fineSpacing, 0.12f);
    return worldPos + toEye * (reach * rsqrt(max(dot(toEye, toEye), 1.0f)));
}

DdgiSamplePair DdgiSampleIrradiance(DdgiParams params, float3 cameraPos, float3 worldPos,
                                    float3 geomN, float3 N, float3 R, bool wantSpecular)
{
    DdgiSamplePair result = (DdgiSamplePair)0;
    if (params.enabled == 0u || params.volumeCount == 0u)
        return result;

    const uint count = min(params.volumeCount, DDGI_CASCADE_COUNT);
    // Fine cascade = volume 0; its half-extent sets the cross-fade band.
    const DdgiVolumeDesc dFine = params.volumes[0];
    const float3 receiver = DdgiLiveReceiver(worldPos, cameraPos, dFine.spacing);
    const float dist = DdgiCascadeReach(dFine, cameraPos, worldPos);
    const float fadeStart = min(saturate(params.crossFade), 0.999f);
    // Wide cross-fade band: the fine->coarse resolution step (1.5 m -> 6 m)
    // is the most visible cascade seam, so spread it over a larger distance.
    const float fadeEnd = saturate(fadeStart + 0.6f);

    // Visit each cascade at most once. Outside the blend band a valid fine
    // sample is sufficient. An invalid direction can still use coarse history.
    [loop]
    for (uint v = 0; v < count; ++v)
    {
        DdgiVolumeDesc d = params.volumes[0];
        if (v == 1u)
            d = params.volumes[1];
        const float3 vmin = float3(d.originX, d.originY, d.originZ);
        const float3 vmax = vmin + (float3(d.dimX, d.dimY, d.dimZ) - 1.0f) * d.spacing;
        if (v == 0u && count > 1u && dist >= fadeEnd)
            continue;
        if (any(worldPos < vmin) || any(worldPos > vmax))
            continue;

        // Select once per cascade so the hardware path carries no tap arrays.
        DdgiSamplePair samplePair;
        [branch]
        if (d.atlasPlusOne != 0u)
            samplePair = DdgiGatherAtlas(d, params.slot, receiver, geomN, N, R, wantSpecular);
        else
            samplePair = DdgiSampleVolumePair(d, params.slot, receiver, geomN, N, R, wantSpecular, uint2(0, 0), 0.0f, uint2(0, 0), 0.0f, false);
        if (v == 0u) {
            result = samplePair;
            if (dist < fadeStart && result.diffuse.valid > 0.0f &&
                (!wantSpecular || result.specular.valid > 0.0f))
                break;
        } else {
            const float t = smoothstep(fadeStart, fadeEnd, dist);
            result.diffuse = DdgiCombineSamples(result.diffuse, samplePair.diffuse, t);
            result.specular = DdgiCombineSamples(result.specular, samplePair.specular, t);
        }
    }
    return result;
}

#include "ddgi_far.hlsli"

// Sample the published world-space pages. Both slots address the same
// snapshot. At shared boundaries the first valid page wins.
DdgiSampleResult DdgiSampleBakedPages(DdgiParams params, float3 worldPos,
                                      float3 geomN, float3 N)
{
    const uint count = min(params.bakedPageCount, DDGI_MAX_BAKED_PAGES);
    // DdgiPageMasks. The first set bit always names the highest-priority
    // remaining descriptor. Small resident/editor sets have no table.
    uint candidates = 0u;
    [branch] if (params.pageMasks != 0u)
    {
        uint3 bin = uint3(int3(floor(worldPos * (1.f / 32.f)))) & 127u;
        uint3 bytes = (bin + uint3(0u, 128u, 256u)) * 4u;
        candidates = vk::RawBufferLoad<uint>(params.pageMasks + bytes.x)
                   & vk::RawBufferLoad<uint>(params.pageMasks + bytes.y)
                   & vk::RawBufferLoad<uint>(params.pageMasks + bytes.z);
    }
    [loop]
    for (uint row = 0u; row < count; ++row)
    {
        uint v = row;
        if (params.pageMasks != 0u) {
            if (!candidates)
                break;
            v = firstbitlow(candidates);
            candidates &= candidates - 1u;
        }
        const DdgiVolumeDesc d = params.bakedPages.Get().values[v];
        const float3 vmin = float3(d.originX, d.originY, d.originZ);
        const float3 vmax = vmin + (float3(d.dimX, d.dimY, d.dimZ) - 1.0f) * d.spacing;
        if (all(worldPos >= vmin) && all(worldPos <= vmax))
        {
            // The key pair is uniform for the frame. Both endpoints share
            // distance moments, probe positions and the visibility walk.
            const uint stride = d.dimX * d.dimY * d.dimZ * DDGI_IRR_STRIDE;
            const uint2 keys = uint2(params.bakedKeys & 255u, (params.bakedKeys >> 8u) & 255u);
            // Solar slots 3..5 mirror 9..7. The other slots are shared.
            const uint2 mirror = uint2(keys.x >= 3u && keys.x <= 9u ? 12u - keys.x : keys.x,
                                       keys.y >= 3u && keys.y <= 9u ? 12u - keys.y : keys.y);
            const float crossWeight = float(params.bakedKeys >> 16u) / 65536.0f;
            DdgiSampleResult s = DdgiSampleVolumePair(d, 0u, worldPos, geomN, N, N,
                false, keys * stride, params.bakedWeight,
                mirror * stride, crossWeight, true).diffuse;
            if (s.valid > 0.0f)
                return s;
        }
    }
    return DdgiFarField(params, worldPos, geomN, N);
}

// Per-cascade contribution for the color-coded cascade debug view: the fine
// and coarse DYNAMIC volumes plus the immutable BAKED far field, each with its
// blend weight. The weights match the lit path exactly (fine->coarse cross-fade
// by camera distance, coarse->baked by DdgiOuterWeight); they sum to 1 wherever
// any cascade covers the point.
struct DdgiCascadeDebug {
    float3 fine;
    float fineW;
    float3 coarse;
    float coarseW;
    float3 baked;
    float bakedW;
};

DdgiCascadeDebug DdgiSampleCascades(DdgiParams params, float3 cameraPos, float3 worldPos,
                                    float3 geomN, float3 N)
{
    DdgiCascadeDebug d = (DdgiCascadeDebug)0;
    const DdgiSampleResult baked = DdgiSampleBakedPages(params, worldPos, geomN, N);
    d.baked = baked.irradiance;
    d.bakedW = baked.valid;
    if (params.enabled == 0u || params.volumeCount == 0u)
        return d;

    const float outerW = DdgiOuterWeight(params, cameraPos, worldPos);

    // The fine->coarse cross-fade metric (identical to DdgiSampleIrradiance).
    const DdgiVolumeDesc dFine = params.volumes[0];
    const float3 receiver = DdgiLiveReceiver(worldPos, cameraPos, dFine.spacing);
    const float dist = DdgiCascadeReach(dFine, cameraPos, worldPos);
    const float fadeStart = min(saturate(params.crossFade), 0.999f);
    const float fadeEnd = saturate(fadeStart + 0.6f);
    const float t = smoothstep(fadeStart, fadeEnd, dist);

    DdgiSampleResult fine = (DdgiSampleResult)0;
    const float3 fineMin = float3(dFine.originX, dFine.originY, dFine.originZ);
    const float3 fineMax = fineMin + (float3(dFine.dimX, dFine.dimY, dFine.dimZ) - 1.0f) * dFine.spacing;
    if (all(worldPos >= fineMin) && all(worldPos <= fineMax))
    {
        if (dFine.atlasPlusOne != 0u)
            fine = DdgiGatherAtlas(dFine, params.slot, receiver, geomN, N, N, false).diffuse;
        else
            fine = DdgiSampleVolume(dFine, params.slot, receiver, geomN, N);
    }
    DdgiSampleResult coarse;
    coarse.irradiance = float3(0.0, 0.0, 0.0);
    coarse.valid = 0.0;
    if (params.volumeCount >= 2u)
    {
        const DdgiVolumeDesc dCoarse = params.volumes[1];
        const float3 vmin = float3(dCoarse.originX, dCoarse.originY, dCoarse.originZ);
        const float3 vmax =
            vmin + (float3(dCoarse.dimX, dCoarse.dimY, dCoarse.dimZ) - 1.0f) * dCoarse.spacing;
        if (all(worldPos >= vmin) && all(worldPos <= vmax))
        {
            if (dCoarse.atlasPlusOne != 0u)
                coarse = DdgiGatherAtlas(dCoarse, params.slot, receiver, geomN, N, N, false).diffuse;
            else
                coarse = DdgiSampleVolume(dCoarse, params.slot, receiver, geomN, N);
        }
    }
    d.fine = fine.irradiance;
    d.coarse = coarse.irradiance;
    // Match the live walk, including fallback when a coarse sample is missing.
    d.fineW = (params.volumeCount > 1u ? 1.0f - t : 1.0f) * outerW * fine.valid;
    d.coarseW = (fine.valid > 0.0f ? t : 1.0f) * outerW * coarse.valid;
    d.bakedW = saturate(1.0f - d.fineW - d.coarseW) * baked.valid;
    return d;
}

// Color-coded cascade visualization: fine = green, coarse = blue, baked = red.
// Include the ambient remainder so a lone cascade visibly fades at its edge.
float3 DdgiCascadeDebugColor(DdgiCascadeDebug d, float strength)
{
    const float3 fineC = float3(0.1f, 0.9f, 0.1f);
    const float3 coarseC = float3(0.2f, 0.4f, 1.0f);
    const float3 bakedC = float3(1.0f, 0.3f, 0.2f);
    const float3 fallback = float3(0.8f, 0.0f, 0.8f);
    const float coverage = saturate(strength * (d.fineW + d.coarseW + d.bakedW));
    const float3 probes = d.fineW * fineC + d.coarseW * coarseC + d.bakedW * bakedC;
    return strength * probes + (1.0f - coverage) * fallback;
}

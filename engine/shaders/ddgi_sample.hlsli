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

struct DdgiSampleResult
{
    float3 irradiance;
    float valid; // 0 = outside/invalid -> caller keeps the baked/sky slice
};

static const float DDGI_NORMAL_BIAS = 0.25; // probe-space bias along geomN (spacing units)

// Sample ONE volume at worldPos with geometric normal geomN and shading
// normal N (the 8-probe walk).
DdgiSampleResult DdgiSampleVolume(DdgiVolumeDesc desc, uint slot, float3 worldPos,
                                  float3 geomN, float3 N)
{
    DdgiSampleResult r;
    r.irradiance = float3(0.0, 0.0, 0.0);
    r.valid = 0.0;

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

    float3 acc = float3(0.0, 0.0, 0.0);
    float wSum = 0.0;

    [unroll]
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
            + DdgiHistoryOffset(desc.irradiance[slot], probe);

        // Bilinear irradiance toward the surface normal; .w = validity.
        float4 irr = float4(0.0, 0.0, 0.0, 0.0);
        [unroll]
        for (uint t = 0; t < 4; ++t)
            irr += desc.irradiance[slot].Get().values[probe * irrStride + irrBin[t]] * irrW[t];
        if (irr.w <= 0.0)
            continue;

        // Chebyshev visibility toward the receiver (from the actual probe),
        // with bilinear distance moments.
        const float3 toReceiver = biasedPos - probePos;
        const float dist = length(toReceiver);
        const float3 recDir = dist > 1e-5f ? toReceiver / dist : geomN;
        uint distBin[4];
        float distW[4];
        DdgiOctBilinearTaps(recDir, DDGI_DIST_RES, distBin, distW);
        float2 moments = float2(0.0, 0.0);
        [unroll]
        for (uint t = 0; t < 4; ++t)
            moments += desc.distance[slot].Get().values[probe * distStride + distBin[t]] * distW[t];
        const float visibility = DdgiVisibility(moments, dist);

        // Facing uses the unbiased receiver; visibility alone uses the bias.
        const float facing = DdgiFacing(geomN, probePos - worldPos);

        const float weight = tri * facing * visibility;
        acc += irr.rgb * weight;
        wSum += weight;
    }

    if (wSum <= 1e-5f)
        return r;
    r.irradiance = acc / wSum;
    r.valid = 1.0;
    return r;
}

// Fade the dynamic field into the world-space baked/sky base at the
// outermost dynamic cascade's faces and radial reach. Never read a missing
// descriptor, and keep the weight zero outside the grid.
float DdgiOuterWeight(DdgiParams params, float3 cameraPos, float3 worldPos)
{
    if (params.enabled == 0u || params.volumeCount == 0u)
        return 0.0f;
    const DdgiVolumeDesc d = params.volumes[min(params.volumeCount, DDGI_CASCADE_COUNT) - 1u];
    const float3 halfExtent = max(0.5f * (float3(d.dimX, d.dimY, d.dimZ) - 1.0f) * d.spacing, 1e-4f);
    const float3 center = float3(d.originX, d.originY, d.originZ) + halfExtent;
    const float3 edge = abs(worldPos - center) / halfExtent;
    const float reach = max(length(worldPos - cameraPos) / halfExtent.x,
                            max(edge.x, max(edge.y, edge.z)));
    // Keep the baked->dynamic handoff WIDE: the live field lags the camera
    // (EMA re-convergence on scroll) while the baked pages are a frozen
    // snapshot, so the two differ at the seam. A tight fade turns that
    // mismatch into a moving brightness pop; a wide one spreads it out.
    return 1.0f - smoothstep(0.55f * min(saturate(params.crossFade), 0.8f), 1.0f, reach);
}

// Sample the DDGI probe field at worldPos with geometric normal geomN and
// shading normal N. Cascades are listed fine-first (both follow the camera;
// the fine volume is a subset of the coarse). Both are sampled and blended by
// camera distance — near the camera the fine cascade wins, far the coarse —
// so the density transition is a smooth cross-fade, not a hard seam. Returns
// valid == 0 when the point is outside every volume or the weights sum to ~0.
DdgiSampleResult DdgiSampleIrradiance(DdgiParams params, float3 cameraPos, float3 worldPos,
                                      float3 geomN, float3 N)
{
    DdgiSampleResult r;
    r.irradiance = float3(0.0, 0.0, 0.0);
    r.valid = 0.0;
    if (params.enabled == 0u || params.volumeCount == 0u)
        return r;

    const uint count = min(params.volumeCount, DDGI_CASCADE_COUNT);
    // Fine cascade = volume 0; its half-extent sets the cross-fade band.
    const DdgiVolumeDesc dFine = params.volumes[0];
    const float3 halfExtent = max(0.5f * (float3(dFine.dimX, dFine.dimY, dFine.dimZ) - 1.0f) * dFine.spacing, 1e-4f);
    const float3 center = float3(dFine.originX, dFine.originY, dFine.originZ) + halfExtent;
    const float3 edge = abs(worldPos - center) / halfExtent;
    // Fade at every face, including the short vertical dimension.
    const float dist = max(length(worldPos - cameraPos) / halfExtent.x,
                           max(edge.x, max(edge.y, edge.z)));
    const float fadeStart = min(saturate(params.crossFade), 0.999f);
    // Wide cross-fade band: the fine->coarse resolution step (1.5 m -> 6 m)
    // is the most visible cascade seam, so spread it over a larger distance.
    const float fadeEnd = saturate(fadeStart + 0.6f);

    // Near the camera the fine cascade alone wins — skip the coarse sample
    // entirely (most pixels, so the smooth blend stays cheap).
    if (dist < fadeStart) {
        const float3 vmin = float3(dFine.originX, dFine.originY, dFine.originZ);
        const float3 vmax = vmin + (float3(dFine.dimX, dFine.dimY, dFine.dimZ) - 1.0f) * dFine.spacing;
        if (all(worldPos >= vmin) && all(worldPos <= vmax)) {
            const DdgiSampleResult nearSample = DdgiSampleVolume(dFine, params.slot, worldPos, geomN, N);
            if (nearSample.valid > 0.0f)
                return nearSample;
        }
        // Invalid fine history must not hide a valid coarse volume.
    }

    // Otherwise sample both cascades and cross-fade by distance (far = coarse,
    // the band in between blends).
    DdgiSampleResult fine;
    DdgiSampleResult coarse;
    fine.irradiance = float3(0.0, 0.0, 0.0);
    coarse.irradiance = float3(0.0, 0.0, 0.0);
    fine.valid = 0.0;
    coarse.valid = 0.0;
    [loop]
    for (uint v = 0; v < count; ++v)
    {
        const DdgiVolumeDesc d = params.volumes[v];
        const float3 vmin = float3(d.originX, d.originY, d.originZ);
        const float3 vmax = vmin + (float3(d.dimX, d.dimY, d.dimZ) - 1.0f) * d.spacing;
        if (all(worldPos >= vmin) && all(worldPos <= vmax)) {
            DdgiSampleResult s = DdgiSampleVolume(d, params.slot, worldPos, geomN, N);
            if (s.valid > 0.0f) {
                if (v == 0u)
                    fine = s;
                else if (coarse.valid <= 0.0f)
                    coarse = s;
            }
        }
    }

    if (fine.valid > 0.0f && coarse.valid > 0.0f) {
        const float t = smoothstep(fadeStart, fadeEnd, dist);
        r.irradiance = lerp(fine.irradiance, coarse.irradiance, t);
        r.valid = 1.0f;
        return r;
    }
    if (fine.valid > 0.0f)
        return fine;
    if (coarse.valid > 0.0f)
        return coarse;
    return r;
}

// Sample the published world-space pages. Both slots address the same
// snapshot. At shared boundaries the first valid page wins.
DdgiSampleResult DdgiSampleBakedPages(DdgiParams params, float3 worldPos,
                                      float3 geomN, float3 N)
{
    DdgiSampleResult r;
    r.irradiance = float3(0.0, 0.0, 0.0);
    r.valid = 0.0;
    if (params.bakedEnabled == 0u || params.bakedPageCount == 0u)
        return r;
    const uint count = min(params.bakedPageCount, DDGI_MAX_BAKED_PAGES);
    [loop]
    for (uint v = 0; v < count; ++v)
    {
        const DdgiVolumeDesc d = params.bakedPages.Get().values[v];
        const float3 vmin = float3(d.originX, d.originY, d.originZ);
        const float3 vmax = vmin + (float3(d.dimX, d.dimY, d.dimZ) - 1.0f) * d.spacing;
        if (all(worldPos >= vmin) && all(worldPos <= vmax))
        {
            DdgiSampleResult s = DdgiSampleVolume(d, 0u, worldPos, geomN, N);
            if (s.valid > 0.0f)
                return s;
        }
    }
    return r;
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
    const float3 halfExtent = max(
        0.5f * (float3(dFine.dimX, dFine.dimY, dFine.dimZ) - 1.0f) * dFine.spacing, 1e-4f);
    const float3 center = float3(dFine.originX, dFine.originY, dFine.originZ) + halfExtent;
    const float3 edge = abs(worldPos - center) / halfExtent;
    const float dist = max(length(worldPos - cameraPos) / halfExtent.x,
                           max(edge.x, max(edge.y, edge.z)));
    const float fadeStart = min(saturate(params.crossFade), 0.999f);
    const float fadeEnd = saturate(fadeStart + 0.6f);
    const float t = smoothstep(fadeStart, fadeEnd, dist);

    DdgiSampleResult fine = (DdgiSampleResult)0;
    const float3 fineMin = float3(dFine.originX, dFine.originY, dFine.originZ);
    const float3 fineMax = fineMin + (float3(dFine.dimX, dFine.dimY, dFine.dimZ) - 1.0f) * dFine.spacing;
    if (all(worldPos >= fineMin) && all(worldPos <= fineMax))
        fine = DdgiSampleVolume(dFine, params.slot, worldPos, geomN, N);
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
            coarse = DdgiSampleVolume(dCoarse, params.slot, worldPos, geomN, N);
    }
    d.fine = fine.irradiance;
    d.coarse = coarse.irradiance;
    // A single valid cascade owns the live contribution. If both are
    // missing, the baked page still covers the pixel even near the camera.
    d.fineW = (coarse.valid > 0.0f ? 1.0f - t : 1.0f) * outerW * fine.valid;
    d.coarseW = (fine.valid > 0.0f ? t : 1.0f) * outerW * coarse.valid;
    d.bakedW = saturate(1.0f - d.fineW - d.coarseW) * baked.valid;
    return d;
}

// Color-coded cascade visualization: fine = green, coarse = blue, baked = red.
// A blend edge mixes the two adjacent colors by their weights; a pixel no
// cascade covers reads magenta.
float3 DdgiCascadeDebugColor(DdgiCascadeDebug d)
{
    const float3 fineC = float3(0.1f, 0.9f, 0.1f);
    const float3 coarseC = float3(0.2f, 0.4f, 1.0f);
    const float3 bakedC = float3(1.0f, 0.3f, 0.2f);
    const float wSum = d.fineW + d.coarseW + d.bakedW;
    if (wSum <= 1e-5f)
        return float3(0.8f, 0.0f, 0.8f); // magenta: no cascade covers
    return (d.fineW * fineC + d.coarseW * coarseC + d.bakedW * bakedC) / wSum;
}

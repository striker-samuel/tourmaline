// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "gpu_platform.hlsli"
#include "atmosphere.hlsli"
#include "cloud_layers.hlsli"

// Shared skydome IBL + fog evaluation. Included after common.hlsli so
// FrameUniforms / EnvironmentFrameData are visible. All colors are linear;
// intensities convert the 0..1 UI colors to pre-exposure HDR radiance.

// Sky gradient: horizon at y=0, zenith at y=1, ground below horizon.
// exponent shapes the horizon->zenith falloff.
float3 EvaluateSkyGradient(float3 dir, EnvironmentFrameData env)
{
    float exponent = max(env.skyHorizon.w, 0.01f);
    float skyIntensity = max(env.skyZenith.w, 0.0f);
    float3 zenith = env.skyZenith.rgb * skyIntensity;
    float3 horizon = env.skyHorizon.rgb * skyIntensity;
    float3 groundCol = env.ground.rgb * skyIntensity;
    float t = saturate(dir.y);
    float3 sky = lerp(horizon, zenith, pow(t, exponent));
    if (dir.y < 0.0f)
        sky = lerp(horizon, groundCol, saturate(-dir.y * 3.0f));
    return sky;
}

// Full sky radiance including the sun disc. Returns HDR (pre-exposure).
float3 EvaluateSkyColor(float3 dir, EnvironmentFrameData env)
{
    float skyMode = env.fogEndAndFlags.y;
    if (skyMode < 0.5f)
        return float3(0.0f, 0.0f, 0.0f);
    float3 sky = EvaluateSkyGradient(dir, env);
    float discCos = env.sunDirection.w;
    if (discCos > -0.5f)
    {
        float cosA = dot(normalize(dir), normalize(env.sunDirection.xyz));
        if (cosA > discCos)
        {
            // Solid disc at sun HDR intensity so bloom picks it up.
            float3 sunHdr = env.sunColor.rgb * max(env.sunColor.w, 0.0f);
            // Small smooth rim to avoid a hard 1-texel stair.
            float rim = smoothstep(discCos, min(discCos + 0.0008f, 1.0f), cosA);
            sky = lerp(sky, sunHdr, rim);
        }
    }
    return sky;
}

// Runtime dome: physically based scattering, with narrow BDA reads only.
// Keep the by-value gradient helpers above for material previews and the
// existing analytic lighting/baking contract; the atmospheric march is
// deliberately restricted to the visible sky.
float3 EvaluateSkyColorFromFrame(float3 dir, GPU_PTR(FrameUniforms) framePtr, float3 skyScale)
{
    if (framePtr.Get().env.fogEndAndFlags.y < 0.5f)
        return float3(0.0f, 0.0f, 0.0f);
    float4 zenith = framePtr.Get().env.skyZenith;
    zenith.rgb *= skyScale;
    return AtmosphereSky(dir, zenith,
        framePtr.Get().env.ground.rgb * skyScale, framePtr.Get().env.sunDirection,
        framePtr.Get().env.sunColor, framePtr.Get().atmosphere, framePtr.Get().airScale.zw);
}

// Diffuse irradiance for N (hemispheric blend of sky + ground).
// Scaled by iblIntensity (env.ground.w); returns HDR.
float3 EvaluateIrradiance(float3 N, EnvironmentFrameData env)
{
    float ibl = max(env.ground.w, 0.0f) * env.fogEndAndFlags.w;
    if (ibl <= 0.0f)
        return float3(0.0f, 0.0f, 0.0f);
    float exponent = max(env.skyHorizon.w, 0.01f);
    float up = saturate(N.y);
    float dn = saturate(-N.y);
    float3 zenith = env.skyZenith.rgb;
    float3 horizon = env.skyHorizon.rgb;
    float3 groundCol = env.ground.rgb;
    float3 skyPart = lerp(horizon, zenith, pow(up, exponent));
    float3 gndPart = lerp(horizon, groundCol, saturate(dn * 1.5f));
    float3 hemi = lerp(gndPart, skyPart, saturate(N.y * 0.5f + 0.5f));
    return hemi * ibl;
}

// DiffuseProbeGrid::Block. Two camera-local lattices sample the sparse
// world field. Coefficients already contain Lambert convolution and coverage.
// Tetrahedral interpolation needs four nodes, independent of world probe count.
struct DiffuseSH9Sample
{
    float4 a, b, c, d, e, f, g;
};

float4 DiffuseNode(uint64_t base, uint index, float3 n)
{
    DiffuseSH9Sample s = GPU_PTR(DiffuseSH9Sample)(base + uint64_t(index * 112u)).Get();
    float3 rgb = s.a.xyz + float3(s.a.w, s.b.xy) * n.x
        + float3(s.b.zw, s.c.x) * n.y + s.c.yzw * n.z
        + s.d.xyz * (n.x * n.y) + float3(s.d.w, s.e.xy) * (n.y * n.z)
        + float3(s.e.zw, s.f.x) * (n.z * n.x) + s.f.yzw * (n.x*n.x - n.y*n.y)
        + s.g.xyz * (3.0f*n.z*n.z - 1.0f);
    return float4(rgb, s.g.w);
}

float4 DiffuseLevel(uint64_t grid, uint level, float3 p, float3 n, float3 eye, out float strength)
{
    float4 origin = GPU_PTR(float4)(grid + uint64_t(level * 16u)).Get();
    float3 delta = abs(p - eye) / origin.w;
    float3 fade = saturate(float3(5,2,5) - delta);
    strength = min(fade.x, min(fade.y, fade.z));
    if (strength <= 0.0f)
        return 0;
    float3 q = clamp((p - origin.xyz) / origin.w, 0.0f, float3(11,5,11));
    uint3 cell = min(uint3(q),uint3(10,4,10));
    float3 t = q - float3(cell);
    // Sort fractional coordinates descending with a consistent tie break.
    uint hi = t.x >= t.y && t.x >= t.z ? 1u : (t.y >= t.z ? 12u : 72u);
    uint lo = t.z <= t.x && t.z <= t.y ? 72u : (t.y <= t.x ? 12u : 1u);
    float h = max(t.x,max(t.y,t.z));
    float l = min(t.x,min(t.y,t.z));
    float m = clamp(t.x+t.y+t.z-h-l,l,h);
    uint first = level*864u + cell.x + 12u*cell.y + 72u*cell.z;
    uint64_t base = grid + uint64_t(32);
    return DiffuseNode(base, first, n)*(1-h)
         + DiffuseNode(base, first+hi, n)*(h-m)
         + DiffuseNode(base, first+85u-lo, n)*(m-l)
         + DiffuseNode(base, first+85u, n)*l;
}

// Sparse SH9 has no visibility. Restrict it to remote heightfield draws.
// Keep the close terrain, placement meshes, interior surfaces and water on
// their regular lighting paths. Fade in over a broad band to avoid a ring.
float3 DistantTerrainDiffuse(FrameUniforms frame, float3 p, float3 n, float3 sky)
{
    if (frame.diffuseGrid == uint64_t(0) || frame.env.fogEndAndFlags.w <= 0.0f)
        return sky;
    const float distanceToEye = length(p - frame.cameraPos.xyz);
    if (distanceToEye <= 256.0f)
        return sky;
    float nearWeight;
    float4 probe = DiffuseLevel(frame.diffuseGrid,0u,p,n,frame.cameraPos.xyz,nearWeight);
    if (nearWeight < 1.0f)
    {
        float farWeight;
        float4 coarse = DiffuseLevel(frame.diffuseGrid,1u,p,n,frame.cameraPos.xyz,farWeight);
        probe = lerp(coarse * farWeight, probe, nearWeight);
    }
    const float3 field = max(probe.rgb, 0.0f) + sky * (1.0f - saturate(probe.w));
    return lerp(sky, field, smoothstep(256.0f, 512.0f, distanceToEye));
}

// Box parallax correction for a probe capture (classic box projection):
// the capture is treated as if it lived on the faces of the probe's
// DEPTH-FITTED AABB — the baker analyzes each cube face's primary-ray
// depths and stores the six plane distances (one wall scalar per plane,
// manifest "box" group; forwardplus.h packs them into the probe light
// entry) — so a reflection off a surface AWAY from the capture point
// samples the capture in the direction the surface would actually see.
// Without it every pixel samples along the raw reflect vector R, as if
// the capture surrounded the PIXEL — interior surfaces then read dark
// capture regions (floor/ceiling texels) instead of the bright geometry
// across the room (the Sponza-atrium gold-cloth streaks).
//
// The box is asymmetric by design (walls sit at different distances per
// plane); probeCenter is the CAPTURE point and may sit off the box
// midpoint. Callers without a fitted box pass the legacy symmetric
// center +- influence cube. Every full-weight pixel (dist <= influence)
// lies inside the influence volume, and fade-ring pixels use the same
// far-plane exit projection — continuous across the box faces by
// construction, additionally faded by the probe weight at the call
// site. Returns R unchanged when the box is degenerate or the ray
// misses (keeps the helper total).
float3 BoxParallaxCorrect(float3 worldPos, float3 R, float3 boxMin, float3 boxMax, float3 probeCenter)
{
    if (!all(boxMax - boxMin > float3(1e-3f, 1e-3f, 1e-3f)))
        return R;
    // Safe per-axis reciprocal (R is normalized but can sit ~0 on an axis;
    // IEEE inf would still work in the slab test, but the clamp keeps it
    // total on drivers with imprecise inf handling).
    float3 safeR = R;
    safeR.x = abs(safeR.x) < 1e-6f ? (safeR.x < 0.0f ? -1e-6f : 1e-6f) : safeR.x;
    safeR.y = abs(safeR.y) < 1e-6f ? (safeR.y < 0.0f ? -1e-6f : 1e-6f) : safeR.y;
    safeR.z = abs(safeR.z) < 1e-6f ? (safeR.z < 0.0f ? -1e-6f : 1e-6f) : safeR.z;
    float3 invR = 1.0f / safeR;
    float3 tMin = (boxMin - worldPos) * invR;
    float3 tMax = (boxMax - worldPos) * invR;
    float3 tNear3 = min(tMin, tMax);
    float3 tFar3 = max(tMin, tMax);
    float tNear = max(max(tNear3.x, tNear3.y), tNear3.z);
    float tFar = min(min(tFar3.x, tFar3.y), tFar3.z);
    if (tFar < max(tNear, 0.0f))
        return R;
    float3 hit = worldPos + R * tFar;
    float3 corr = hit - probeCenter;
    // Degenerate (pixel at the probe center looking outward: hit == center
    // only when tFar == 0 with worldPos == center — length ~0): keep R.
    if (dot(corr, corr) < 1e-12f)
        return R;
    return normalize(corr);
}

// Corrected sample direction for one probe, faded by its weight (full
// inside the influence, raw R at the fade edge) so probe handoffs stay
// pop-free.
float3 ProbeSampleDir(float3 worldPos, float3 R, float3 center,
    float3 boxMin, float3 boxMax, float weight)
{
    if (weight <= 1e-4f)
        return R;
    float3 Rcorr = BoxParallaxCorrect(worldPos, R, boxMin, boxMax, center);
    return normalize(lerp(R, Rcorr, clamp(weight, 0.0f, 1.0f)));
}

// Cheap specular env: horizon<->zenith by reflection Y, dielectrics get
// F0-weighted reflections, rougher surfaces fade out.
// Probe selection walks the caller's Forward+ tile list and filters
// type-2 (kForwardPlusProbe) light entries packed as position = center,
// range = influence + fade, direction = (fade, cubemapIndex, mipLevels) —
// the same tile walk the direct-light loop does, so specular rides the
// light bucketing with no second list set. The FP inputs arrive as plain
// parameters (NOT via pc: this header is also included by pass TUs like
// volumetric/sky that have no push constants). tileIdx is the caller's
// 16px tile (0xffffffffu = no tile); probeTileFresh (FrameUniforms,
// app-gated on the cull dispatch) selects fresh tile lists vs the global
// cubemap fallback — there is no probe buffer left to scan, so a stale
// tile path would just re-walk garbage.
// The baked chains are GGX-preconvolved (roughness = mip/(mips-1)), so
// sampling selects the LOD from the material roughness (+ the UI LOD
// bias); the clamp sampler avoids cube-seam wrap bleeding.
// Blend selection written by the probe pre-mix weights pass (must mirror
// smvk::probepremix::BlendSelectionGpu, probepremix.h + the weights/mix
// shaders). GPU-owned: the material reads the DOMINANT probe's packed
// parallax box straight from it via the FrameUniforms BDA - no CPU
// readback, no staging, no classification anywhere.
struct ProbePremixSelection
{
    uint count;          // 0
    uint indices[4];     // 4  cubemap bindless indices
    float weights[4];     // 20 normalized (sum = 1 over the set)
    float pos[3];          // 36 dominant probe's capture position
    float boxMinus[3];    // 48 dominant minus-plane distances
    float boxPlus[3];     // 60 dominant plus-plane distances
    uint pad0;            // 72
    uint pad1;            // 76
};

// Rough-specular fade, metal-aware. The dielectric fade (gloss^2 with a
// 0.1 floor) exists because a rough F0=0.04 lobe reads as surface noise,
// not light - cheap and right for dielectrics. Metals must NOT ride it:
// the GGX-preconvolved mip chain already blurred their lobe (energy kept
// per mip, roughness = mip/(mips-1)), and the tinted reflection IS the
// surface's entire ambient light (kD = 1 - metallic -> 0: no diffuse, no
// GI ambient term). The old uniform fade kept a rough-0.5 gold brocade
// (the sponza banners: metallic ~1, roughness ~0.5) at 32% of its ONLY
// ambient light - "dark gold even when getting proper contribution from
// cubemaps" (the probe content was verified proper; the fade crushed it
// on the way out). Pure metals keep full energy, blended scale between.
float EnvSpecFade(float gloss, float metallic)
{
    const float dielectricFade = gloss * gloss * 0.9f + 0.1f;
    return lerp(dielectricFade, 1.0f, saturate(metallic));
}

float3 EvaluateSpecularEnv(float3 R, float3 F, float roughness, EnvironmentFrameData env,
    float3 worldPos, FrameUniforms frame, uint tileIdx,
    uint fpLightCount, uint fpMaxPerTile,
    GPU_PTR(ForwardPlusTileCountBuffer) fpTileCounts,
    GPU_PTR(ForwardPlusTileIndexBuffer) fpTileIndices,
    GPU_PTR(ForwardPlusLightBuffer) fpLights, float metallic,
    out bool covered)
{
    covered = false;
    // Intensity split: iblIntensity (ground.w) is the ANALYTIC fallback's
    // intensity only. Baked samples are TRUE radiance (physical units,
    // matching the direct sun view of the same surface) scaled by the
    // cubemap panel's own intensity — applying ibl to baked content
    // crushed sun-lit reflections by skyIntensity/ibl (~30x here: a
    // mirror showed the sun-lit wall far darker than looking at it).
    // Also deliberately NOT the fogEndAndFlags.w diffuse-isolation flag
    // (ambient modes): smooth surfaces cannot do mirrors from the broad
    // baked lobes, so they keep env reflections in every mode. The
    // cubemap toggle rides useBaked below (off = analytic sky, never
    // black).
    float ibl = max(env.ground.w, 0.0f);
    // Baked-cubemap kill switch (UI): off falls back to the analytic sky,
    // never to black — probe-covered pixels must not go dark just because
    // the bake is disabled.
    bool useBaked = frame.cubemapIntensity > 0.0f;
    uint cubeDbg = frame.cubemapDebug;

    // ---- GPU probe pre-mix (the Remember Me
    // architecture, GPU-only selection): the weights pass already
    // selected the top-K captures around the point of interest (the
    // camera) off the Forward+ light-buffer probe tail - the GPU system
    // we already have, NO CPU classification - and the mix pass blended
    // them into ONE cubemap (mip-to-mip). This branch is a SINGLE
    // cubemap fetch of the blend with the DOMINANT probe's box parallax
    // (the selection's slot-0 winner, read straight from the GPU-owned
    // selection buffer via the FrameUniforms BDA): no per-pixel probe
    // set, no tile-slot walk, no candidate blending - nothing can
    // switch per pixel, which is the point (the blockiness class came
    // from per-pixel set switching). Zero-candidate selection (or the
    // pin off: index = 0xffffffff) falls through to the per-pixel walk
    // unchanged - the zero-regression contract.
    if (useBaked && frame.probePremixIndex != 0xffffffffu) {
        const ProbePremixSelection sel =
            GPU_PTR(ProbePremixSelection)(frame.probePremixSel).Get();
        if (sel.count > 0u) {
            covered = true;
            TextureCube blend =
                cubemaps[NonUniformResourceIndex(frame.probePremixIndex)];
            const SamplerState cubeSampler =
                samplers[NonUniformResourceIndex(frame.cubemapSampler)];
            // Roughness LOD against the blended chain (mip-to-mip mix
            // preserves the baked prefilter), the same clamp the walk
            // uses (the blended chain depth rides probePremixMips).
            const float lod = clamp(
                roughness * (float(frame.probePremixMips) - 1.0f)
                    + frame.cubemapLodBias,
                0.0f, float(frame.probePremixMips) - 1.0f);
            // Dominant box parallax: unpack the packed plane distances
            // (pos - minus, pos + plus - the same packing the walk reads
            // off the light tail) and re-aim R at the fitted box, faded
            // to full weight inside (the blend represents the whole
            // neighborhood - the parallax is the dominant probe's).
            const float3 c = float3(sel.pos[0], sel.pos[1], sel.pos[2]);
            const float3 bMin = c - float3(sel.boxMinus[0], sel.boxMinus[1], sel.boxMinus[2]);
            const float3 bMax = c + float3(sel.boxPlus[0], sel.boxPlus[1], sel.boxPlus[2]);
            const float3 Rs = ProbeSampleDir(worldPos, R, c, bMin, bMax, 1.0f);
            float3 envCol2 = blend.SampleLevel(cubeSampler, Rs, lod).rgb
                * max(frame.cubemapIntensity, 0.0f);
            if (cubeDbg == 1u) return envCol2; // raw blend (no Fresnel)
            if (cubeDbg == 2u) return float3(1.0f, 0.25f, 0.0f); // pre-mix heat
            const float gloss = 1.0f - clamp(roughness, 0.0f, 1.0f);
            return envCol2 * F * EnvSpecFade(gloss, metallic);
        }
        // Selection empty this frame (the weights pass found no
        // candidates): fall through to the per-pixel walk below - it
        // owns the same fallbacks (global cubemap, then analytic sky).
    }

    // Walk-scope sampler + LOD bias (the pre-mix block above declares
    // its own local copies inside its branch scope).
    const SamplerState cubeSampler =
        samplers[NonUniformResourceIndex(frame.cubemapSampler)];
    const float lodBias = frame.cubemapLodBias;

    float3 envCol = float3(0.0f, 0.0f, 0.0f);
    bool foundProbe = false;
    float bestWeight = 0.0f; // debug views (probe-weight heat) only

    // Tile-bucketed probe scan. The cull's outer-sphere test is
    // conservative (influence + fade vs tile frustum + depth range), so a
    // tile miss implies a global miss: when the lists are fresh and the
    // tile holds no contributing probe, the pixel takes the analytic sky
    // (then the global cubemap below) with no fallback scan.
    // CUBIC FADE x INFLUENCE-WIDTH BLEND: every candidate probe in the
    // tile list (at most MAX_FP_PROBE_TILE_SLOTS = 8) contributes
    // (w^3 * influence^2) * sample, normalized by the summed blend
    // weight: envCol = sum(wEff * S_i) / sum(wEff),
    // wEff = fadeWeight^3 * influenceRadius^2.
    //  - CONTINUITY: each probe's contribution rises/falls with its own
    //    fade weight (0 at the influence+fade boundary) - there is no
    //    discrete candidate set, so no swap steps anywhere
    //    (winner-takes-all flipped whole captures at boundaries; the
    //    top-2 blend still stepped hard swapping the second candidate
    //    between two weight-1.0 captures in dense pockets - visible as
    //    tiles).
    //  - CONTENT: the influence^2 breaks the weight-1.0 ties of the
    //    dense overlapping pockets toward the WIDEST capture - the
    //    room-average reflection (the user-validated top-2 look, whose
    //    tie-break was widest-first upload order). Tight pockets near
    //    occluders (a banner filling a capture face at close range)
    //    lose ~3.7:1 to the wide probe's cleaner room reflection. The
    //    w^3 keeps far fade-ring captures from tinting the result.
    //    (A nearest/distance tie-break was tried and rejected: the
    //    nearest captures in dense pockets are exactly the
    //    occluder-adjacent tight ones - the red banner reflection
    //    got STRONGER and more blocky.)
    //  - TILE-SLOT overflow (a 9th probe dropped in one tile but kept
    //    in the neighbor) perturbs only its own small blend share - the
    //    seam drops below visibility instead of changing the pair set.
    // Cost ceiling: one cubemap fetch per tile-slot candidate (8).
    // Index space: lights [0, fpLightCount), probes [fpLightCount,
    // fpLightCount + frame.probeEntries). The bound MUST include the
    // probe tail — a lights-only bound skips every probe entry and the
    // walk silently degrades to the global fallback cubemap. Scenes with
    // zero lights (sponza) still walk: entryTotal > 0 via the tail.
    float3 probeSum = float3(0.0f, 0.0f, 0.0f);
    float probeWeightSum = 0.0f;
    const uint entryTotal = fpLightCount + frame.probeEntries;
    bool tileFresh = useBaked && tileIdx != 0xffffffffu && tileIdx < (uint)MAX_FP_TILES
        && frame.probeTileFresh != 0u && entryTotal > 0u;
    if (tileFresh) {
        // Shared effective capacity (common.hlsli FpTileLightSlots): the
        // cull producer derives its row stride from the SAME clamp chain,
        // so both sides address the same rows whatever the configured
        // maxLightsPerTile. The old consumer-only clamp against
        // MAX_FP_PER_TILE (128) read wrong rows the moment the desc
        // exceeded the producer's sort capacity (32).
        uint perTile = FpTileLightSlots(fpMaxPerTile);
        uint stride = perTile + (uint)MAX_FP_PROBE_TILE_SLOTS;
        // Probes pack the dedicated tail slots (immune to light saturation
        // — a packed light budget must never flip specular to the global
        // fallback). counts packs the TRUE counts: lights low 16, probes
        // high 16.
        uint listCount = min(fpTileCounts.Get().counts[tileIdx] >> 16,
            (uint)MAX_FP_PROBE_TILE_SLOTS);
        [loop]
        for (uint s = 0; s < listCount; ++s) {
            uint li = fpTileIndices.Get().indices[tileIdx * stride + perTile + s];
            if (li >= entryTotal)
                continue;
            ForwardPlusLight L = fpLights.Get().lights[li];
            if (L.type != kForwardPlusProbe)
                continue; // direct light: the light loop owns it
            uint cubemapIdx = (uint)L.direction.y;
            if (cubemapIdx == 0xffffffffu)
                continue;
            float influenceRadius = max(L.range - L.direction.x, 0.0f);
            float fadeRadius = max(L.direction.x, 0.0f);
            float dist = length(worldPos - L.position);
            float weight = 0.0f;
            if (dist <= influenceRadius) {
                weight = 1.0f;
            } else if (fadeRadius > 0.0f && dist <= influenceRadius + fadeRadius) {
                weight = 1.0f - (dist - influenceRadius) / fadeRadius;
            }
            if (weight <= 0.0f)
                continue;
            // Depth-fitted parallax box: the baker's per-plane wall
            // scalars, packed as color.rgb = minus-plane distances and
            // (intensity, innerAngle, outerAngle) = plus-plane distances
            // (see forwardplus.h). All-zero = legacy row without a fit:
            // fall back to the symmetric influence cube.
            float3 dNeg = L.color.rgb;
            float3 dPos = float3(L.intensity, L.innerAngle, L.outerAngle);
            float3 pMin = L.position - dNeg;
            float3 pMax = L.position + dPos;
            if (dot(dNeg, dNeg) + dot(dPos, dPos) <= 1e-10f) {
                const float h = max(influenceRadius, 0.05f);
                pMin = L.position - h;
                pMax = L.position + h;
            }
            const float mips = max(L.direction.z, 1.0f);
            const float lod = clamp(roughness * (mips - 1.0f) + lodBias,
                0.0f, mips - 1.0f);

            // Box parallax per candidate: re-aim R at the probe's fitted
            // box, faded by its own weight (see ProbeSampleDir).
            float3 Rs = ProbeSampleDir(worldPos, R, L.position,
                pMin, pMax, weight);
            // Blend weight: fade weight^3 (the influence/fade ring) over
            // the INFLUENCE RADIUS SQUARED. The radius^2 breaks the
            // weight-1.0 TIES among the dense overlapping pockets toward
            // the WIDEST capture - the room-average look (the old top-2
            // tie-break, widest-first upload order, the user-validated
            // look). The tight pockets near occluders (a capture with a
            // banner filling a face at close range, e.g.) are exactly the
            // ones the tight fit produces - the wide probe's cleaner
            // room reflection outweighs them ~ (5/2.6)^2 = 3.7:1, without
            // losing continuity: every term varies smoothly (fade^3 hits
            // 0 at the coverage boundary; the radius is per-probe
            // constant), so no discrete candidate set exists anywhere.
            const float w3 = weight * weight * weight;
            const float wideW = w3 * influenceRadius * influenceRadius;
            probeSum += wideW * SampleTimedCubemap(cubemapIdx, L.cookieIndex,
                L.color.w, cubeSampler, Rs, lod);
            probeWeightSum += wideW;
            if (weight > bestWeight)
                bestWeight = weight;
        }
        if (probeWeightSum > 0.0f) {
            envCol = probeSum / probeWeightSum;
            foundProbe = true;
        }
    }

    if (!foundProbe && useBaked && frame.cubemapIndex != 0xffffffffu) {
        // Fallback to global cubemap. Roughness-aware LOD like the tile
        // path (the old sharp-only fetch sampled a single dark texel on
        // mid-rough metals instead of the blurred mean — streaky). The
        // mip count is queried from the texture itself (bakes always ship
        // full chains); clamped defensively for procedural fallbacks.
        TextureCube cubemap = cubemaps[NonUniformResourceIndex(frame.cubemapIndex)];
        uint fbW = 0u, fbH = 0u, fbLevels = 1u;
        cubemap.GetDimensions(0, fbW, fbH, fbLevels);
        float fbMips = max((float)fbLevels, 1.0f);
        float fbLod = clamp(roughness * (fbMips - 1.0f) + lodBias, 0.0f, fbMips - 1.0f);
        envCol = SampleTimedCubemap(frame.cubemapIndex, frame.cubemapNightIndex,
                                    frame.cubemapNightWeight, cubeSampler, R, fbLod);
        foundProbe = true;
        bestWeight = 1.0f;
    }

    if (!foundProbe) {
        // Fallback to analytic sky. ibl gates THIS path only (the baked
        // paths above carry their own intensity).
        if (ibl <= 0.0f)
            return float3(0.0f, 0.0f, 0.0f);
        float3 zenith = env.skyZenith.rgb;
        float3 horizon = env.skyHorizon.rgb;
        float3 groundCol = env.ground.rgb;
        float3 skyPart = lerp(horizon, zenith, pow(saturate(R.y), 1.5f));
        float3 gndPart = lerp(horizon, groundCol, saturate(-R.y * 2.0f));
        envCol = R.y >= 0.0f ? skyPart : gndPart;
        // A polished metal reflects radiance, including the bright alpine
        // ground. The diffuse lighting gradient alone misses both the sunlit
        // snow and the sky's scattering. Keep SSR and captured probes first.
        float mirror = saturate(metallic) * (1.0 - smoothstep(.10, .42, roughness));
        [branch]
        if (mirror > 0.0 && frame.weather.cloudUvScale > 0.0 && env.fogEndAndFlags.y > .5)
        {
            // A single optical column approximates the dome without its
            // view march or a second image of the analytic specular sun.
            float3 skyRay = normalize(float3(R.x, max(.035, R.y), R.z));
            float3 sky = AtmosphereAerial(0.0, skyRay * 80000.0, env.skyZenith,
                env.sunDirection.xyz, env.sunColor, frame.atmosphere,
                float4(1, 1, frame.airScale.zw), 1.0);
            sky = CloudLayers(sky, worldPos, skyRay, 1e8, frame.time, env, frame.weather);
            float3 bounce = groundCol * ibl;
            if (frame.weather.snowLine > 0.0)
            {
                float snow = smoothstep(-240.0, 380.0, worldPos.y - frame.weather.snowLine);
                float3 sun = env.sunColor.rgb * env.sunColor.w * saturate(env.sunDirection.y);
                float3 powder = float3(.76, .83, .94) * (sun * .31831 + zenith * ibl);
                bounce = lerp(bounce, powder, snow);
            }
            float3 reflected = lerp(bounce, sky, smoothstep(-.075, .075, R.y));
            envCol = lerp(envCol, reflected / max(ibl, 1e-5), mirror);
        }
    } else {
        // Baked cubemap: TRUE radiance x the cubemap panel intensity. The
        // capture stores physical units (no /skyIntensity at bake), so a
        // mirror reflecting a sun-lit wall matches looking at that wall
        // directly — the IBL slider never touches baked content.
        envCol *= max(frame.cubemapIntensity, 0.0f);
    }

    // Report coverage to the caller (the DDGI specular fallback keys on it).
    covered = foundProbe;

    // Debug views (UI): raw cubemap without Fresnel/roughness weighting,
    // or the probe blend weight as heat.
    if (cubeDbg == 1u && foundProbe) {
        return envCol;
    }
    if (cubeDbg == 2u) {
        float w = foundProbe ? bestWeight : 0.0f;
        return float3(w, 1.0f - abs(w - 0.5f) * 2.0f * 0.5f, 1.0f - w);
    }

    float gloss = 1.0f - clamp(roughness, 0.0f, 1.0f);
    if (foundProbe)
        return envCol * F * EnvSpecFade(gloss, metallic);
    return envCol * ibl * F * EnvSpecFade(gloss, metallic);
}

// Specular-visibility proxy from the baked GI (Lagarde-style occlusion):
// the pixel's baked irradiance vs the UNOCCCLUDED sun+sky reference in
// the same transport units approximates how much environment the surface
// can actually see. Without it, shaded metals under roofs mirror the full
// sunlit courtyard from the probe capture ("crazy luminous" gold trim) —
// geometry they cannot see through. giScale normalizes the UI GI-intensity
// multiplier back out of the baked term. Surfaces with no baked source
// keep 1 (callers decide).
//
// The ratio's ZERO is a fit artifact, not enclosure: the 9-lobe
// white-world SG fit at a brick under-represents the horizontal band a
// vertical open-air surface sees (the sponza banner gold — metallic ~1,
// rough ~0.5, hanging in the open nave, probes covering it with proper
// bright captures — evaluates e(N) ~ 0 against a sky-dominated refL),
// and envVis 0 zeroes the cubemap env spec, a metal's ONLY ambient
// light (kD = 1 - metallic -> 0): "dark gold even when getting proper
// contribution from cubemaps". Floor the factor, TAPERED BY ROUGHNESS:
// a broad lobe smears across occlusion gaps (the hemispherical ratio
// overestimates enclosure for it — Lagarde's exponent makes the same
// argument from the other side), while a sharp lobe needs real
// visibility (the under-roof "crazy luminous" gold trim stays
// data-driven at smooth — the floor dies below rough 0, exactly where
// the mirror-flash artifact lived). Linear taper to 0.35 at rough 0.5.
float SpecularOcclusionFromGI(float3 bakedE, float giScale, float3 N,
    EnvironmentFrameData env, float roughness)
{
    const float3 kLum = float3(0.2126, 0.7152, 0.0722);
    const float3 e = bakedE * (1.0 / max(giScale, 1e-4));
    // Unoccluded reference: direct sun (when N faces it) + sky hemisphere,
    // rebuilt in the bake's transport units from the env block
    // (sunIntensity rides sunColor.w, skyIntensity skyZenith.w).
    float3 sunDir = normalize(env.sunDirection.xyz + 1e-9);
    float ndl = max(dot(N, sunDir), 0.0);
    float3 sunE = env.sunColor.rgb * max(env.sunColor.w, 0.0) * ndl;
    float3 skyMean = (env.skyZenith.rgb + env.skyHorizon.rgb + env.ground.rgb) / 3.0;
    float3 skyE = skyMean * max(env.skyZenith.w, 0.0) * 0.5;
    const float refL = max(dot(sunE + skyE, kLum), 1e-3);
    const float occ = saturate(dot(e, kLum) / refL);
    const float roughFloor = saturate(roughness / 0.5f) * 0.35f;
    return saturate(max(occ, roughFloor));
}

// Distance fog factor in 0..1 from view depth (linear eye depth, metres),
// world Y, and the packed env block. fogMode: 0 off, 1 exp2, 2 linear.
// Height falloff (fogDensityHeight.z > 0) fades fog above fogHeight.
float ComputeFogFactor(float viewDepth, float worldY, EnvironmentFrameData env)
{
    float fogMode = env.fogEndAndFlags.z;
    if (fogMode < 0.5f)
        return 0.0f;
    float f = 0.0f;
    if (fogMode < 1.5f)
    {
        float d = max(env.fogDensityHeight.x, 0.0f);
        float x = d * max(viewDepth, 0.0f);
        f = 1.0f - exp(-x * x);
    }
    else
    {
        float s = env.fogDensityHeight.w;
        float e = max(env.fogEndAndFlags.x, s + 1e-4f);
        f = saturate((max(viewDepth, 0.0f) - s) / (e - s));
    }
    float falloff = env.fogDensityHeight.z;
    if (falloff > 0.0f)
    {
        float h = env.fogDensityHeight.y;
        float hf = exp(-max(worldY - h, 0.0f) * falloff);
        f *= hf;
    }
    return saturate(f);
}

// ---------------------------------------------------------------------------
// The 64 m cells index candidate boxes. Evaluate their actual 3D falloff
// at the camera, surface or fog segment. Record zero is the base look.
struct EnvZoneLook
{
    float3 skyTint;
    float ambientI;
    float3 fogColor;
    float fogDensity;
    float volumetrics;        // ratio over the pass base (0 = off, 1 = base)
    float volumetricDensity;  // absolute extinction (1/m)
    float2 heightProfile;     // base Y and falloff, zero falloff inherits
};

// Unpacks one tile record into the blendable look (records[0] = base).
void EnvTileUnpack(EnvTileRecord r, out EnvZoneLook z)
{
    z.skyTint = r.sky.rgb;
    z.ambientI = r.sky.a;
    z.fogColor = r.fog.rgb;
    z.fogDensity = r.fog.a;
    z.volumetrics = r.vol.x;
    z.volumetricDensity = r.vol.y;
    z.heightProfile = r.vol.zw;
}

// Exact authored OBB falloff: mirror of smvk::envzones::EnvZoneFalloff.
// Tile membership is only a conservative broadphase, never the winner.
float EnvShapeFalloff(EnvZoneShape s, float3 p)
{
    const float4 p4 = float4(p, 1.0);
    const float3 local = float3(dot(s.worldToLocal[0], p4),
                                dot(s.worldToLocal[1], p4),
                                dot(s.worldToLocal[2], p4));
    const float3 half = asfloat(s.halfAndMask.xyz);
    float dist2 = 0.0;
    [unroll] for (uint a = 0; a < 3; ++a) {
        const float h = half[a];
        const uint mask = s.halfAndMask.w;
        const bool negFace = (mask & (1u << (2u * a))) != 0u;
        const bool posFace = (mask & (2u << (2u * a))) != 0u;
        const bool flat = isfinite(h) && !(h > 0.0);
        if (flat && !negFace && !posFace) return 0.0;
        const bool negInf = !isfinite(h) || negFace || (flat && (negFace || posFace));
        const bool posInf = !isfinite(h) || posFace || (flat && (negFace || posFace));
        const float scale = (isfinite(h) && h > 0.0) ? h : 1.0;
        if (!negInf && local[a] < -1.0) {
            const float d = (-1.0 - local[a]) * scale;
            dist2 += d*d;
        }
        if (!posInf && local[a] > 1.0) {
            const float d = (local[a] - 1.0) * scale;
            dist2 += d*d;
        }
    }
    if (!(dist2 > 0.0)) return 1.0;
    const float radius = max(s.shape.z, 0.0);
    if (!(radius > 0.0)) return 0.0;
    const float t = saturate(sqrt(dist2) / radius);
    return 1.0 - t*t*(3.0 - 2.0*t);
}

// Cache only immutable lookup metadata, never the position-dependent
// winning zone or falloff. One cache belongs to one ray/view.
struct EnvZoneMarchCache
{
    bool live;
    int2 cell;
    uint firstCandidate;
    uint candidateCount;
};

void EnvZoneResolveCell(float3 p, FrameUniforms frame,
    inout EnvZoneMarchCache cache)
{
    int2 cell = int2(floor((p.xz -
        float2(frame.envTileMinX, frame.envTileMinZ)) / 64.0));
    const bool inside = all(cell >= int2(0,0)) &&
        all(cell < int2(frame.envTileDimX, frame.envTileDimZ));
    // All out-of-grid samples use the same far shortlist.
    if (!inside) cell = int2(0x7fffffff, 0x7fffffff);
    if (cache.live && all(cache.cell == cell))
        return;

    cache.live = true;
    cache.cell = cell;
    cache.firstCandidate = 0u;
    cache.candidateCount = 0u;
    if (!inside) return;

    const uint2 tile = uint2(cell);
    const uint rootWidth = (frame.envTileDimX + 3u) / 4u;
    const uint rootIndex = (tile.y / 4u) * rootWidth + (tile.x / 4u);
    const uint page = GPU_PTR(uint)(
        frame.envTilePageTable + uint64_t(rootIndex) * 4u).Get();
    if (page == 0xffffffffu) return;
    const uint localCell = (tile.y & 3u) * 4u + (tile.x & 3u);
    const EnvTileCell c = GPU_PTR(EnvTileCell)(
        frame.envTileCells +
        (uint64_t(page) * 16u + uint64_t(localCell)) * 32u).Get();
    cache.firstCandidate = c.firstCandidate;
    cache.candidateCount = c.candidateCount;
}

bool EnvZoneSegment(float3 p, FrameUniforms frame,
    inout EnvZoneMarchCache cache, out float weight, out EnvZoneLook z)
{
    weight = 0.0;
    z.skyTint = float3(1,1,1);
    z.ambientI = 0;
    z.fogColor = float3(0,0,0);
    z.fogDensity = 0;
    z.volumetrics = 1;
    z.volumetricDensity = 0;
    z.heightProfile = 0;
    const uint n = frame.envZoneCount;
    if (n == 0u || (frame.envZoneFlags & 1u) == 0u)
        return false;
    uint rec = 0u;
    float w = 1.0;
    EnvZoneResolveCell(p, frame, cache);
    const bool detailedResident = cache.candidateCount > 0u;
    if (detailedResident) {
        [loop]
        for (uint i = 0; i < cache.candidateCount; ++i) {
            const uint id = GPU_PTR(uint)(
                frame.envTileIndices + uint64_t(cache.firstCandidate + i) * 4u).Get();
            if (id >= n) continue;
            const EnvZoneShape shape = GPU_PTR(EnvZoneShape)(
                frame.envTileShapes + uint64_t(id) * 144u).Get();
            const float influence = saturate(shape.shape.y) * EnvShapeFalloff(shape, p);
            if (!(influence > 0.0)) continue;
            rec = id;
            w = influence;
            break;
        }
    }
    if (!detailedResident) {
        // The far tier never rasterizes a look or its weight. Evaluate
        // only a small always-resident priority-ordered shortlist of
        // large/unbounded authored OBBs. Base record 0 participates in
        // that order, so a higher-priority base cannot be overridden.
        // A detailed resident cell always takes precedence over this
        // fallback (its full candidate list includes all local zones).
        [loop]
        for (uint i = 0u; i < frame.envTileFarCount; ++i) {
            const uint id = GPU_PTR(uint)(
                frame.envTileFarIndices + uint64_t(i) * 4u).Get();
            if (id >= n) continue;
            const EnvZoneShape shape = GPU_PTR(EnvZoneShape)(
                frame.envTileShapes + uint64_t(id) * 144u).Get();
            const float influence = saturate(shape.shape.y) *
                EnvShapeFalloff(shape, p);
            if (!(influence > 0.0)) continue;
            rec = id;
            w = influence;
            break;
        }
    }
    const EnvTileRecord r = GPU_PTR(EnvTileRecord)(
        frame.envZones + uint64_t(rec) * 48u).Get();
    EnvTileUnpack(r, z);
    weight = w;
    return w > 0.0;
}

// Surface shading has no previous segment; use the same exact lookup.
bool EnvZoneAt(float3 p, FrameUniforms frame, out float weight,
    out EnvZoneLook z)
{
    EnvZoneMarchCache cache = (EnvZoneMarchCache)0;
    return EnvZoneSegment(p, frame, cache, weight, z);
}

// Evaluate once per sky/water vertex, never per sky pixel. The sun
// remains global. Surface lighting resolves its own position separately.
float3 EnvCameraSky(FrameUniforms frame, out float3 fogColor)
{
    fogColor = frame.env.fogColor.rgb;
    EnvZoneLook look;
    float w;
    if (frame.envZoneCount <= 1u || !EnvZoneAt(frame.cameraPos.xyz, frame, w, look))
        return 1.0;
    fogColor = lerp(fogColor, look.fogColor, w);
    float base = frame.env.skyZenith.w;
    float ratio = base > 0.0 ? max(look.ambientI, 0.0) / base : 1.0;
    return lerp(1.0.xxx, look.skyTint * ratio, w);
}

// Zone-tinted + zone-intensity ambient irradiance for N (the
// EvaluateIrradiance shape with the zone's skyTint applied to the env
// colors and its ambientI scaling the result). Honors the IBL flag like
// the plain path. The caller lerps with the base EvaluateIrradiance by
// EnvZoneAt's weight.
float3 EnvZoneIrradiance(EnvZoneLook z, float3 N, EnvironmentFrameData env)
{
    const float ibl = max(z.ambientI, 0.0) * env.fogEndAndFlags.w;
    if (ibl <= 0.0)
        return float3(0.0, 0.0, 0.0);
    const float exponent = max(env.skyHorizon.w, 0.01);
    const float up = saturate(N.y);
    const float dn = saturate(-N.y);
    const float3 zenith = env.skyZenith.rgb * z.skyTint;
    const float3 horizon = env.skyHorizon.rgb * z.skyTint;
    const float3 groundCol = env.ground.rgb * z.skyTint;
    const float3 skyPart = lerp(horizon, zenith, pow(up, exponent));
    const float3 gndPart = lerp(horizon, groundCol, saturate(dn * 1.5));
    const float3 hemi = lerp(gndPart, skyPart, saturate(N.y * 0.5 + 0.5));
    return hemi * ibl;
}

// Zone fog color (HDR) + density; the fog INTENSITY stays global
// (env.fogColor.w). The caller lerps with the base by the zone weight.
void EnvZoneFog(EnvZoneLook z, FrameUniforms frame,
    out float3 fogHdr, out float fogDensity)
{
    fogHdr = z.fogColor * frame.env.fogColor.w;
    fogDensity = max(z.fogDensity, 0.0) * frame.airScale.x;
}

// Exp2 fog factor with an EXPLICIT density (the zone-blended density -
// ComputeFogFactor reads the env's). Same mode/height logic.
float ComputeFogFactorDensity(float viewDepth, float worldY,
    EnvironmentFrameData env, float density)
{
    float fogMode = env.fogEndAndFlags.z;
    if (fogMode < 0.5f)
        return 0.0f;
    float f = 0.0f;
    if (fogMode < 1.5f)
    {
        float d = max(density, 0.0f);
        float x = d * max(viewDepth, 0.0f);
        f = 1.0f - exp(-x * x);
    }
    else
    {
        float s = env.fogDensityHeight.w;
        float e = max(env.fogEndAndFlags.x, s + 1e-4f);
        f = saturate((max(viewDepth, 0.0f) - s) / (e - s));
    }
    float falloff = env.fogDensityHeight.z;
    if (falloff > 0.0f)
    {
        float h = env.fogDensityHeight.y;
        float hf = exp(-max(worldY - h, 0.0f) * falloff);
        f *= hf;
    }
    return saturate(f);
}

// Resolve the same ambient and analytic fallback for procedural ground,
// its vegetation, placed shells and water. The volumetric tier leaves
// fogMode off here and integrates along the ray once during composition.
float3 EnvSurfaceLighting(float3 position, float3 normal, FrameUniforms frame,
                          out float3 fogHdr, out float fogDensity)
{
    EnvironmentFrameData env = frame.env;
    float3 sky = EvaluateIrradiance(normal, env);
    fogHdr = env.fogColor.rgb * env.fogColor.w;
    fogDensity = env.fogDensityHeight.x;
    EnvZoneLook look;
    float weight;
    if (frame.envZoneCount > 1u && EnvZoneAt(position, frame, weight, look))
    {
        sky = lerp(sky, EnvZoneIrradiance(look, normal, env), weight);
        float3 localFog;
        float localDensity;
        EnvZoneFog(look, frame, localFog, localDensity);
        fogHdr = lerp(fogHdr, localFog, weight);
        fogDensity = lerp(fogDensity, localDensity, weight);
    }
    return sky;
}

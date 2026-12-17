// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// GI volumes (Engine/GI/cubemap_volume.h): shaped local probe
// grids cooked by sparse cubemap-reprojection bakes, blended over the
// world field by ordered priority compositing.
//
// Blend model (TPP/HZD/BO3 lineage — volumes blend, grids never
// cross-interpolate):
//
//   E = SampleGlobalOctree(P, N)      // or the sky fallback
//   for (v : volumesSortedLowToHighPriority)
//       E = lerp(E, SampleVolume(v, P, N), v.Weight(P))
//
// Per-face fades make a doorway transition gradual while walls stay
// tight (FOX innerScales): the weight is the MIN over planes of a
// smoothstep across the plane (nearest face dominates, so a wide
// doorway fade survives next to a tight floor).
//
// COMPOSITING DIRECTION (perf): the ordered chain is evaluated
// HIGH->LOW priority with transmittance factors instead of the
// lerp chain low->high — algebraically the same blend,
//
//   E = sum_v irr(V_v) * w_v * PI_{u>v}(1-w_u)  +  base * PI_v(1-w_v)
//
// but a volume with weight 1 (deep inside every fade) zeroes the
// transmittance and the walk BREAKS before the world-field gather:
// the deep-inside pixel pays its 7 texture taps and nothing else. The
// old form ran a full per-pixel pre-scan of every volume's planes
// hunting a weight==1 "full owner", then the blend pass walked the
// volumes AGAIN (plus the octree for every non-owner pixel) — the
// profiler showed the bookkeeping outcosting the 3D texture fetches.
// Irradiance / specular / the fog mean are all linear in the lobe
// amplitudes, so accumulating blended AMPS and evaluating the lobe
// math once per pixel matches the per-volume lerps exactly.
//
// Runtime per volume: 7 hardware-trilinear RGBA16F 3D reads through the
// bindless volumeTextures mirror (samplers[2] = linear clamp) — the
// same GPU layout and unpack as the regular grids (SgRegularUnpack).
//
// GPU data (sg_lightmap_types.hlsli): fixed 16 B per plane legacy
// ramp ABI. GI bake IO now zeros historical fades; the packed ramp is
// therefore a near-step at the geometric plane. Only its binary
// midpoint decision is used; there is no arbitrary box-face blend.
//
//// GI FADE RETIREMENT (2026-11): the authored face fades were an old
// dense-probe blending trick. Regions now express hard ownership; a
// doorway's light transfer must be encoded by sky visibility/probe data,
// not by a distance-to-OBB ramp. The packed plane ABI is retained for
// existing .givolume files; its normalized ramp midpoint represents the
// plane for symmetric or zero fades. Re-bake legacy asymmetric fades
// when migrating, since their midpoint differs from the geometric hull.
// The hull AABB and tile mask remain broad-phase only.
// §1.2 (docs/gi_volume_perf_investigation.md): the plane pool is PER SET.
// The core takes the pool explicitly so A walks read giVolumes and B walks
// read giVolumesB — the previous single helper always read the A pool,
// evaluating B volumes against A planes whenever the two pools differ.
// Keep tile-mask semantics unchanged: A's mask never culls B.
float SgGiVolumeWeightInPool(GPU_PTR(FrameUniforms) frame, GiVolumeGpu v, float3 pos,
    GPU_PTR_READ(GiVolumesBuffer) pool)
{
    // Broad-phase: the fade-expanded hull AABB (the CPU packer grew the
    // generous Bounds() box by the widest outsideFade per axis — a
    // superset of the weight>0 region, so a reject here is always exact).
    if (any(pos < v.aabbMin.xyz) || any(pos > v.aabbMax.xyz))
        return 0.0;
    const uint count = min(v.planeCountBase.x, (uint)SG_GI_VOLUME_MAX_PLANES);
    if (count == 0u)
        return 0.0;
    [loop]
    for (uint i = 0; i < count; ++i)
    {
        // Keep the packed 16-byte plane ABI, but use only the binary
        // half-space decision. No cubic smoothstep or outside bleed.
        const float4 p =
            pool.Get().planes[v.planeCountBase.y + i].weightEquation;
        if (dot(p.xyz, pos) + p.w < 0.5)
            return 0.0;
    }
    return 1.0;
}

// Set-specific wrappers (§1.2): the A pool for the A walks, the B pool for
// the B walks. Call sites must pick the wrapper matching the volume's set.
float SgGiVolumeWeight(GPU_PTR(FrameUniforms) frame, GiVolumeGpu v, float3 pos)
{
    return SgGiVolumeWeightInPool(frame, v, pos, frame.Get().giVolumes);
}
float SgGiVolumeWeightB(GPU_PTR(FrameUniforms) frame, GiVolumeGpu v, float3 pos)
{
    return SgGiVolumeWeightInPool(frame, v, pos, frame.Get().giVolumesB);
}

// Per-tile volume bitmask for a pixel (see GiVolumeTileMaskBuffer).
// Returns the all-volumes mask when no tile cull refreshed the masks
// for this view/frame (giVolumeTileCountX == 0 — the app publishes address
// + grid together, zeros together) or the pixel lands outside the tile
// grid: the mask is only ever allowed to NARROW the candidate set
// (correctness lives in the per-pixel AABB + plane tests of
// SgGiVolumeWeight), never invent or drop volumes on its own.
uint SgGiVolumeTileMask(GPU_PTR(FrameUniforms) frame, float2 pix)
{
    const uint volCount = min(frame.Get().giVolumeCount, (uint)SG_GI_VOLUME_MAX);
    const uint all = (1u << volCount) - 1u; // volCount <= 8 -> fits
    if (frame.Get().giVolumeTileCountX == 0u)
        return all;
    const uint ts = max(frame.Get().giVolumeTileSize, 1u);
    const uint tx = (uint)(pix.x / (float)ts);
    if (tx >= frame.Get().giVolumeTileCountX)
        return all;
    const uint ty = (uint)(pix.y / (float)ts);
    const uint tileIdx = ty * frame.Get().giVolumeTileCountX + tx;
    if (tileIdx >= (uint)MAX_FP_TILES)
        return all;
    return frame.Get().giVolumeTileMasks.Get().masks[tileIdx] & all;
}

// ---- Through-wall rejection (the visibility bake) ----
// The dense-grid rebirth of the retired .sggi octree's per-probe
// 6-axis wall-awareness (SgGiVisibilityFactor): each cell corner's 6
// obstacle distances (spacing units, [0, 15] full-scale unorm8 —
// PackGpuVisLayers) gate that corner's tap by the tap OFFSET projected
// on each axis. dist 0 = BLOCKED (the probe is inside solid).
// Per-axis product — the CPU twin is GiVolume::Sample; the bake's
// same-side gate (sameSide, source-only) uses a paired threshold.
float SgGiVolumeVisAxis(float along, float dist)
{
    // HYBRID REACH (the black-shadow fix): proportional for large
    // dist (tight isolation), floor-clamped for small dist (wall-
    // pixel coverage). The pure proportional (dist * 1.5) went to
    // ~zero for near-surface probes — wall-adjacent pixels lost
    // their nearest probes (all 8 corners rejected, wSum < the
    // threshold, amps = 0) and rendered as hard black shadows
    // along walls (the sponza report: one-sided, the side whose
    // cell corners were mostly inside the wall or near-surface).
    // The floor (max(dist * 1.5, 0.5)) ensures near-surface probes
    // always reach at least 0.5 spacing units (0.25 m at 0.5 m
    // spacing) — enough for same-side wall pixels to read them.
    // The minimum reach can bleed across thin walls: a tap exactly at
    // the reach boundary still has full weight. Widening the falloff
    // avoids lattice-aligned dark cliffs at the cost of a larger
    // partially-visible region; compare thin-wall leakage in captures.
    // Near-surface probes ramp over at least 0.45 spacing units.
    const float reach = max(dist * 1.5, 0.5);
    if (along > reach)
        return max(0.0, 1.0 - (along - reach) / max(0.5 * dist, 0.45));
    return 1.0;
}

float SgGiVolumeVisFactor(float3 dRel, float4 visA, float4 visB)
{
    // visA = +x,-x,+y,-y; visB = +z,-z (the .zw tail is the flag pool).
    // dRel is the tap offset in SPACING UNITS (pos - corner, /spacing).
    const float kFull = 15.0;
    float w = 1.0;
    w *= SgGiVolumeVisAxis(+dRel.x, visA.x * kFull);
    w *= SgGiVolumeVisAxis(-dRel.x, visA.y * kFull);
    w *= SgGiVolumeVisAxis(+dRel.y, visA.z * kFull);
    w *= SgGiVolumeVisAxis(-dRel.y, visA.w * kFull);
    w *= SgGiVolumeVisAxis(+dRel.z, visB.x * kFull);
    w *= SgGiVolumeVisAxis(-dRel.z, visB.y * kFull);
    return w;
}

// ---- Debug: the nearest probe's minimum axis distance ----
// The coplanarity check for the splotchy-field diagnosis: for a pixel's
// cell in the given volume, the base corner's minimum of the 6 stored
// obstacle distances (spacing units). Dark = the probe is very close
// to a surface in at least one axis (coplanar / inside geometry — the
// rejection ramp is active); bright = the probe is in open space (the
// cap = fully open). Clusters of dark probes near surfaces are the
// ones whose rejection modifies the blend — the splotchiness source.
// Returns the min distance normalized to [0, 1] over the BAKE CAP
// (2.5 m / spacing — the default visibilityMaxDistance), not the
// storage full-scale (15 units). The storage quantizes over [0,15]
// but the bake only writes up to the cap, so normalizing by 15
// under-reports: a fully open probe (cap = 2.5 m = 5 units at 0.5 m
// spacing) reads as 5/15 = 0.33 — nearly yellow instead of green.
// Normalizing by the cap (2.5 m / spacing) puts fully open at 1.0
// (green) and near-surface at proportionally smaller values.
// NOTE: this assumes the DEFAULT bake cap (2.5 m). A volume baked
// with a non-default GiVolumeBakeConfig::visibilityMaxDistance will
// show a slightly mis-scaled ramp (open probes at < 1.0). The
// correct fix is storing the baked cap in the volume metadata —
// a format change deferred until it matters (no current content
// uses a non-default cap).
float SgGiVolumeDebugProbeDistance(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos)
{
    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    const uint visSlotA = frame.Get().giVolumeVisLayers[vol * 2u];
    const uint visSlotB = frame.Get().giVolumeVisLayers[vol * 2u + 1u];
    if (visSlotA == 0xffffffffu || visSlotB == 0xffffffffu)
        return 1.0; // no vis data (the pre-visibility behavior)
    const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
    const float3 rel = uvw * dims;
    const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
    const float4 visA = volumeTextures[visSlotA].Load(int4(b, 0));
    const float4 visB = volumeTextures[visSlotB].Load(int4(b, 0));
    const float kFull = 15.0;
    // The storage quantizes over [0, kFull]; the bake cap (2.5 m)
    // determines what "fully open" means in spacing units.
    // Reconstruct the spacing from the packed lattice transform:
    // uvwScale = 1 / (spacing * dims), so spacing = 1 / (uvwScale * dims).
    const float spacingApprox =
        1.0 / (v.uvwScale.x * dims.x);
    const float kCapUnits = 2.5 / max(spacingApprox, 0.01); // cap in spacing units
    const float d0 = visA.x * kFull;
    const float d1 = visA.y * kFull;
    const float d2 = visA.z * kFull;
    const float d3 = visA.w * kFull;
    const float d4 = visB.x * kFull;
    const float d5 = visB.y * kFull;
    const float mn = min(min(min(d0, d1), min(d2, d3)), min(d4, d5));
    return saturate(mn / max(kCapUnits, 0.1));
}

// Diagnostic: pre-normalization sum of the eight trilinear corner
// weights after visibility rejection. The production weighted sampler
// returns black when this is <= 1e-4. A clean cell (or missing visibility
// data) has the ordinary trilinear sum of 1. This is intentionally
// debug-only: the normal GI path does not do a second visibility walk.
float SgGiVolumeDebugWeightSum(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos)
{
    const uint visSlotA = frame.Get().giVolumeVisLayers[vol * 2u];
    const uint visSlotB = frame.Get().giVolumeVisLayers[vol * 2u + 1u];
    if (visSlotA == 0xffffffffu || visSlotB == 0xffffffffu)
        return 1.0;

    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
    if (any(dims < 2.0))
        return 1.0;
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    const float3 rel = uvw * dims;
    const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
    if (volumeTextures[visSlotB].Load(int4(b, 0)).z >= 0.5)
        return 1.0;

    const float3 f = saturate(rel - 0.5 - float3(b));
    float wSum = 0.0;
    [unroll]
    for (uint corner = 0; corner < 8; ++corner)
    {
        const int3 cc = b + int3((corner & 1u) != 0u ? 1 : 0,
            (corner & 2u) != 0u ? 1 : 0, (corner & 4u) != 0u ? 1 : 0);
        const float3 dRel = rel - (float3(cc) + 0.5);
        const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
        const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
        const float visibility = SgGiVolumeVisFactor(dRel, visA, visB);
        const float3 t3 = float3((corner & 1u) != 0u ? f.x : 1.0 - f.x,
            (corner & 2u) != 0u ? f.y : 1.0 - f.y,
            (corner & 4u) != 0u ? f.z : 1.0 - f.z);
        wSum += visibility * (t3.x * t3.y * t3.z);
    }
    return saturate(wSum);
}

// Relative weight-redistribution diagnostic (docs/gi_volume_perf_investigation.md):
// D = 1/2 sum |q_i - t_i| where q_i = (t_i v_i)/sum_j(t_j v_j) is the
// visibility-normalized contribution and t_i the ordinary trilinear weight.
// Unlike wSum, this measures how much the visibility filter CHANGES the
// contributing probe mixture even when the total weight is ~1 (two probes
// whose relative weights flip from 0.5/0.5 to 0.9/0.1 leave wSum ~1 but
// move D far from 0). 0 = the filter is a no-op; 1 = full redistribution.
// No vis data / a clean cell = 0 (the fast path runs, no filter at all).
float SgGiVolumeDebugRedistribution(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos)
{
    const uint visSlotA = frame.Get().giVolumeVisLayers[vol * 2u];
    const uint visSlotB = frame.Get().giVolumeVisLayers[vol * 2u + 1u];
    if (visSlotA == 0xffffffffu || visSlotB == 0xffffffffu)
        return 0.0;

    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
    if (any(dims < 2.0))
        return 0.0;
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    const float3 rel = uvw * dims;
    const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
    if (volumeTextures[visSlotB].Load(int4(b, 0)).z >= 0.5)
        return 0.0; // clean cell: the fast path, no filter

    const float3 f = saturate(rel - 0.5 - float3(b));
    float t[8];
    float wv[8];
    float wSum = 0.0;
    [unroll]
    for (uint c = 0; c < 8; ++c)
    {
        const int3 cc = b + int3((c & 1u) != 0u ? 1 : 0,
            (c & 2u) != 0u ? 1 : 0, (c & 4u) != 0u ? 1 : 0);
        const float3 dRel = rel - (float3(cc) + 0.5);
        const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
        const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
        wv[c] = SgGiVolumeVisFactor(dRel, visA, visB);
        const float3 t3 = float3((c & 1u) != 0u ? f.x : 1.0 - f.x,
            (c & 2u) != 0u ? f.y : 1.0 - f.y, (c & 4u) != 0u ? f.z : 1.0 - f.z);
        t[c] = t3.x * t3.y * t3.z;
        wSum += wv[c] * t[c];
    }
    if (wSum <= 1e-4)
        return 0.0;
    float dSum = 0.0;
    [unroll]
    for (uint c = 0; c < 8; ++c)
        dSum += abs(wv[c] * t[c] / wSum - t[c]);
    return 0.5 * dSum;
}

// Dilated-probe COVERAGE diagnostic (docs/gi_volume_roof_lattice.md):
// W_dilated = (Σ t_i * I_dilated,i) / (Σ t_i), the interpolation-weighted
// fraction of irradiance contributed by DILATED probes. Uses the SAME
// eight-corner ORDINARY trilinear weights as the raw-SG view (mode 5) and
// NO visibility rejection (Σ t_i = 1), so it measures the bake-stage
// population's share of the raw interpolated field directly. Reads the
// debug R8 classification volume (giVolumeClassSlots; 0 = traced,
// ~0.5 = dilated, 1 = unfilled). UINT32_MAX slot = no classification
// volume loaded -> 0.0.
float SgGiVolumeDebugDilatedCoverage(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos)
{
    const uint classSlot = frame.Get().giVolumeClassSlots[vol];
    if (classSlot == 0xffffffffu)
        return 0.0;
    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
    if (any(dims < 2.0))
        return 0.0;
    const float3 rel = uvw * dims;
    const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
    const float3 f = saturate(rel - 0.5 - float3(b));
    float wDilated = 0.0;
    [unroll]
    for (uint c = 0; c < 8; ++c)
    {
        const int3 cc = b + int3((c & 1u) != 0u ? 1 : 0,
            (c & 2u) != 0u ? 1 : 0, (c & 4u) != 0u ? 1 : 0);
        // R8_UNorm reads 0 (traced), ~127/255 (dilated), 255/255 (unfilled).
        const float cls = volumeTextures[classSlot].Load(int4(cc, 0)).r;
        const float isDilated = (cls >= 0.25 && cls < 0.75) ? 1.0 : 0.0;
        const float3 t3 = float3((c & 1u) != 0u ? f.x : 1.0 - f.x,
            (c & 2u) != 0u ? f.y : 1.0 - f.y, (c & 4u) != 0u ? f.z : 1.0 - f.z);
        wDilated += isDilated * (t3.x * t3.y * t3.z);
    }
    return wDilated; // Σ t_i = 1 over the 8 corners
}

// Samples one volume's dense grid at world pos. Two paths:
//  - FAST (the common cell): the bake's per-voxel clean flag
//    (visB.b, point-fetched at the cell's base corner) proves every
//    corner of this cell sees every in-cell point — no tap can reject,
//    so the plain 7-fetch hardware trilerp below IS the
//    visibility-weighted blend. Absent vis layers (a pre-visibility
//    bake / a failed vis upload) also take this path — the
//    no-rejection contract, exactly the old behavior.
//  - WEIGHTED (cells near geometry): the 8 corners each weighted by
//    VisFactor(offset, that corner's distances) x the trilerp weight,
//    renormalized; surviving corners fetch their 7 lobe layers
//    point-sampled. ~72 loads in the wall band only — the clean cells
//    around it stay at 8.
// uvw = saturate(pos * uvwScale + uvwBias) — the CPU packed the
// lattice transform; the grid dims ride the header's spare w slots
// (dims.x = uvwScale.w, dims.y = uvwBias.w, dims.z = aabbMax.w) so the
// lattice-space math below needs no extra fields. The layer index
// rides a wave-UNIFORM loop counter (never a per-pixel value), so the
// plain bindless index keeps the descriptor fetch scalar — no
// NonUniformResourceIndex divergence on the taps.
void SgGiVolumeSample(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos,
    out float3 amps[SG_GI_LOBES])
{
    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);

    // Weighted-path telemetry (TOURMALINE_GI_STATS=1): one invocation
    // per call; the weighted branch adds the surviving-corner histogram.
    // giStatsCompile (SPEC_GI_STATS) folds this WHOLE block out in the
    // normal/timing build — the uninstrumented shader is bit-identical.
    const bool giStats = (giStatsCompile != 0u) && (frame.Get().giVolumeStatsEnabled != 0u);
    if (giStats)
        InterlockedAdd(frame.Get().giVolumeStats.Get().totalCalls, 1u);

    // ---- the cell + the clean-flag fast path ----
    const uint visSlotB = frame.Get().giVolumeVisLayers[vol * 2u + 1u];
    if (visSlotB != 0xffffffffu)
    {
        // Lattice coords: rel = uvw * dims, the voxel-center
        // convention (texel c's center at uvw (c+0.5)/dims); the
        // sample's cell = [b, b+1]^3, b = floor(rel - 0.5) clamped to
        // dims-2; f = the in-cell fraction (the trilerp weights).
        const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
        const float3 rel = uvw * dims;
        const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
        // The forward cell's clean bit rides voxel b's visB.b channel
        // (Load = OpImageFetch, the exact-texel read the vis math
        // needs — no sampler filtering; DXC's Texture3D Load takes an
        // int4 = xyz + the mip slot 0).
        if (volumeTextures[visSlotB].Load(int4(b, 0)).z < 0.5)
        {
            const uint visSlotA = frame.Get().giVolumeVisLayers[vol * 2u];
            const float3 f = saturate(rel - 0.5 - float3(b));
            float3 acc[SG_GI_LOBES] = { float3(0, 0, 0), float3(0, 0, 0),
                float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0),
                float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0),
                float3(0, 0, 0) };
            float wSum = 0.0;
            uint surviving = 0u;
            [unroll]
            for (uint c = 0; c < 8; ++c)
            {
                const int3 cc = int3(b) + int3(c & 1 ? 1 : 0,
                    c & 2 ? 1 : 0, c & 4 ? 1 : 0);
                const float3 dRel = rel - (float3(cc) + 0.5);
                const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
                const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
                const float wv = SgGiVolumeVisFactor(dRel, visA, visB);
                const float wvEff = wv;
                const float3 t3 = float3(c & 1 ? f.x : 1.0 - f.x,
                    c & 2 ? f.y : 1.0 - f.y, c & 4 ? f.z : 1.0 - f.z);
                const float wt = wvEff * (t3.x * t3.y * t3.z);
                if (wt <= 0.0)
                    continue;
                ++surviving;
                float3 corner[SG_GI_LOBES];
                if (giCoeffConstCompile != 0u)
                {
                    // Constant-coefficient diagnostic (SPEC_GI_COEFF_CONST):
                    // floor the coefficient-fetch cost — the visibility walk
                    // above still runs, only the 9 BC6H lobe reads drop to a
                    // constant. The SG evaluation below stays intact.
                    [unroll]
                    for (uint l = 0; l < SG_GI_LOBES; ++l)
                        corner[l] = float3(0.5, 0.5, 0.5);
                }
                else if (v.planeCountBase.z == 1u)
                {
                    // GV6H: one BC6H fetch per lobe - the amp IS the
                    // RGB (no unpack). Slots at [vol * 10 + l].
                    [unroll]
                    for (uint l = 0; l < SG_GI_LOBES; ++l)
                        corner[l] = volumeTextures[
                            frame.Get().giVolumeLayerTable[vol * 10u + l]]
                            .Load(int4(cc, 0)).rgb;
                }
                else
                {
                    float4 layers[SG_GI_VOLUME_LAYERS];
                    [unroll]
                    for (uint t = 0; t < SG_GI_VOLUME_LAYERS; ++t)
                        layers[t] = volumeTextures[
                            frame.Get().giVolumeLayerTable[vol * 10u + t]]
                            .Load(int4(cc, 0));
                    SgRegularUnpack(layers, corner);
                }
                [unroll]
                for (uint l = 0; l < SG_GI_LOBES; ++l)
                    acc[l] += corner[l] * wt;
                wSum += wt;
            }
            if (giStats)
            {
                InterlockedAdd(frame.Get().giVolumeStats.Get().weightedCalls, 1u);
                InterlockedAdd(frame.Get().giVolumeStats.Get().hist[min(surviving, 8u)], 1u);
                // Weight-distance D = 1/2 sum |q_i - t_i|: how far the
                // NORMALIZED visibility weights q_i = t_i v_i / sum(t_j v_j)
                // drift from the ordinary trilinear weights t_i. D == 0 when
                // all v_i are EQUAL (even if < 1) — the filter changes
                // nothing. Re-walk the 8 corners' CHEAP visibility (no lobe
                // loads; the 72-load path already ran above).
                float dSum = 0.0;
                bool allFull = true;
                [unroll]
                for (uint c = 0; c < 8; ++c)
                {
                    const int3 cc = int3(b) + int3(c & 1 ? 1 : 0, c & 2 ? 1 : 0, c & 4 ? 1 : 0);
                    const float3 dRel = rel - (float3(cc) + 0.5);
                    const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
                    const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
                    const float wv = SgGiVolumeVisFactor(dRel, visA, visB);
                    const float3 t3 = float3(c & 1 ? f.x : 1.0 - f.x,
                        c & 2 ? f.y : 1.0 - f.y, c & 4 ? f.z : 1.0 - f.z);
                    const float t = t3.x * t3.y * t3.z;
                    if (wv < 1.0 - 1e-5)
                        allFull = false;
                    const float q = (wSum > 1e-4) ? (wv * t / wSum) : 0.0;
                    dSum += abs(q - t);
                }
                // Zero-sum (all 8 blocked) reads zero in production — a full
                // correction from the plain trilinear result: the strong bin.
                const float D = (wSum > 1e-4) ? (0.5 * dSum) : 1.0;
                const uint db = D < 0.001 ? 0u : D < 0.01 ? 1u : D < 0.05 ? 2u : D < 0.1 ? 3u : 4u;
                InterlockedAdd(frame.Get().giVolumeStats.Get().dhist[db], 1u);
                if (allFull)
                    InterlockedAdd(frame.Get().giVolumeStats.Get().fullWeight, 1u);
            }
            if (wSum > 1e-4)
            {
                [unroll]
                for (uint l = 0; l < SG_GI_LOBES; ++l)
                    amps[l] = acc[l] / wSum;
            }
            else
            {
                // All 8 corners blocked (a point deep inside a wall —
                // no visible pixel should land here): read zero; the
                // hull weight still owns the pixel and zero beats the
                // old both-sides blend (the leak).
                [unroll]
                for (uint l = 0; l < SG_GI_LOBES; ++l)
                    amps[l] = float3(0.0, 0.0, 0.0);
            }
            return;
        }
    }

    // FAST PATH: the 7 hardware-trilinear 3D reads + the shared
    // 27-half unpack (the cell is clean — or no vis data: same shape).
    // The LAYER FORMAT (GiVolumeGpu.planeCountBase.z; slots at
    // giVolumeLayers[vol * 10 + i]): GV6H = 9 BC6H per-lobe fetches -
    // the amp IS the RGB, no unpack (the 7 -> 9 fetch increase is the
    // format's measured cost); a legacy GVOL volume = the 7 RGBA16F
    // stream + the shared 27-half unpack.
    if (v.planeCountBase.z == 1u)
    {
        [unroll]
        for (uint l = 0; l < SG_GI_LOBES; ++l)
            amps[l] = volumeTextures[frame.Get().giVolumeLayerTable[vol * 10u + l]]
                .Sample(samplers[2], uvw).rgb;
        return;
    }
    float4 layers[SG_GI_VOLUME_LAYERS];
    [unroll]
    for (uint t = 0; t < SG_GI_VOLUME_LAYERS; ++t)
    {
        layers[t] = volumeTextures[frame.Get().giVolumeLayerTable[vol * 10u + t]]
            .Sample(samplers[2], uvw);
    }
    SgRegularUnpack(layers, amps);
}

// Raw baked-SG sample (docs/gi_volume_perf_investigation.md diagnostic):
// the plain hardware trilinear read of the 9 SG lobe amplitudes with NO
// visibility weighting and NO clean-flag gate — exactly SgGiVolumeSample's
// fast path, but reached unconditionally. The A/B pair for mode 5: if this
// still shows the roof lattice, the pattern is baked/dilated into the
// coefficients; if it is smooth, runtime visibility rejection (or its
// weight redistribution) is responsible.
void SgGiVolumeSampleRaw(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos,
    out float3 amps[SG_GI_LOBES])
{
    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    if (v.planeCountBase.z == 1u)
    {
        // GV6H: 9 BC6H per-lobe fetches — the RGB IS the amp (no unpack).
        [unroll]
        for (uint l = 0; l < SG_GI_LOBES; ++l)
            amps[l] = volumeTextures[frame.Get().giVolumeLayerTable[vol * 10u + l]]
                .Sample(samplers[2], uvw).rgb;
        return;
    }
    float4 layers[SG_GI_VOLUME_LAYERS];
    [unroll]
    for (uint t = 0; t < SG_GI_VOLUME_LAYERS; ++t)
    {
        layers[t] = volumeTextures[frame.Get().giVolumeLayerTable[vol * 10u + t]]
            .Sample(samplers[2], uvw);
    }
    SgRegularUnpack(layers, amps);
}

// ---- Volumetric mean path (the fog twin of the sampling/compositing
// above): the fog consumes only the isotropic mean, which is linear in
// the lobe amps (VolGiMean = 0.124959 * Σ amps), so the mean rides a
// CPU-BAKED per-volume RGB texture (GiVolume::PackGpuMeanLayer —
// trilerp(Σ amps) == Σ trilerp(amps), packed from the same coeffs) and
// the walk never materializes the SG lobe arrays: ONE trilinear fetch
// per volume instead of 7 + the 27-half unpack + the 9-lobe blend —
// the surface representation (54 coefficient floats alive per lookup)
// was pure register-pressure poison at up to vp.steps lookups per
// pixel. Same header/AABB/plane weighting as SgGiVolumeWeight. ----

// Visibility-aware RGB mean sampling for fog. Clean cells retain the
// single hardware-trilinear lookup; wall-adjacent cells use the same
// visibility-weighted 8-corner interpolation as surface SG sampling.
// This prevents the isotropic fog mean from blending through thin walls.
// Keep both GI sets on this identical sampling contract.
float3 SgGiVolumeSampleMeanFiltered(GPU_PTR(FrameUniforms) frame, GiVolumeGpu v,
    uint meanSlot, uint visSlotA, uint visSlotB, float3 pos)
{
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    if (visSlotA == 0xffffffffu || visSlotB == 0xffffffffu)
        return volumeTextures[meanSlot].Sample(samplers[2], uvw).rgb;

    const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
    if (any(dims < 2.0))
        return volumeTextures[meanSlot].Sample(samplers[2], uvw).rgb;

    const float3 rel = uvw * dims;
    const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
    if (volumeTextures[visSlotB].Load(int4(b, 0)).z >= 0.5)
        return volumeTextures[meanSlot].Sample(samplers[2], uvw).rgb;

    const float3 frac = saturate(rel - 0.5 - float3(b));
    float3 accumulated = float3(0.0, 0.0, 0.0);
    float totalWeight = 0.0;
    [unroll]
    for (uint c = 0; c < 8; ++c)
    {
        const int3 cc = b + int3((c & 1u) != 0u ? 1 : 0,
            (c & 2u) != 0u ? 1 : 0, (c & 4u) != 0u ? 1 : 0);
        const float3 dRel = rel - (float3(cc) + 0.5);
        const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
        const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
        const float visibility = SgGiVolumeVisFactor(dRel, visA, visB);
        const float3 t3 = float3((c & 1u) != 0u ? frac.x : 1.0 - frac.x,
            (c & 2u) != 0u ? frac.y : 1.0 - frac.y,
            (c & 4u) != 0u ? frac.z : 1.0 - frac.z);
        const float weight = visibility * t3.x * t3.y * t3.z;
        if (weight <= 0.0)
            continue;
        accumulated += volumeTextures[meanSlot].Load(int4(cc, 0)).rgb * weight;
        totalWeight += weight;
    }
    // Preserve the surface GI contract when all neighbors are blocked.
    return totalWeight > 1e-4 ? accumulated / totalWeight : float3(0.0, 0.0, 0.0);
}

void SgGiVolumeSampleMean(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos,
    out float3 mean)
{
    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    mean = SgGiVolumeSampleMeanFiltered(frame, v,
        frame.Get().giVolumeMeanLayers[vol],
        frame.Get().giVolumeVisLayers[vol * 2u],
        frame.Get().giVolumeVisLayers[vol * 2u + 1u], pos);
}

// ---- Fog ray-space volume table (per-pixel prep, SgGiVolumeRayPrep) ----
// The march ray is pos(t) = camPos + rayDir * t, so each plane ramp
//   t_p = saturate(dot(p.xyz, pos(t)) + p.w)
//       = saturate(dot(p.xyz, camPos) + p.w + dot(p.xyz, rayDir) * t)
//       = saturate(base_p + slope_p * t)
// with base/slope computed ONCE per pixel per candidate volume: the
// march's per-segment weight test becomes FMA + saturate + min — no
// plane-buffer loads, no dot3s per segment. Volumes whose
// fade-expanded-AABB interval misses the ray never enter the table at
// all (2 interval compares per segment, no loads). Register-bounded:
// the first SG_GI_VOLUME_MAX_RAY interval-overlapping volumes
// (priority order) ride the table; any excess (pathological-only)
// evaluates per segment straight from the pool, exactly
// (SgGiVolumeWeight + one mean fetch).
struct GiRayVolume
{
    float enter;                        // ray interval [enter, exit]
    float exit;                         // (clipped to [0, rayLen])
    uint volume;                        // upload index (priority order)
    uint planeCount;                    // planes in base/slope below
    float base[SG_GI_VOLUME_MAX_PLANES];       // dot(p.xyz, camPos) + p.w
    float slope[SG_GI_VOLUME_MAX_PLANES];      // dot(p.xyz, rayDir)
};

struct GiVolumeRayPrep
{
    uint rayCount;                                   // table entries used
    uint tailCount;                                  // pool-fallback entries used
    GiRayVolume rays[SG_GI_VOLUME_MAX_RAY];        // priority ordered
    uint tailVolumes[SG_GI_VOLUME_MAX];             // priority ordered
    float tailEnter[SG_GI_VOLUME_MAX];              // segment skip intervals
    float tailExit[SG_GI_VOLUME_MAX];
    float3 rayMean[SG_GI_VOLUME_MAX_RAY];           // held means (cadenced fetch)
    float rayMeanSampleT[SG_GI_VOLUME_MAX_RAY]; // last sampled ray distance
    bool rayMeanValid[SG_GI_VOLUME_MAX_RAY];
};

// Per-pixel ray-space prep for the fog march: tile mask -> per-volume
// fade-expanded-AABB slab test vs the march ray (headers only, no plane
// traffic) -> ray-interval table for the overlapping volumes (priority
// order) with their planes transformed to base/slope form. Called ONCE
// per pixel; the march then walks the table, never the pool.
void SgGiVolumeRayPrep(GPU_PTR(FrameUniforms) frame, uint volMask, float3 camPos,
    float3 rayDir, float rayLen, out GiVolumeRayPrep prep)
{
    prep.rayCount = 0u;
    prep.tailCount = 0u;
    if (frame.Get().giVolumesEnabled == 0u)
        return;
    const uint volCount = min(frame.Get().giVolumeCount, (uint)SG_GI_VOLUME_MAX);
    [loop]
    for (int v = int(volCount) - 1; v >= 0; --v) // HIGH priority first
    {
        if ((volMask & (1u << uint(v))) == 0u)
            continue;
        const GiVolumeGpu vol = frame.Get().giVolumes.Get().volumes[uint(v)];
        // Fade-expanded AABB slab test (a superset of the weight>0
        // region — a miss is an exact weight-0 verdict for the whole
        // ray). Division by a ~0 ray component yields ±inf, which the
        // min/max below propagate correctly (parallel axis: no
        // constraint when inside, reject when outside) — EXCEPT the
        // 0/0 corner: an origin exactly ON a slab plane with a zero
        // direction component divides 0/0 -> NaN, and NaN survives the
        // min/max chain (NaN comparisons are false on this hardware,
        // so enter/exit go unpredictable — same class as the
        // SpecularAARoughness NaN guard). Resolve degenerate axes
        // explicitly the way the ±inf arithmetic intends: inside ->
        // unbounded, outside -> reject. ±1e30 stands in for ±inf (the
        // later min/max stays finite); the 1e-8 threshold only
        // reclassifies rays whose axis interval is beyond |t| ~1e8 —
        // far past any march range, i.e. the same verdict.
        float3 t0 = (vol.aabbMin.xyz - camPos) / rayDir;
        float3 t1 = (vol.aabbMax.xyz - camPos) / rayDir;
        [unroll]
        for (int a = 0; a < 3; ++a)
        {
            if (abs(rayDir[a]) < 1e-8f)
            {
                const bool inside = camPos[a] >= vol.aabbMin[a]
                    && camPos[a] <= vol.aabbMax[a];
                // inside: (-inf, +inf) — the axis constrains nothing.
                // outside: (+inf, +inf) — tmin = +inf drives enter past
                // any exit, rejecting the volume for the whole ray.
                t0[a] = inside ? -1e30f : 1e30f;
                t1[a] = 1e30f;
            }
        }
        const float3 tmin = min(t0, t1);
        const float3 tmax = max(t0, t1);
        const float enter = max(max(tmin.x, tmin.y), max(tmin.z, 0.0));
        const float exit = min(min(tmax.x, tmax.y), rayLen);
        if (exit < enter)
            continue; // ray misses the volume: zero weight everywhere
        if (prep.rayCount < (uint)SG_GI_VOLUME_MAX_RAY)
        {
            const uint s = prep.rayCount;
            prep.rays[s].enter = enter;
            prep.rays[s].exit = exit;
            prep.rays[s].volume = uint(v);
            const uint count = min(vol.planeCountBase.x, (uint)SG_GI_VOLUME_MAX_PLANES);
            prep.rays[s].planeCount = count;
            [loop]
            for (uint p = 0; p < count; ++p)
            {
                const float4 wEq = frame.Get().giVolumes.Get()
                    .planes[vol.planeCountBase.y + p].weightEquation;
                prep.rays[s].base[p] = dot(wEq.xyz, camPos) + wEq.w;
                prep.rays[s].slope[p] = dot(wEq.xyz, rayDir);
            }
            prep.rayMeanValid[s] = false;
            prep.rayCount = s + 1u;
        }
        else
        {
            // Pathological-only tail (5th+ overlapping volume): the
            // march evaluates these from the pool per segment, exactly.
            const uint k = prep.tailCount;
            if (k < (uint)SG_GI_VOLUME_MAX)
            {
                prep.tailVolumes[k] = uint(v);
                prep.tailEnter[k] = enter;
                prep.tailExit[k] = exit;
                prep.tailCount = k + 1u;
            }
        }
    }
}

// Per-segment volume composite from the ray-space table: exact weights
// (FMA-only plane ramps, no loads, no dot3s) over the interval-active
// volumes, plus the pool-fallback tail. Means are fetched lazily and refreshed at the configured GI cadence.
// The texture is static but varies with position; holding the first
// sample for an entire ray would smear lighting across rooms. Same ordered transmittance math as SgGiVolumeComposite — the
// result is the composite AT this t with exact weights.
void SgGiVolumeRayComposite(GPU_PTR(FrameUniforms) frame, inout GiVolumeRayPrep prep, float t,
    float meanRefreshDist, float3 wpos, out float3 volAcc, out float trans)
{
    volAcc = float3(0.0, 0.0, 0.0);
    trans = 1.0;
    [loop]
    for (uint s = 0; s < prep.rayCount; ++s)
    {
        if (t < prep.rays[s].enter || t > prep.rays[s].exit)
            continue;
        float minT = 1.0;
        [loop]
        for (uint p = 0; p < prep.rays[s].planeCount; ++p)
        {
            minT = min(minT, saturate(prep.rays[s].base[p]
                + prep.rays[s].slope[p] * t));
            if (minT <= 0.0)
                break;
        }
        const float w = minT * minT * (3.0 - 2.0 * minT);
        [branch]
        if (w <= 0.0)
            continue;
        if (!prep.rayMeanValid[s] ||
            t - prep.rayMeanSampleT[s] >= meanRefreshDist)
        {
            SgGiVolumeSampleMean(frame, prep.rays[s].volume, wpos,
                prep.rayMean[s]);
            prep.rayMeanSampleT[s] = t;
            prep.rayMeanValid[s] = true;
        }
        volAcc += prep.rayMean[s] * (trans * w);
        trans *= 1.0 - w;
        if (trans <= 0.0)
            return;
    }
    [loop]
    for (uint k = 0; k < prep.tailCount; ++k)
    {
        if (t < prep.tailEnter[k] || t > prep.tailExit[k])
            continue;
        const GiVolumeGpu vol =
            frame.Get().giVolumes.Get().volumes[prep.tailVolumes[k]];
        const float w = SgGiVolumeWeight(frame, vol, wpos);
        [branch]
        if (w <= 0.0)
            continue;
        float3 vMean;
        SgGiVolumeSampleMean(frame, prep.tailVolumes[k], wpos, vMean);
        volAcc += vMean * (trans * w);
        trans *= 1.0 - w;
        if (trans <= 0.0)
            return;
    }
}

// Ordered high->low-priority transmittance compositing (the banner
// math). outAmps returns the blended lobe amplitudes
// (sum_v amps_v * w_v * PI_{higher}(1-w_u)); outTransmission the
// leftover base weight (0 when a deep-inside volume fully owns the
// pixel — the caller skips the octree/sky gather entirely);
// outHit whether any volume reached the pixel at all. volMask comes
// from SgGiVolumeTileMask (hoistable per pixel; the volumetric march reuses
// one mask for all its segments).
// (Forward declaration: the B-set twins below are referenced by the
// blend tail.)
void SgGiVolumeCompositeSetB(GPU_PTR(FrameUniforms) frame, float3 pos,
    out float3 amps[SG_GI_LOBES], out float transmission, out bool hit);

void SgGiVolumeComposite(GPU_PTR(FrameUniforms) frame, uint volMask, float3 pos,
    out float3 amps[SG_GI_LOBES], out float transmission, out bool hit)
{
    [unroll]
    for (uint l = 0; l < SG_GI_LOBES; ++l)
        amps[l] = float3(0.0, 0.0, 0.0);
    transmission = 1.0;
    hit = false;
    if (frame.Get().giVolumesEnabled == 0u)
        return;
    // Zero-weight endpoints must not claim coverage. A hit from an
    // excluded set would otherwise suppress the uncovered sky fallback.
    const float alpha = frame.Get().giBlendEnabled != 0u ? saturate(frame.Get().giBlendAlpha) : 0.0;
    const uint volCount = alpha >= 1.0 ? 0u : min(frame.Get().giVolumeCount, (uint)SG_GI_VOLUME_MAX);
    [loop]
    for (int v = int(volCount) - 1; v >= 0; --v) // HIGH priority first
    {
        if ((volMask & (1u << uint(v))) == 0u)
            continue;
        const GiVolumeGpu vol = frame.Get().giVolumes.Get().volumes[uint(v)];
        const float w = SgGiVolumeWeight(frame, vol, pos);
        [branch]
        if (w <= 0.0)
            continue;
        float3 vAmps[SG_GI_LOBES];
        SgGiVolumeSample(frame, uint(v), pos, vAmps);
        const float c = transmission * w;
        [unroll]
        for (uint l = 0; l < SG_GI_LOBES; ++l)
            amps[l] += vAmps[l] * c;
        hit = true;
        transmission *= 1.0 - w;
        if (transmission <= 0.0)
            break; // deep inside: lower priorities + base contribute 0
    }
    // ---- GI BLEND (docs/content_as_code.md): evaluate the B set
    // INDEPENDENTLY (its own volumes/grids/vis - never re-uploaded
    // per frame; only the scalar below changes) and interpolate the
    // RESULTING lighting (0 = fully this set, 1 = fully the B set).
    // The B walk ignores the A tile mask (the mask culls THIS set's
    // volumes; correctness lives in the per-pixel weights - the mask
    // is a hoist).
    if (alpha > 0.0)
    {
        float3 ampsB[SG_GI_LOBES];
        float transB;
        bool hitB;
        SgGiVolumeCompositeSetB(frame, pos, ampsB, transB, hitB);
        const float a = alpha;
        [unroll]
        for (uint l = 0; l < SG_GI_LOBES; ++l)
            amps[l] = lerp(amps[l], ampsB[l], a);
        transmission = lerp(transmission, transB, a);
        hit = hit || hitB;
    }
}

// ***************************************************************************
// THE OCTAHEDRAL DIFFUSE PATH (the Overwatch-style compact directional
// representation): one directional fetch per probe instead of nine SG
// lobes. The per-probe kGiOctRes x kGiOctRes octahedral irradiance map
// (diffuse E(n) pre-evaluated from the SG fit at bake/load time) is tiled
// into a 2D RGBA16F atlas (textures[]); the runtime point-fetches one
// texel per surviving corner at the surface normal and accumulates RGB.
// The diffuse arrives pre-evaluated — no SgGiDiffuseIrradiance call, and
// the SG specular crossover drops to cubemap-only.
// ***************************************************************************

static const uint kGiOctRes = 8; // octahedral map resolution (tile size)

// Compact rough-specular atlas constants (MUST match kGiSpecRoughness /
// kGiSpecRoughMin / kGiSpecRoughMax in Engine/GI/cubemap_volume.h). The
// atlas stores the SG specular response at these roughness samples, stacked
// vertically (slice s at row offset s * atlasRows * kGiOctRes).
static const uint kGiSpecRoughLevels = 4;
static const float kGiSpecRoughness[4] = {0.45, 0.65, 0.85, 1.0};
static const float kGiSpecRoughMin = 0.45;
static const float kGiSpecRoughMax = 1.0;

float2 SgGiOctEncode(float3 n) {
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    float2 e = (n.z >= 0.0) ? n.xy
        : float2((1.0 - abs(n.y)) * (n.x >= 0.0 ? 1.0 : -1.0),
                 (1.0 - abs(n.x)) * (n.y >= 0.0 ? 1.0 : -1.0));
    return e * 0.5 + 0.5;
}

void SgGiVolumeSampleOctahedral(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos, float3 N,
    out float3 diffuse)
{
    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    const uint octaSlot = frame.Get().giVolumeOctaLayers[vol];
    const uint packed = frame.Get().giVolumeOctaDims[vol];
    const uint atlasCols = packed & 0xffffu;
    const uint atlasRows = packed >> 16u;

    const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
    const float3 rel = uvw * dims;
    const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
    const float3 f = saturate(rel - 0.5 - float3(b));

    const uint visSlotA = frame.Get().giVolumeVisLayers[vol * 2u];
    const uint visSlotB = frame.Get().giVolumeVisLayers[vol * 2u + 1u];
    const bool weighted = (visSlotB != 0xffffffffu) &&
        (volumeTextures[visSlotB].Load(int4(b, 0)).z < 0.5);

    const int2 octTexel = min(int2(SgGiOctEncode(N) * float(kGiOctRes)),
                              int2(int(kGiOctRes) - 1, int(kGiOctRes) - 1));

    float3 acc = float3(0.0, 0.0, 0.0);
    float wSum = 0.0;
    [unroll]
    for (uint c = 0; c < 8; ++c)
    {
        const int3 cc = int3(b) + int3(c & 1 ? 1 : 0, c & 2 ? 1 : 0, c & 4 ? 1 : 0);
        float wv = 1.0;
        if (weighted)
        {
            const float3 dRel = rel - (float3(cc) + 0.5);
            const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
            const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
            wv = SgGiVolumeVisFactor(dRel, visA, visB);
        }
        const float3 t3 = float3(c & 1 ? f.x : 1.0 - f.x,
            c & 2 ? f.y : 1.0 - f.y, c & 4 ? f.z : 1.0 - f.z);
        const float wt = wv * (t3.x * t3.y * t3.z);
        if (wt <= 0.0)
            continue;
        // Flatten the lattice index -> tile -> atlas texel (the bake's
        // tile order: probe p at (p % atlasCols, p / atlasCols)).
        const uint probeIdx = (uint(cc.z) * uint(dims.y) + uint(cc.y)) * uint(dims.x) + uint(cc.x);
        const int2 tile = int2(probeIdx % atlasCols, probeIdx / atlasCols);
        const int2 texel = tile * int(kGiOctRes) + octTexel;
        const float3 rgb = textures[octaSlot].Load(int3(texel, 0)).rgb;
        acc += rgb * wt;
        wSum += wt;
    }
    diffuse = (wSum > 1e-4) ? (acc / wSum) : float3(0.0, 0.0, 0.0);
}

void SgGiVolumeCompositeOctahedral(GPU_PTR(FrameUniforms) frame, uint volMask, float3 pos, float3 N,
    out float3 diffuse, out float transmission, out bool hit)
{
    diffuse = float3(0.0, 0.0, 0.0);
    transmission = 1.0;
    hit = false;
    if (frame.Get().giVolumesEnabled == 0u)
        return;
    const uint volCount = min(frame.Get().giVolumeCount, (uint)SG_GI_VOLUME_MAX);
    [loop]
    for (int v = int(volCount) - 1; v >= 0; --v) // HIGH priority first
    {
        if ((volMask & (1u << uint(v))) == 0u)
            continue;
        const GiVolumeGpu vol = frame.Get().giVolumes.Get().volumes[uint(v)];
        const float w = SgGiVolumeWeight(frame, vol, pos);
        [branch]
        if (w <= 0.0)
            continue;
        float3 vDiffuse;
        SgGiVolumeSampleOctahedral(frame, uint(v), pos, N, vDiffuse);
        const float c = transmission * w;
        diffuse += vDiffuse * c;
        hit = true;
        transmission *= 1.0 - w;
        if (transmission <= 0.0)
            break; // deep inside: lower priorities + base contribute 0
    }
    // (no B-set blend here — the prototype is diffuse-only over the A set)
}

// ***************************************************************************
// THE COMPACT ROUGH-SPECULAR PATH: the SG specular response pre-evaluated
// per probe over the octahedral reflection directions at kGiSpecRoughLevels
// roughness samples (PackGpuOctahedralSpecular). The runtime point-fetches
// the two bracketing roughness slices per surviving corner at the reflection
// vector R and linearly interpolates, retaining the eight-corner visibility
// weights. Replaces the 9-lobe SG amplitude reconstruction for the rough
// crossover: the specular is linear in the amplitudes at fixed (R, rough),
// so blending the baked per-volume responses equals the SG path's blend-then-
// evaluate, to within the directional/roughness discretization.
// ***************************************************************************

// One volume's compact specular response at R (world-space reflection
// vector), visibility-weighted over the 8 surrounding probes.
void SgGiVolumeSampleSpecular(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos, float3 R, float roughness,
    out float3 specular)
{
    const GiVolumeGpu v = frame.Get().giVolumes.Get().volumes[vol];
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);
    const uint specBaseSlot = vol * 4u; // 4 roughness slices per volume
    const uint packed = frame.Get().giVolumeSpecDims[vol];
    const uint atlasCols = packed & 0xffffu;
    const uint atlasRows = packed >> 16u;

    const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
    const float3 rel = uvw * dims;
    const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
    const float3 f = saturate(rel - 0.5 - float3(b));

    const uint visSlotA = frame.Get().giVolumeVisLayers[vol * 2u];
    const uint visSlotB = frame.Get().giVolumeVisLayers[vol * 2u + 1u];
    const bool weighted = (visSlotB != 0xffffffffu) &&
        (volumeTextures[visSlotB].Load(int4(b, 0)).z < 0.5);

    const int2 octTexel = min(int2(SgGiOctEncode(R) * float(kGiOctRes)),
                              int2(int(kGiOctRes) - 1, int(kGiOctRes) - 1));

    // Roughness -> bracketing slices (4 samples; small branch chain). The
    // roughness samples are EXPLICIT constants (not a dynamic-indexed array,
    // which DXC can promote to an unbound constant buffer).
    const float r = clamp(roughness, 0.45, 1.0);
    uint lo = 0u;
    float loR = 0.45;
    float hiR = 0.65;
    if (r > 0.65)
    {
        lo = 1u;
        loR = 0.65;
        hiR = 0.85;
    }
    if (r > 0.85)
    {
        lo = 2u;
        loR = 0.85;
        hiR = 1.0;
    }
    const uint hi = lo + 1u;
    const float frac = (r - loR) / (hiR - loR + 1e-6);

    float3 acc = float3(0.0, 0.0, 0.0);
    float wSum = 0.0;
    [unroll]
    for (uint c = 0; c < 8; ++c)
    {
        const int3 cc = int3(b) + int3(c & 1 ? 1 : 0, c & 2 ? 1 : 0, c & 4 ? 1 : 0);
        float wv = 1.0;
        if (weighted)
        {
            const float3 dRel = rel - (float3(cc) + 0.5);
            const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
            const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
            wv = SgGiVolumeVisFactor(dRel, visA, visB);
        }
        const float3 t3 = float3(c & 1 ? f.x : 1.0 - f.x,
            c & 2 ? f.y : 1.0 - f.y, c & 4 ? f.z : 1.0 - f.z);
        const float wt = wv * (t3.x * t3.y * t3.z);
        if (wt <= 0.0)
            continue;
        const uint probeIdx = (uint(cc.z) * uint(dims.y) + uint(cc.y)) * uint(dims.x) + uint(cc.x);
        const int2 tile = int2(probeIdx % atlasCols, probeIdx / atlasCols);
        const int2 texel = int2(tile.x * int(kGiOctRes) + octTexel.x,
                                tile.y * int(kGiOctRes) + octTexel.y);
        const float3 sLo = textures[frame.Get().giVolumeSpecLayers[specBaseSlot + lo]].Load(int3(texel, 0)).rgb;
        const float3 sHi = textures[frame.Get().giVolumeSpecLayers[specBaseSlot + hi]].Load(int3(texel, 0)).rgb;
        const float3 rgb = lerp(sLo, sHi, frac);
        acc += rgb * wt;
        wSum += wt;
    }
    specular = (wSum > 1e-4) ? (acc / wSum) : float3(0.0, 0.0, 0.0);
}

// Multi-volume composite of the compact specular response (the SG path's
// SgGiVolumeComposite twin over the baked atlas).
void SgGiVolumeCompositeSpecular(GPU_PTR(FrameUniforms) frame, uint volMask, float3 pos, float3 R, float roughness,
    out float3 specular)
{
    specular = float3(0.0, 0.0, 0.0);
    if (frame.Get().giVolumesEnabled == 0u)
        return;
    const uint volCount = min(frame.Get().giVolumeCount, (uint)SG_GI_VOLUME_MAX);
    float transmission = 1.0;
    [loop]
    for (int v = int(volCount) - 1; v >= 0; --v) // HIGH priority first
    {
        if ((volMask & (1u << uint(v))) == 0u)
            continue;
        const GiVolumeGpu vol = frame.Get().giVolumes.Get().volumes[uint(v)];
        const float w = SgGiVolumeWeight(frame, vol, pos);
        [branch]
        if (w <= 0.0)
            continue;
        float3 vSpec;
        SgGiVolumeSampleSpecular(frame, uint(v), pos, R, roughness, vSpec);
        const float c = transmission * w;
        specular += vSpec * c;
        transmission *= 1.0 - w;
        if (transmission <= 0.0)
            break;
    }
}

// ***************************************************************************
// THE GI BLEND B-SET TWINS (docs/content_as_code.md): frame.Get().giVolumesB
// + the *B layer tables carry a SECOND resident GI set; the functions
// below are the A-set twins' exact math over the B tables, kept as
// separate bodies so the A paths' hot code is untouched (blending is
// a caller-controlled rare state - a day/night transition - and the
// A-set code paths pay zero cost when it is off).
// ***************************************************************************

// Samples one B-set volume's dense grid at world pos (the
// SgGiVolumeSample twin over the B tables).
void SgGiVolumeSampleB(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos,
    out float3 amps[SG_GI_LOBES])
{
    const GiVolumeGpu v = frame.Get().giVolumesB.Get().volumes[vol];
    const float3 uvw = saturate(pos * v.uvwScale.xyz + v.uvwBias.xyz);

    const uint visSlotB = frame.Get().giVolumeVisLayersB[vol * 2u + 1u];
    if (visSlotB != 0xffffffffu)
    {
        const float3 dims = float3(v.uvwScale.w, v.uvwBias.w, v.aabbMax.w);
        const float3 rel = uvw * dims;
        const int3 b = clamp(int3(floor(rel - 0.5)), 0, int3(dims) - 2);
        if (volumeTextures[visSlotB].Load(int4(b, 0)).z < 0.5)
        {
            const uint visSlotA = frame.Get().giVolumeVisLayersB[vol * 2u];
            const float3 f = saturate(rel - 0.5 - float3(b));
            float3 acc[SG_GI_LOBES] = { float3(0, 0, 0), float3(0, 0, 0),
                float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0),
                float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0),
                float3(0, 0, 0) };
            float wSum = 0.0;
            [unroll]
            for (uint c = 0; c < 8; ++c)
            {
                const int3 cc = int3(b) + int3(c & 1 ? 1 : 0,
                    c & 2 ? 1 : 0, c & 4 ? 1 : 0);
                const float3 dRel = rel - (float3(cc) + 0.5);
                const float4 visA = volumeTextures[visSlotA].Load(int4(cc, 0));
                const float4 visB = volumeTextures[visSlotB].Load(int4(cc, 0));
                const float wv = SgGiVolumeVisFactor(dRel, visA, visB);
                const float3 t3 = float3(c & 1 ? f.x : 1.0 - f.x,
                    c & 2 ? f.y : 1.0 - f.y, c & 4 ? f.z : 1.0 - f.z);
                const float wt = wv * (t3.x * t3.y * t3.z);
                if (wt <= 0.0)
                    continue;
                float3 corner[SG_GI_LOBES];
                if (v.planeCountBase.z == 1u)
                {
                    [unroll]
                    for (uint l = 0; l < SG_GI_LOBES; ++l)
                        corner[l] = volumeTextures[
                            frame.Get().giVolumeLayerTableB[vol * 10u + l]]
                            .Load(int4(cc, 0)).rgb;
                }
                else
                {
                    float4 layers[SG_GI_VOLUME_LAYERS];
                    [unroll]
                    for (uint t = 0; t < SG_GI_VOLUME_LAYERS; ++t)
                        layers[t] = volumeTextures[
                            frame.Get().giVolumeLayerTableB[vol * 10u + t]]
                            .Load(int4(cc, 0));
                    SgRegularUnpack(layers, corner);
                }
                [unroll]
                for (uint l = 0; l < SG_GI_LOBES; ++l)
                    acc[l] += corner[l] * wt;
                wSum += wt;
            }
            if (wSum > 1e-4)
            {
                [unroll]
                for (uint l = 0; l < SG_GI_LOBES; ++l)
                    amps[l] = acc[l] / wSum;
            }
            else
            {
                [unroll]
                for (uint l = 0; l < SG_GI_LOBES; ++l)
                    amps[l] = float3(0.0, 0.0, 0.0);
            }
            return;
        }
    }

    if (v.planeCountBase.z == 1u)
    {
        [unroll]
        for (uint l = 0; l < SG_GI_LOBES; ++l)
            amps[l] = volumeTextures[frame.Get().giVolumeLayerTableB[vol * 10u + l]]
                .Sample(samplers[2], uvw).rgb;
        return;
    }
    float4 layers[SG_GI_VOLUME_LAYERS];
    [unroll]
    for (uint t = 0; t < SG_GI_VOLUME_LAYERS; ++t)
    {
        layers[t] = volumeTextures[frame.Get().giVolumeLayerTableB[vol * 10u + t]]
            .Sample(samplers[2], uvw);
    }
    SgRegularUnpack(layers, amps);
}

// The B-set composite walk (the SgGiVolumeComposite A-walk's twin;
// no tile mask - see the blend note above).
void SgGiVolumeCompositeSetB(GPU_PTR(FrameUniforms) frame, float3 pos,
    out float3 amps[SG_GI_LOBES], out float transmission, out bool hit)
{
    [unroll]
    for (uint l = 0; l < SG_GI_LOBES; ++l)
        amps[l] = float3(0.0, 0.0, 0.0);
    transmission = 1.0;
    hit = false;
    if (frame.Get().giBlendEnabled == 0u)
        return;
    const uint volCount = min(frame.Get().giVolumeCountB, (uint)SG_GI_VOLUME_MAX);
    [loop]
    for (int v = int(volCount) - 1; v >= 0; --v)
    {
        const GiVolumeGpu vol = frame.Get().giVolumesB.Get().volumes[uint(v)];
        // §1.2: B volumes weigh against the B plane pool.
        const float w = SgGiVolumeWeightB(frame, vol, pos);
        [branch]
        if (w <= 0.0)
            continue;
        float3 vAmps[SG_GI_LOBES];
        SgGiVolumeSampleB(frame, uint(v), pos, vAmps);
        const float c = transmission * w;
        [unroll]
        for (uint l = 0; l < SG_GI_LOBES; ++l)
            amps[l] += vAmps[l] * c;
        hit = true;
        transmission *= 1.0 - w;
        if (transmission <= 0.0)
            break;
    }
}

// B-set fog GI shares the exact same wall-aware mean filter.
void SgGiVolumeSampleMeanB(GPU_PTR(FrameUniforms) frame, uint vol, float3 pos,
    out float3 mean)
{
    const GiVolumeGpu v = frame.Get().giVolumesB.Get().volumes[vol];
    mean = SgGiVolumeSampleMeanFiltered(frame, v,
        frame.Get().giVolumeMeanLayersB[vol],
        frame.Get().giVolumeVisLayersB[vol * 2u],
        frame.Get().giVolumeVisLayersB[vol * 2u + 1u], pos);
}

// The B-set FOG ray prep (the SgGiVolumeRayPrep twin over the B
// descriptors; no tile mask - the B set has no published tile masks,
// the per-segment plane weights own correctness).
void SgGiVolumeRayPrepB(GPU_PTR(FrameUniforms) frame, float3 camPos,
    float3 rayDir, float rayLen, out GiVolumeRayPrep prep)
{
    prep.rayCount = 0u;
    prep.tailCount = 0u;
    if (frame.Get().giBlendEnabled == 0u)
        return;
    const uint volCount = min(frame.Get().giVolumeCountB, (uint)SG_GI_VOLUME_MAX);
    [loop]
    for (int v = int(volCount) - 1; v >= 0; --v)
    {
        const GiVolumeGpu vol = frame.Get().giVolumesB.Get().volumes[uint(v)];
        float3 t0 = (vol.aabbMin.xyz - camPos) / rayDir;
        float3 t1 = (vol.aabbMax.xyz - camPos) / rayDir;
        [unroll]
        for (int a = 0; a < 3; ++a)
        {
            if (abs(rayDir[a]) < 1e-8f)
            {
                const bool inside = camPos[a] >= vol.aabbMin[a]
                    && camPos[a] <= vol.aabbMax[a];
                t0[a] = inside ? -1e30f : 1e30f;
                t1[a] = 1e30f;
            }
        }
        const float3 tmin = min(t0, t1);
        const float3 tmax = max(t0, t1);
        const float enter = max(max(tmin.x, tmin.y), max(tmin.z, 0.0));
        const float exit = min(min(tmax.x, tmax.y), rayLen);
        if (exit < enter)
            continue;
        if (prep.rayCount < (uint)SG_GI_VOLUME_MAX_RAY)
        {
            const uint s = prep.rayCount;
            prep.rays[s].enter = enter;
            prep.rays[s].exit = exit;
            prep.rays[s].volume = uint(v);
            const uint count = min(vol.planeCountBase.x, (uint)SG_GI_VOLUME_MAX_PLANES);
            prep.rays[s].planeCount = count;
            [loop]
            for (uint p = 0; p < count; ++p)
            {
                const float4 wEq = frame.Get().giVolumesB.Get()
                    .planes[vol.planeCountBase.y + p].weightEquation;
                prep.rays[s].base[p] = dot(wEq.xyz, camPos) + wEq.w;
                prep.rays[s].slope[p] = dot(wEq.xyz, rayDir);
            }
            prep.rayMeanValid[s] = false;
            prep.rayCount = s + 1u;
        }
        else
        {
            if (prep.tailCount < (uint)SG_GI_VOLUME_MAX)
            {
                prep.tailVolumes[prep.tailCount] = uint(v);
                prep.tailEnter[prep.tailCount] = enter;
                prep.tailExit[prep.tailCount] = exit;
                prep.tailCount++;
            }
        }
    }
}

// The B-set FOG ray composite (the SgGiVolumeRayComposite twin).
void SgGiVolumeRayCompositeB(GPU_PTR(FrameUniforms) frame, inout GiVolumeRayPrep prep,
    float t, float meanRefreshDist, float3 wpos, out float3 volAcc, out float trans)
{
    volAcc = float3(0.0, 0.0, 0.0);
    trans = 1.0;
    [loop]
    for (uint s = 0; s < prep.rayCount; ++s)
    {
        if (t < prep.rays[s].enter || t > prep.rays[s].exit)
            continue;
        float minT = 1.0;
        [loop]
        for (uint p = 0; p < prep.rays[s].planeCount; ++p)
        {
            minT = min(minT, saturate(prep.rays[s].base[p]
                + prep.rays[s].slope[p] * t));
            if (minT <= 0.0)
                break;
        }
        const float w = minT * minT * (3.0 - 2.0 * minT);
        [branch]
        if (w <= 0.0)
            continue;
        if (!prep.rayMeanValid[s] ||
            t - prep.rayMeanSampleT[s] >= meanRefreshDist)
        {
            SgGiVolumeSampleMeanB(frame, prep.rays[s].volume, wpos,
                prep.rayMean[s]);
            prep.rayMeanSampleT[s] = t;
            prep.rayMeanValid[s] = true;
        }
        volAcc += prep.rayMean[s] * (trans * w);
        trans *= 1.0 - w;
        if (trans <= 0.0)
            return;
    }
    [loop]
    for (uint k = 0; k < prep.tailCount; ++k)
    {
        if (t < prep.tailEnter[k] || t > prep.tailExit[k])
            continue;
        const GiVolumeGpu vol =
            frame.Get().giVolumesB.Get().volumes[prep.tailVolumes[k]];
        // §1.2: B volumes weigh against the B plane pool.
        const float w = SgGiVolumeWeightB(frame, vol, wpos);
        [branch]
        if (w <= 0.0)
            continue;
        float3 vMean;
        SgGiVolumeSampleMeanB(frame, prep.tailVolumes[k], wpos, vMean);
        volAcc += vMean * (trans * w);
        trans *= 1.0 - w;
        if (trans <= 0.0)
            return;
    }
}

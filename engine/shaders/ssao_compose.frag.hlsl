// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define SSAO_PASS
#include "common.hlsli"
#include "ao.hlsli"
#include "hzb.hlsli"
#include "gpu_platform.hlsli"

// SSGI AO compose: joint-bilateral (depth + normal) upsample of the
// half-res blurred AO to FULL res, then the HDR AO reconstruction.
//
// AO application moved OFF the lighting shader: Main no longer samples
// AO — instead it exports everything AO is allowed to attenuate as a
// second MRT output (default_lit_body.hlsli outAoTerm, target1):
//     outColor   = direct * occ + aoTerm  (+ emissive, fog, ...)
//     outAoTerm  = (ambient + ambientSpec) * occ   [PRE-ao]
// and this pass reconstructs exactly:
//     hdr' = hdr - aoTerm * (1 - aoEff)
// The subtraction is EXACT reconstruction (the exported term == the
// visible HDR contribution AO may attenuate, after all blending up to
// here) because every factor between Main's store and this read is
// linear — occ, emissive, the fog lerp, alpha blending (target1 carries
// the SAME blend state: the RHI replicates attachment[0]'s factors to
// every attachment), and the 2x MSAA resolve (averaging commutes with
// the linear subtraction). Transparency composites its aoTerm through
// the identical equation its HDR contribution uses, so the invariant
// holds through the transparent leg of Main.
//
// PAIRED ENV-SPEC SCALING (the SSR replacement-composite contract, the
// second MRT output below): Main ALSO exports the env-specular term on
// target2 (outEnvSpec = ambientSpec * occ — the exact slice aoTerm
// holds it at). The hdr's env-spec slice after this pass = ambientSpec
// * occ * aoEff, so the export must carry the SAME aoEff for the SSR
// composite to subtract exactly what its base holds:
//     envSpec' = envSpec * aoEff   (outEnvSpec, target1)
// The sky path preserves the original export. With only HDR attached,
// the shader has no specular output and never reads the export.
//
// PAIRED DIFFUSE-AMBIENT BASELINE (the diffuse SSGI replacement
// contract, the THIRD MRT output — ssgi_diffuse.h's chain): Main's
// exports also reconstruct the DIFFUSE ambient slice,
//     diffuseAmbient = max(aoTerm - envSpec, 0) * aoEff
// (aoTerm = (ambient + ambientSpec) * occ, envSpec = ambientSpec *
// occ — the subtraction isolates the diffuse part; the aoEff matches
// the depth this pass just moved the hdr's ambient slice to). The
// diffuse SSGI composite REPLACES that slice with its screen-space
// trace wherever confident (result = base + s*c*(ssgi - baseline)),
// so it needs the exact post-AO baseline as an input — this output is
// it, one store, bound only while diffuse SSGI is on (AO_OUTPUTS=3).
//
// Loads per full-res pixel (7, + the HDR read the pass exists to modify —
// the old chain spent 9 with a corner-texel depth guess per tap):
//   1 center depth   (HZB mip0 — the exact 1:1 depth copy, BDA scalar)
//   1 center normal  (shared full-res G-buffer oct normal; optional)
//   1 aoTerm         (Main's MRT export)
//   4 half-res taps  (ao + repDist + repNormal — one .Load each)
// The old 4x depthTex.Load(hp * 2) block-representative guesses are gone:
// the chain's own self-consistent .g distance replaces them, and the
// joint normal weight keeps AO on the surface it was computed for.

struct PSIn
{
    float4 pos : SV_Position; // full-res pixel coords
    float2 uv : TEXCOORD0;
};

#include "ao_compose.hlsli"

// Must match Engine/Rendergraph/ssgi.h SsgiAoComposePush (72 bytes):
// Two reserved words keep the push size aligned to a multiple of
// 8. uint64 BDAs lead (see SsrClassifyPush's note); scalars after.
struct SsgiAoComposePush
{
    GPU_PTR_READ(FrameUniforms) frameUniforms; // nearPlane (center dist)
    GPU_PTR_READ(HzbBuffer) hzb; // MAX-HZB: mip0 center depth, mip1 reps
    uint aoTextureIndex; // half-res blurred (ao, encDist, octN)
    uint normalTextureIndex; // shared full-res oct normal (0xffffffff = depth-only)
    uint aoTermTextureIndex; // Main MRT export (pre-AO ambient term)
    uint hdrTextureIndex; // full-res HDR (the image this pass rewrites)
    uint envSpecTextureIndex; // Main MRT env-spec export (0xffffffff = pass-through)
    uint fullW; // full-res width (HZB mip0 row stride)
    uint fullH;
    uint hzbMip1Offset; // float offset of mip1 in the HZB buffer
    uint hzbMip1Stride; // mip1 row stride (floats)
    float sharpness; // depth edge weight
    float intensity; // aoEff = lerp(1, ao, intensity) (the old hot.aoIntensity)
    float maxDistance; // rep-dist decode (matches raw/blur)
    uint reserved;
    uint pad0;
};

GPU_PUSH(SsgiAoComposePush, cp);

PSOut mainPS(PSIn IN)
{
    PSOut OUT = (PSOut)0;
    FrameUniforms frame = cp.frameUniforms.Get();
    float nearPlane = max(frame.nearPlane, 1e-4f);
    Texture2D aoTex = textures[NonUniformResourceIndex(cp.aoTextureIndex)];
    Texture2D aoTermTex = textures[NonUniformResourceIndex(cp.aoTermTextureIndex)];
    Texture2D hdrTex = textures[NonUniformResourceIndex(cp.hdrTextureIndex)];
    int2 fullPx = int2(IN.pos.xy);
    // Center depth from HZB mip0 (the exact 1:1 depth copy the build pass
    // made) — no depth image attachment/sampling anywhere in this pass.
    float d = cp.hzb.Get().texels[
        (uint) fullPx.y * cp.fullW + (uint) fullPx.x];

    // Sky center: Main's lit FS never ran there, so nothing AO-attenuable
    // was exported (target1 holds the black clear) — straight passthrough
    // (the env-spec export too: the 0 clear passes through unchanged; the
    // diffuse baseline likewise computes to 0 from the same clears).
    if (AoIsBackground(d))
    {
        OUT.outColor = float4(hdrTex.Load(int3(fullPx, 0)).rgb, 1.0f);
        WriteAoSlices(OUT, fullPx, cp.envSpecTextureIndex, aoTermTex.Load(int3(fullPx, 0)).rgb, 1.0f, true);
        return OUT;
    }
    float centerDist = AoViewDist(d, nearPlane);

    // Center normal from the shared full-res G-buffer (written by the
    // Forward+ prepass when SSR OR AO wants it — see ssgi.h); absent
    // (MSAA frames / legacy) the joint bilateral falls back to
    // depth-only weights.
    float3 centerN = float3(0.0f, 0.0f, 1.0f);
    bool haveN = cp.normalTextureIndex != 0xffffffffu;
    if (haveN)
    {
        Texture2D normTex = textures[NonUniformResourceIndex(cp.normalTextureIndex)];
        // SPACE CONTRACT (the review's finding 1): the G-buffer stores
        // WORLD-space oct normals (gbuffer.frag.hlsl) while the AO
        // chain's tap normals are VIEW-space (the raw pass unprojects
        // depth into view and encodes that cross-product normal).
        // Comparing them raw made AoNormalWeight a camera-orientation
        // accident - the dot product changed as the camera rotated over
        // unchanged geometry. Rotate the G-buffer normal into the
        // chain's view space here (the one place the two meet).
        float3 worldN = AoOctDecode(normTex.Load(int3(fullPx, 0)).xy);
        centerN = normalize(mul((float3x3)frame.view, worldN));
    }

    // 2x2 nearest half-res texels around this full-res pixel, weighted
    // spatially as a bilinear tent AND by the tap's carried (repDist,
    // repNormal) against the pixel's own (depth, normal).
    // Half-res extent: the CEIL form (n+1)/2 - must equal
    // Ssgi::HalfExtentFor, which sizes the AO targets. The old floor
    // division dropped the last full-res column/row at odd extents
    // (1921 -> 960 vs the target's 961).
    int2 halfExtent = max((int2((int) cp.fullW, (int) cp.fullH) + 1) / 2,
        int2(1, 1));
    int2 halfMin = int2(floor((float2(fullPx) - 1.0f) * 0.5f));
    float2 fullCenter = float2(fullPx) + 0.5f;

    float aoAcc = 0.0f;
    float wSum = 0.0f;
    [unroll]
    for (int ty = 0; ty < 2; ++ty)
    {
        [unroll]
        for (int tx = 0; tx < 2; ++tx)
        {
            int2 hp = halfMin + int2(tx, ty);
            if (hp.x < 0 || hp.y < 0 ||
                hp.x >= halfExtent.x || hp.y >= halfExtent.y)
                continue; // do not duplicate border blocks
            float4 tap = aoTex.Load(int3(hp, 0));
            if (tap.g >= 1.0f)
                continue; // no valid AO receiver in this block
            float tapDist = AoDecodeRepDist(tap.g, cp.maxDistance);
            // Bilinear footprint, expressed in full-resolution pixels:
            // near blocks contribute more than diagonal neighbors.
            float2 tapCenterFull = float2(hp) * 2.0f + 1.0f;
            float2 axisWeight = saturate(1.0f
                - abs(fullCenter - tapCenterFull) * 0.5f);
            float w = axisWeight.x * axisWeight.y
                * AoEdgeWeight(tapDist, centerDist, cp.sharpness);
            if (haveN)
                w *= AoNormalWeight(AoOctDecode(tap.zw), centerN);
            aoAcc += tap.r * w;
            wSum += w;
        }
    }
    float ao = (wSum > 1e-4f) ? aoAcc / wSum : 1.0f;
    // The intensity lerp moved here from the lighting shader (was
    // hot.aoIntensity) — identical formula, identical values.
    float aoEff = lerp(1.0f, saturate(ao), saturate(cp.intensity));

    float3 hdr = hdrTex.Load(int3(fullPx, 0)).rgb;
    float3 term = aoTermTex.Load(int3(fullPx, 0)).rgb;
    // Exact reconstruction: hdr == direct*occ + term + emissive/fog/...
    // => hdr - term*(1-aoEff) == direct*occ + term*aoEff + those (all
    // linear in between). Sanitize: a silhouette-weight mismatch (the
    // joint-bilateral aoEff vs the ao the export assumed — they agree to
    // fp noise on static scenes) could push a dark tap minutely negative.
    float3 outC = hdr - term * (1.0f - aoEff);
    OUT.outColor = float4(SanitizeHdr(outC), 1.0f);
    WriteAoSlices(OUT, fullPx, cp.envSpecTextureIndex, term, aoEff, false);
    return OUT;
}

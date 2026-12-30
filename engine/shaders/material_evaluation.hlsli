// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "material_coverage.hlsli"
// -------------------------------------------------------------------------
// Shared PBR material evaluator (the PBR Material Validation Debugger's
// Phase-2 "one evaluation site"): the EXACT material-input math of the lit
// body (default_lit_body.hlsli) — layered fetch, per-layer weight blending,
// the <0.004 insignificant-layer skip, glTF G/B metallic-roughness channel
// packing — lifted verbatim so the debugger reports the same effective
// values the lighting path consumes, instead of a disconnected texture
// inspector.
//
// Deliberate DIVERGENCE from the lit body (the point of the debugger):
// EvaluatePbrMaterial keeps the RAW pre-clamp metallic/roughness alongside
// the renderer-effective clamped pair (the lit body clamps roughness into
// [0.04, 1] and saturates metallic — an authored 0.01 roughness texture is
// invisible in the lit output but flags PBR_ROUGHNESS_CLAMPED here).
//
// Consumers (all pair through the DebugFs scene-pc FS family):
//   default_pbr_debug.frag.hlsl   — the six validation/readout views
//   default_sss_debug.frag.hlsl   — naive subsurface-scattering preview
//   default_hair_debug.frag.hlsl  — naive Kajiya-Kay hair preview
//   default_water_debug.frag.hlsl — naive water preview
//
// NOT included here (owned by the shading consumers, matching the split in
// the lit body): normal mapping, occlusion, emissive, decals — the lit
// body's ApplyForwardPlusDecals mutates the composed material AFTER this
// evaluation, so decal-modified values are Phase-2 follow-up work (the
// debugger reports the AUTHORED material today; documented limitation).
//
// Include AFTER common.hlsli (MaterialValues / textures / samplers / pc).
// -------------------------------------------------------------------------

#include "material_validation.hlsli"

// Bridge over the FS input: every consumer FS declares the SAME locations
// (the scene-pc FS family shape — see default_unlit.frag.hlsl), but HLSL
// has no structural typing between PSIn declarations, so the evaluator
// takes the three fields it needs through this tiny carrier.
struct PSInBridge
{
    float4 color; // COLOR0 — layer weights (layered) or albedo tint (plain)
    float2 uv;    // TEXCOORD0
};

// Layered-material fetch (the lit body's convention verbatim): layer 0 is
// this material; layers 1..3 come from layerMaterials.xyz (-1 = reuse
// layer 0); vertex color RGBA are the weights (normalized); enum-like
// state (shading model, alpha mode, cutout) always comes from layer 0.
static void PbrDebugFetchLayers(int materialId, PSInBridge IN,
    out MaterialValues ml0, out MaterialValues ml1,
    out MaterialValues ml2, out MaterialValues ml3,
    out bool layered, out float4 layerW)
{
    MaterialValues mat = pc.bMats.Get().mats[materialId];
    int layerMode = mat.layerMaterials.w;
    layered = (layerMode > 1);
    layerW = layered
        ? IN.color / max(IN.color.x + IN.color.y + IN.color.z + IN.color.w, 1e-6f)
        : float4(1.0f, 0.0f, 0.0f, 0.0f);
    ml0 = mat;
    ml1 = mat;
    ml2 = mat;
    ml3 = mat;
    if (layered)
    {
        int id1 = mat.layerMaterials.x;
        int id2 = mat.layerMaterials.y;
        int id3 = mat.layerMaterials.z;
        if (layerMode > 1 && id1 >= 0 && id1 < MAX_MATERIALS)
            ml1 = pc.bMats.Get().mats[id1];
        if (layerMode > 2 && id2 >= 0 && id2 < MAX_MATERIALS)
            ml2 = pc.bMats.Get().mats[id2];
        if (layerMode > 3 && id3 >= 0 && id3 < MAX_MATERIALS)
            ml3 = pc.bMats.Get().mats[id3];
    }
}

// Shared evaluator (see the header note): mirrors default_lit_body's
// material-input math, keeps raw + clamped values, packs validation bits.
EvaluatedPbrMaterial EvaluatePbrMaterial(int materialId, PSInBridge IN)
{
    EvaluatedPbrMaterial e;

    MaterialValues ml0, ml1, ml2, ml3;
    bool layered;
    float4 layerW;
    PbrDebugFetchLayers(materialId, IN, ml0, ml1, ml2, ml3, layered, layerW);
    e.layered = layered;
    e.layerWeights = layerW;

    // ---------------------------------------------------------------
    // Base color / alpha (layered: per-layer factors + samples blend by
    // weight, the <0.004 skip matching the lit body's fetch discipline).
    // ---------------------------------------------------------------
    float3 baseColorFactor = layered
        ? ml0.diffuse.rgb * layerW.x + ml1.diffuse.rgb * layerW.y
        + ml2.diffuse.rgb * layerW.z + ml3.diffuse.rgb * layerW.w
        : ml0.diffuse.rgb;
    float baseAlphaFactor = layered
        ? ml0.diffuse.a * layerW.x + ml1.diffuse.a * layerW.y
        + ml2.diffuse.a * layerW.z + ml3.diffuse.a * layerW.w
        : ml0.diffuse.a;

    float4 baseSample = float4(1, 1, 1, 1);
    if (!layered && ml0.tex.x >= 0)
    {
        baseSample = textures[NonUniformResourceIndex((uint) ml0.tex.x)]
            .Sample(samplers[0], IN.uv);
    }
    if (layered)
    {
        baseSample = float4(0, 0, 0, 0);
        int4 bcIdx = int4(ml0.tex.x, ml1.tex.x, ml2.tex.x, ml3.tex.x);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y
                : (li == 2) ? layerW.z : layerW.w;
            int idx = (li == 0) ? bcIdx.x : (li == 1) ? bcIdx.y
                : (li == 2) ? bcIdx.z : bcIdx.w;
            if (w < 0.004f)
                continue; // below RGBA8 quantization: skips the fetch (lit body)
            float4 s = float4(1, 1, 1, 1);
            if (idx >= 0)
                s = textures[NonUniformResourceIndex((uint) idx)]
                    .Sample(samplers[0], IN.uv);
            baseSample += s * w;
        }
    }

    // glTF chain: baseColor = factor * vertexColor * texture (layered:
    // the vertex color is consumed as weights, tint stays white).
    float3 vcolTint = layered ? float3(1.0f, 1.0f, 1.0f) : IN.color.rgb;
    e.baseColorLinear = baseColorFactor * vcolTint * baseSample.rgb;
    // Preserve glTF COLOR_0 alpha, including baked seam-ribbon edge fade.
    e.alpha = TM_CoverageAlpha(baseAlphaFactor, baseSample.a, layered ? 1.0f : IN.color.a);

    // ---------------------------------------------------------------
    // Metallic-roughness (glTF packing: G = roughness, B = metallic;
    // layered: per-layer factors AND samples blend by weight — the lit
    // body's (Sum w*f) * (Sum w*s) form).
    // ---------------------------------------------------------------
    float metallicFactor = layered
        ? ml0.params.y * layerW.x + ml1.params.y * layerW.y
        + ml2.params.y * layerW.z + ml3.params.y * layerW.w
        : ml0.params.y;
    float roughnessFactor = layered
        ? ml0.params.z * layerW.x + ml1.params.z * layerW.y
        + ml2.params.z * layerW.z + ml3.params.z * layerW.w
        : ml0.params.z;

    float roughMult = 1.0f;
    float metalMult = 1.0f;
    if (!layered && ml0.tex.y >= 0)
    {
        float4 mrSample = textures[NonUniformResourceIndex((uint) ml0.tex.y)]
            .Sample(samplers[0], IN.uv);
        roughMult = MaterialChannelSample(mrSample, MaterialChannelIndex(ml0.tex2.w, 4u, 1));
        metalMult = MaterialChannelSample(mrSample, MaterialChannelIndex(ml0.tex2.w, 6u, 2));
    }
    if (layered)
    {
        roughMult = 0.0f;
        metalMult = 0.0f;
        int4 mIdx = int4(ml0.tex.y, ml1.tex.y, ml2.tex.y, ml3.tex.y);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y
                : (li == 2) ? layerW.z : layerW.w;
            int idx = (li == 0) ? mIdx.x : (li == 1) ? mIdx.y
                : (li == 2) ? mIdx.z : mIdx.w;
            if (w < 0.004f)
                continue;
            float2 gb = float2(1.0f, 1.0f);
            if (idx >= 0)
                {
                    float4 sampleMR = textures[NonUniformResourceIndex((uint) idx)]
                        .Sample(samplers[0], IN.uv);
                    int selectors = li == 0 ? ml0.tex2.w : li == 1 ? ml1.tex2.w : li == 2 ? ml2.tex2.w : ml3.tex2.w;
                    gb = float2(MaterialChannelSample(sampleMR, MaterialChannelIndex(selectors, 4u, 1)),
                        MaterialChannelSample(sampleMR, MaterialChannelIndex(selectors, 6u, 2)));
                }
            roughMult += gb.x * w;
            metalMult += gb.y * w;
        }
    }

    // RAW resolved values BEFORE the renderer's clamps.
    e.rawRoughness = roughnessFactor * roughMult;
    e.rawMetallic = metallicFactor * metalMult;

    return ValidatePbrMaterial(e);
}

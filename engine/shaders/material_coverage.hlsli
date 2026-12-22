// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// THE SHARED MATERIAL COVERAGE EVALUATOR.
//
// One coverage-alpha computation + one MASK/dithered-BLEND keep test, used
// by every surface that must agree on which geometry survives a cutout:
//   - the masked depth prepass (shadow_body.hlsli),
//   - the thin G-buffer masked twin (gbuffer_masked.frag.hlsl),
//   - the lit body (default_lit_body.hlsli),
//   - EvaluatePbrMaterial (material_evaluation.hlsli),
//   - every shading debug FS (default_unlit / pbr / cascade / ... / uvflat0).
//
// Invariant: for the same instance and pixel, switching a Lit view to a
// shading debug view must NOT change which geometry samples survive. Hand
// copies of this logic drifted (the debug FS dropped the vertex-color alpha
// factor), so it is now ONE function.
//
// Requires common.hlsli (DitherKeep) to be included first.

#ifndef TM_MATERIAL_COVERAGE_HLSLI
#define TM_MATERIAL_COVERAGE_HLSLI

// Coverage alpha = baseColorFactor.a * baseColorTexel.a * vertexColor.a.
// Layered materials pass colorAlpha = 1.0 (the per-layer alpha has already
// been folded into factorAlpha by the caller).
float TM_CoverageAlpha(float factorAlpha, float texelAlpha, float colorAlpha) {
    return factorAlpha * texelAlpha * colorAlpha;
}

// Layered-material coverage alpha (the lit body's convention verbatim): the
// vertex-color RGBA are LAYER WEIGHTS, layer 0 is the draw's own material and
// layers 1..3 come from layerMaterials.xyz. Per-layer diffuse.a (the factor)
// and baseColor-texture .a (the cutout shape) blend by weight, and the vertex
// color is consumed as WEIGHTS so its alpha does NOT multiply (colorAlpha 1.0).
// The depth prepass + G-buffer must run the SAME blend or masked layered
// materials punch holes in depth/G-buffer that the lit image does not — the
// "behind objects show through in the shape of a texture" corruption.
float TM_LayeredCoverageAlpha(uint materialId, float4 color, float2 uv) {
    MaterialValues mat = pc.bMats.Get().mats[materialId];
    const int layerMode = mat.layerMaterials.w;
    const bool layered = (layerMode > 1);
    const float4 layerW = layered
        ? color / max(color.x + color.y + color.z + color.w, 1e-6f)
        : float4(1.0f, 0.0f, 0.0f, 0.0f);
    MaterialValues ml0 = mat, ml1 = mat, ml2 = mat, ml3 = mat;
    if (layered) {
        const int id1 = mat.layerMaterials.x;
        const int id2 = mat.layerMaterials.y;
        const int id3 = mat.layerMaterials.z;
        if (layerMode > 1 && id1 >= 0 && id1 < MAX_MATERIALS)
            ml1 = pc.bMats.Get().mats[id1];
        if (layerMode > 2 && id2 >= 0 && id2 < MAX_MATERIALS)
            ml2 = pc.bMats.Get().mats[id2];
        if (layerMode > 3 && id3 >= 0 && id3 < MAX_MATERIALS)
            ml3 = pc.bMats.Get().mats[id3];
    }
    const float factorAlpha = layered
        ? ml0.diffuse.a * layerW.x + ml1.diffuse.a * layerW.y
        + ml2.diffuse.a * layerW.z + ml3.diffuse.a * layerW.w
        : ml0.diffuse.a;
    float texelAlpha = 1.0f;
    if (!layered) {
        if (ml0.tex.x >= 0)
            texelAlpha = textures[NonUniformResourceIndex((uint)ml0.tex.x)]
                             .Sample(samplers[0], uv)
                             .a;
    } else {
        texelAlpha = 0.0f;
        const int4 bcIdx = int4(ml0.tex.x, ml1.tex.x, ml2.tex.x, ml3.tex.x);
        [unroll]
        for (int li = 0; li < 4; ++li) {
            const float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y
                : (li == 2) ? layerW.z : layerW.w;
            const int idx = (li == 0) ? bcIdx.x : (li == 1) ? bcIdx.y
                : (li == 2) ? bcIdx.z : bcIdx.w;
            if (w < 0.004f)
                continue;
            float a = 1.0f;
            if (idx >= 0)
                a = textures[NonUniformResourceIndex((uint)idx)]
                        .Sample(samplers[0], uv)
                        .a;
            texelAlpha += a * w;
        }
    }
    return TM_CoverageAlpha(factorAlpha, texelAlpha, layered ? 1.0f : color.a);
}

// Match Material::isCutout(). KHR_materials_unlit can use alphaMode MASK
// while retaining its unlit shading model.
bool TM_IsCutout(float shadingModel, float alphaMode) {
    return alphaMode == 1.0f || shadingModel == 2.0f;
}

// Return false for discarded cutouts and screen-door BLEND samples.
bool TM_CoverageKeep(float coverageAlpha,
                     float alphaCutoff,
                     float shadingModel,
                     float alphaMode,
                     bool dithered,
                     float2 clipPos) {
    if (TM_IsCutout(shadingModel, alphaMode) && coverageAlpha < alphaCutoff)
        return false;
    if (alphaMode == 2.0f && dithered && !DitherKeep(coverageAlpha, clipPos))
        return false;
    return true;
}

#endif // TM_MATERIAL_COVERAGE_HLSLI

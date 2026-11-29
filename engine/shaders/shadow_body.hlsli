// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Alpha-tested shadow/depth FS body for cutout (MASK) materials, shared by
// shadow.frag.hlsl and shadow_rev.frag.hlsl.
//
// The shader only discards fragments whose baseColor alpha is under the
// material cutoff, so foliage casts leaf-shaped shadows / leaves
// leaf-shaped holes in depth. Lighting, normal mapping etc. are
// intentionally skipped.
//
// Conservative depth: the entry file picks the mode matching its pipeline
// depth convention, which lets the driver run the depth test BEFORE this
// shader even though it may discard. Occluded masked fragments (e.g. deep
// foliage layers after the temporal seed primed depth) then die without the
// baseColor fetch. The written value is the passthrough interpolated depth,
// so the bound is trivially satisfied; depth writes still happen only for
// surviving (non-discarded) fragments — this is NOT early_fragment_tests,
// which would write depth for discarded hole texels and punch black holes.
//
//   SHADOW_NORMAL_Z defined : normal-Z passes (shadow cascades / spot
//                             atlases, clear 1.0 + LessEqual) ->
//                             SV_DepthGreaterEqual (never farther).
//   otherwise               : reversed-Z passes (Forward+ prepass, temporal
//                             seed, remainder; clear 0 + GreaterEqual) ->
//                             SV_DepthLessEqual (never nearer, raw float).

#include "material_coverage.hlsli"

struct ShadowPSIn
{
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    // Dither-on-closeup inputs (TransformHierarchy::ditherCloseup; the flat flag from
    // shadow.vert's pc word / the gfx seed twins' Draw-ring bit, + the
    // world position for the per-pixel camera-distance factor — the MAIN
    // camera is the fade's anchor even in light-view passes). Declared by
    // the FS; the VS twins (shadow.vert / gfxseedmasked / gfxshadowseed-
    // masked) deliver both.
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    // EXPLICIT location 8 (all ditherCloseup declarations pin it now -
    // see default_lit_body.hlsli's note; the sequential assignment made
    // this one land on 5/6 depending on the stripped members).
    [[vk::location(8)]] nointerpolation uint ditherCloseup : TEXCOORD7;
#ifdef GPU_SCENE_MASKED_DEPTH
    [[vk::location(11)]] float3 cameraRelativePos : TEXCOORD10;
#endif
#if defined(GPU_SCENE_MASKED_DEPTH) || defined(GPU_SCENE_SHADOW_MASKED)
    [[vk::location(7)]] nointerpolation uint meshMaterial : TEXCOORD5;
#endif
};

#if defined(SHADOW_NORMAL_Z)
struct ShadowPSOut
{
    float outDepth : SV_DepthGreaterEqual;
};
#else
struct ShadowPSOut
{
    float outDepth : SV_DepthLessEqual;
};
#endif

ShadowPSOut mainPS(float4 clipPos : SV_Position, ShadowPSIn IN)
{
    ShadowPSOut OUT;

    // Dither-on-closeup (TransformHierarchy::ditherCloseup; see common.hlsli Closeup-
    // DitherKeep): the depth screen-doors in step with the lit pass's
    // fade, so the holes keep the REAL background depth (solid depth
    // would leave black holes through the fading subtree) and the
    // subtree's shadow fades with it. The eye is the MAIN camera's (the
    // fade follows what the camera sees, not the light), reached through
    // the FrameUniforms this FS already reads below. First: discarded
    // fragments skip the material fetch entirely.
    if (IN.ditherCloseup != 0u)
    {
#ifdef GPU_SCENE_MASKED_DEPTH
        if (!CloseupDitherKeepCameraRelative(IN.cameraRelativePos, clipPos.xy))
            discard;
#else
        FrameUniforms frameD = pc.frameUniforms.Get();
        if (!CloseupDitherKeep(IN.worldPos, frameD.cameraPos, clipPos.xy))
            discard;
#endif
    }
    // Window-depth guard: SV_Position.z can leave [0,1] (or go NaN) when
    // the VS z-squash clamp (shadow.vert: clip.z = max(z, 0) so casters
    // behind the light's near plane rasterize) meets w-crossing triangles —
    // z/w interpolates outside the range or hits 0/0. The conservative
    // SV_Depth write bypasses hardware depth clamping, so a raw garbage
    // value lands in the depth buffer and every depth consumer downstream
    // (SSR trace, volumetric march) samples it. Clamp into range,
    // NaN-safe: the fallback sits on the FAR side of the convention so
    // the conservative bound stays satisfied (never nearer in reverse-Z,
    // never farther in normal-Z).
    float d = clipPos.z;
#if defined(SHADOW_NORMAL_Z)
    OUT.outDepth = (d >= 0.0f && d <= 1.0f) ? d : 1.0f;
#else
    OUT.outDepth = (d >= 0.0f && d <= 1.0f) ? d : 0.0f;
#endif

#if defined(GPU_SCENE_MASKED_DEPTH) || defined(GPU_SCENE_SHADOW_MASKED)
    MaterialValues mat = pc.bMats.Get().mats[IN.meshMaterial];
#else
    MaterialValues mat = pc.bMats.Get().mats[pc.materialId];
#endif

    const float alphaCutoff = mat.params.x;
    // COLOR_0.a (vertex-color alpha) is part of coverage on BOTH legs: the
    // direct vertex shader emits COLOR0 and the lit Main pass consumes it,
    // so the legacy depth/shadow silhouette must too — the old 1.0 fallback
    // made masked holes disagree with the lit image (wrong silhouettes).
    const float colorAlpha = IN.color.a;
    float texelAlpha = 1.0f;
    const int baseColorIdx = mat.tex.x;
    if (baseColorIdx >= 0)
    {
        const uint slot = (uint)baseColorIdx;
        texelAlpha = textures[NonUniformResourceIndex(slot)].Sample(samplers[0], IN.uv).a;
    }
    const float baseAlpha = TM_CoverageAlpha(mat.diffuse.a, texelAlpha, colorAlpha);

    // Masked (shadingModel == 2) materials: alpha-cutoff test. Gated on the
    // SHADING MODEL, not "alphaMode != Blend" — an Opaque material
    // (shadingModel 0, alphaMode 0) that reaches this leg via the dither-fade
    // routing must NOT alpha-test (the "holes on opaque meshes" regression).
    // TM_CoverageKeep is the ONE keep test shared with the G-buffer, lit and
    // debug FS, so every consumer agrees on which samples survive.
    const float shadingModelF = mat.params.w;
    const float alphaModeF = mat.params2.w;
    if (!TM_CoverageKeep(baseAlpha, alphaCutoff, shadingModelF, alphaModeF,
                         pc.pad_pc == 0, clipPos.xy))
        discard;

    return OUT;
}

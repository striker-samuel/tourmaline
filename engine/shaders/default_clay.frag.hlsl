// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "light.hlsli"
#include "common.hlsli"
#include "shadows.hlsli"
#include "material_coverage.hlsli"
#include "environment.hlsli"
#include "ddgi_surface.hlsli"
#include "local_lighting.hlsli"

// Gray clay debug view (combo/env only — no free F-key; see ViewMode::Clay):
// a uniform neutral-gray Lambert material (sun + local lamps + diffuse GI, no textures,
// no specular, no emissive) so the geometry FORM and lighting read without
// albedo noise — the lookdev "clay render" discipline. Pairs with the flat
// FS family contract: same PSIn as default_unlit over default.vert (direct
// fallback leg) and gfxfiltered.vert (GPU-driven leg) — see
// AppResources::debugPrograms. MASK cutout + closeup dither DO run here
// (mirrored from default_unlit, the family's silhouette keeper).
//
// Real physical-units lighting like the POM view: the output stays in HDR
// (sun + sky) and survives the tonemap chain — no 1/exposure debug
// pre-scale. NO fog: debug views stay unfogged by discipline (flat
// readouts must not be Beer-Lamberted — see DebugVisualizationActive,
// which also keeps the volumetric/SSR composites off these pixels).

struct PSIn
{
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(4)]] float4 tangent : TANGENT;
    [[vk::location(7)]] nointerpolation uint meshMaterial : TEXCOORD5;
    // ALL inputs carry EXPLICIT locations (DXC rejects partial explicit
    // assignment; see default_unlit.frag.hlsl's note). The locations the
    // FS does not consume (lightmapUv 5 / lmChunk 6) stay undeclared -
    // decorations of the declared set must match the VS exactly.
    [[vk::location(8)]] nointerpolation uint ditherCloseup : TEXCOORD7;
    [[vk::location(10)]] nointerpolation uint lightLayerMask : TEXCOORD9;
    bool isFrontFace : SV_IsFrontFace;
};

struct PSOut
{
    float4 outColor : SV_Target;
};

PSOut mainPS(float4 clipPos : SV_Position, PSIn IN)
{
    PSOut OUT;

    MaterialValues mat = pc.bMats.Get().mats[IN.meshMaterial];

    // Match the lit path's closeup dissolve (default_unlit's block,
    // verbatim): a flagged subtree must screen-door away here too or it
    // renders SOLID in this view while it dissolves in lit.
    if (IN.ditherCloseup != 0u)
    {
        FrameUniforms frameEarly = pc.frameUniforms.Get();
        FramePSHot hotEarly = frameEarly.frameHot.Get();

        if (!CloseupDitherKeep(IN.worldPos - hotEarly.cameraPos, clipPos.xy, mat))
            discard;
    }

    // Masked cutout + dithered Blend (matches lit/unlit): the ONE keep
    // test, so masked cutouts keep their authored silhouette instead of
    // drawing transparent texels as solid clay.
    const float alphaCutoff = mat.params.x;
    const float shadingModelF = mat.params.w;
    const float alphaModeF = mat.params2.w;
    const bool ditheredTransp = (pc.pad_pc == 0);

    // A painted layer's fourth weight is not opacity. Evaluate cutout and
    // blend coverage exactly as the masked depth pass does.
    const float baseAlpha = TM_LayeredCoverageAlpha(IN.meshMaterial, IN.color, IN.uv);
    if (!TM_CoverageKeep(baseAlpha, alphaCutoff, shadingModelF, alphaModeF,
                         ditheredTransp, clipPos.xy))
        discard;

    FrameUniforms frame = pc.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;

    // Interpolated world-space geometric normal. The pipeline is always
    // back-face cull, so isFrontFace is constant true here (declared for
    // interface parity with the family; the two-sided flip still honours
    // authored materials like the shaded previews).
    float3 n = normalize(IN.normal);
    if (FlipMaterialNormal(mat, IN.isFrontFace))
        n = -n;

    // Match the diffuse albedo used for the probe-only view.
    const float3 clay = 0.72f;

    // Shadowed Lambert diffuse plus indirect light. The sun rides the env
    // block (same values the lit path's sky/IBL read), so the clay's form
    // and terminator match F1 without textures or specular.
    const float3 sunDir = normalize(env.sunDirection.xyz + 1e-9f);
    const float ndl = max(dot(n, sunDir), 0.0f);
    Light sun = pc.bLights.Get().lights[0];
    float visibility = (asuint(sun.flags) & IN.lightLayerMask) != 0u ? 1.f : 0.f;
    if (visibility > 0.f && ndl > 0.f && pc.numCascades > 0 && sun.shadow_map_index >= 0)
        visibility = GetShadowFactorCascadedFromPC(pc.comparisonSamplerId, IN.worldPos, n, sun);
    const float3 sunLight = env.sunColor.rgb * max(env.sunColor.w, 0.0f) * (ndl * visibility);
    const float3 sky = .96f * DdgiSurfaceDiffuse(frame, IN.worldPos, n, n, EvaluateIrradiance(n, env));

    const float3 lamps = LocalDiffuseIrradiance(frame, pc.fpLights, pc.fpLightCount,
        (uint2)clipPos.xy, IN.worldPos, n, 0.f, IN.lightLayerMask);
    float3 color = clay * ((sunLight + lamps) / DDGI_PI + sky);

    // Surviving dithered samples are opaque. Preserve fractional coverage
    // for the sorted BLEND pass, including glazing and feathered decals.
    const bool blended = alphaModeF == 2.0f && !ditheredTransp;
    OUT.outColor = float4(SanitizeHdr(color), blended ? baseAlpha : 1.0f);
    return OUT;
}

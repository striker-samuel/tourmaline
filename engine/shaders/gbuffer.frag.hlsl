// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "common.hlsli"
#include "gbuffer_output.hlsli"
#ifdef PLACEMENT_GBUFFER
#include "placement_canopy.hlsli"
#endif

// Thin G-buffer writer (SSSR-style receiver layer — see
// Rendergraph/ssr.h + ssr.frag.hlsl): pairs with default.vert.hlsl
// (same VS as the lit path, so the world normal arrives interpolated
// at location 3; the scene push carries materialId + bMats).
//
// Output (RGBA8_UNorm, the "thin G-buffer" AMD SSSR consumes):
//   R,G = octahedral-encoded world surface normal (geometric — the
//         macro surface shape the depth-derivation used to approximate,
//         piecewise-planar per triangle = the wireframe source; the
//         real interpolated normal is smooth by construction)
//   B   = material roughness (continuous — drives the trace's
//         (1-r)^2 gloss fade + the r^2 cone jitter)
//   A   = continuous metallic (0..1, RGBA8 quantized; used for Fresnel F0)
// Layer 2 (SV_Target1, the F0-CHROMA layer — the RGBA8 route of the
// material-id discussion): RGB = the metal F0 tint (baseColorFactor x
// the baseColor texel — the gold brocade's reflections come out GOLD,
// not the white-mirror approximation the trace's flat F0=1 tinted
// everything; the banner gold is PER-TEXEL, in the baseColor texture,
// so the texel tap is the payload that tints correctly), A =
// a material key (0..253 = material, 254 = two-sided crown, 255 =
// unindexed). Clear (1,1,1,0) =
// white chroma + material 0 = exactly today's flat behavior.
//
// Bound in the Forward+ depth prepass Phase 1 (solid) so the G-buffer
// costs a fragment shader and two RGBA8 writes on a pass that already
// rasterizes every opaque surface — Main is untouched. Phase 2 (MASK
// cutout) uses gbuffer_masked.frag (this + the alpha test). Clear
// value (0.5, 0.5, 1, 0) decodes as normal +Z, roughness 1 (matte),
// metal 0 — "no data" reads as a safe non-reflector (split frames keep
// last frame's values via LoadOp::Load: static normals never change).

struct PSIn
{
#ifdef PLACEMENT_GBUFFER
    float4 position : SV_Position;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(0)]] float3 color : COLOR0;
    [[vk::location(4)]] float4 tangent : TANGENT;
    [[vk::location(5)]] float3 cardOffset : TEXCOORD3;
    [[vk::location(9)]] float2 alternateB : TEXCOORD8;
    [[vk::location(10)]] float2 alternateC : TEXCOORD9;
    [[vk::location(11)]] nointerpolation float4 split : TEXCOORD10;
#endif
    // Location 1 = default.vert's uv (material texture coordinates — the
    // metallicRoughness tap below needs them); location 3 = the world
    // normal output (explicit so the FS interface can be a subset of
    // the VS outputs).
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    // The lit family's double-sided flip (default_lit_body.hlsli): the
    // masked phases bind material-following cull (None for cutout cloth),
    // so back-facing fragments reach here carrying away-pointing
    // interpolated normals. The G-buffer MUST flip like the lit FS or the
    // stored oct normal is inside-out for those faces and every
    // G-buffer consumer (the SSR/SSGI traces) marches reflections off
    // inverted normals — "broken cloth normals, one side of the scene".
    bool isFrontFace : SV_IsFrontFace;
#ifdef GPU_SCENE_GBUFFER
    // Raster work fetch forwards the world material through location 7;
    // unlike the legacy direct draw, no per-item CPU material push exists.
    [[vk::location(7)]] nointerpolation uint materialId : TEXCOORD5;
#endif
};

GbufferOutput mainPS(PSIn IN)
{
#ifdef GPU_SCENE_GBUFFER
    const uint materialId = IN.materialId;
#else
    const uint materialId = pc.materialId;
#endif
#ifdef PLACEMENT_GBUFFER
    // Untextured placement draws use vertex tint and have no material table row.
    if (materialId == 0xffffffffu)
        return EncodeGbuffer(normalize(IN.normal) * (IN.isFrontFace ? 1.0f : -1.0f),
                             1.0f, 0.0f, IN.color, materialId);
#endif
    MaterialValues mat = pc.bMats.Get().mats[materialId];
    // glTF metallicRoughness: the params are FACTORS, the final values
    // are factor x texture (G=roughness, B=metallic — the same tap the
    // lit path's non-layered branch does). The old writer stored the
    // bare factor, and a pak whose factors are all 1.0 (the common
    // multiplier default) read as a fully matte scene — the classify
    // then correctly emitted zero rays and SSR silently died.
    float roughness = mat.params.z;
    float metallic = mat.params.y;
#ifdef PLACEMENT_GBUFFER
    const bool canopy = IN.color.r < 0;
    CrownSampling sampling;
    IN.uv = CrownSelect(IN.uv, IN.alternateB, IN.alternateC, IN.split, IN.position.xy,
                        mat.tex.x, sampling.gradients);
    sampling.bias = CrownMipBias(IN.uv, IN.color, IN.cardOffset);
    // The placement VS tail overlays prevModel. Its cullFlags (byte 220)
    // select the canopy and octahedral atlas for the entire draw. Both
    // solid trees and cards can reject coverage before reading detail
    // and normals. Snow geometry uses the full surface path below.
    const uint drawFlags = asuint(pc.prevModel[1].w);
    const bool card = (drawFlags & 0x40000000u) != 0u;
    [branch] if ((drawFlags & 0x80000000u) != 0u && IN.color.g < 2.f &&
                 all(mat.tex.xyz >= 0) &&
                 (asuint(mat.emissiveFactor.w) & MATERIAL_VEGETATION) != 0u)
    {
        // materialId is a push constant. Reject uncovered pixels before
        // fetching the other two maps or evaluating seasonal shading.
        float4 base = SampleCrown(textures[uint(mat.tex.x)], IN.uv, sampling);
        if (!PlacementCrownCovered(mat, base.a, IN.uv, IN.color, IN.position, IN.cardOffset))
            discard;
        float4 detail = SampleCrown(textures[uint(mat.tex.y)], IN.uv, sampling);
        float3 n = PlacementCrownNormal(mat, normalize(IN.normal), IN.tangent, IN.uv, sampling, card);
        float3 pigment = saturate(saturate(mat.diffuse.rgb) * base.rgb);
        float accent;
        pigment = saturate(PlacementCrownTint(pigment, IN.color.b, detail.a, pc.frameUniforms, accent));
        float snow = PlacementCrownSnow(pc.frameUniforms.Get().snowLine, IN.worldPos.y,
                                        detail.b, detail.r, card ? 0.f : IN.cardOffset.x, n, pigment);
        return EncodeGbuffer(n, lerp(roughness * detail.g, .88f, snow), metallic, pigment, materialId, true);
    }
    float leafMask = -1.f;
    float crownAO = 1.f;
    float spray = -1.f;
#endif
    // Layer 2 (the F0 chroma — see the header): baseColorFactor x the
    // baseColor texel (the SAME tap the lit path's base color does —
    // the banner's gold is per-texel; the factor alone is a flat gray
    // that would gray the reflections), A = material key. No baseColor texture =
    // the factor alone (the flat material color).
    float3 f0Chroma = saturate(mat.diffuse.rgb);
    const int baseColorIdx = mat.tex.x;
    if (baseColorIdx >= 0)
    {
        Texture2D baseTex =
            textures[NonUniformResourceIndex((uint)baseColorIdx)];
#ifdef PLACEMENT_GBUFFER
        float4 baseTexel = SampleCrown(baseTex, IN.uv, sampling);
        if (canopy && !PlacementCrownCovered(mat, baseTexel.a, IN.uv, IN.color, IN.position, IN.cardOffset))
            discard;
#else
        float4 baseTexel = baseTex.Sample(samplers[0], IN.uv);
#endif
        f0Chroma = saturate(f0Chroma * baseTexel.rgb);
    }
    const int mrIdx = mat.tex.y;
    if (mrIdx >= 0)
    {
        Texture2D mrTex = textures[NonUniformResourceIndex((uint)mrIdx)];
#ifdef PLACEMENT_GBUFFER
        float4 mrSample = SampleCrown(mrTex, IN.uv, sampling);
#else
        float4 mrSample = mrTex.Sample(samplers[0], IN.uv);
#endif
        roughness *= mrSample.g;
#ifdef PLACEMENT_GBUFFER
        if (canopy && (asuint(mat.emissiveFactor.w) & MATERIAL_VEGETATION) != 0u)
        {
            leafMask = mrSample.a;
            crownAO = mrSample.r;
            spray = mrSample.b;
        }
        else
#endif
            metallic *= mrSample.b;
    }
    float3 n = normalize(IN.normal);
#ifdef PLACEMENT_GBUFFER
    bool snowSolid = canopy && IN.color.g >= 2.f;
    if (snowSolid)
        roughness = .88f;
    else if (canopy)
        n = PlacementCrownNormal(mat, n, IN.tangent, IN.uv, sampling, IN.color.g < 0.f);
    else
#endif
    if (FlipMaterialNormal(mat, IN.isFrontFace))
        n = -n; // the lit family's back-face flip (see PSIn)
#ifdef PLACEMENT_GBUFFER
    if (snowSolid)
        f0Chroma = PlacementSnowPigment(n, IN.cardOffset, IN.color.g > 3.5f);
    else if (canopy)
    {
        float mask = leafMask < 0 ? PlacementLeafMask(f0Chroma) : leafMask;
        float accent;
        f0Chroma = saturate(PlacementCrownTint(f0Chroma, IN.color.b, mask, pc.frameUniforms, accent));
        float snow = PlacementCrownSnow(pc.frameUniforms.Get().snowLine, IN.worldPos.y, spray < 0.f ? mask : spray,
                                        crownAO, IN.color.g >= 0.f ? IN.cardOffset.x : 0.f, n, f0Chroma);
        roughness = lerp(roughness, .88f, snow);
    }
    return EncodeGbuffer(n, roughness, metallic, f0Chroma, materialId, canopy);
#else
    return EncodeGbuffer(n, roughness, metallic, f0Chroma, materialId);
#endif
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Main forward lighting fragment body, shared by:
//   default_lit.frag.hlsl       (classic alpha-test discard)
//   default_lit_a2c.frag.hlsl   (ALPHA_TO_COVERAGE: coverage from output
//                                alpha, zero discard in the module so the
//                                driver keeps early-Z; bound ONLY for
//                                Masked materials in 2x MSAA Main)
// Entry files include light/common/environment/sggi first and define (or
// not) ALPHA_TO_COVERAGE before including this body.

#include "material_coverage.hlsli"
#include "ddgi_sample.hlsli"
#include "ssprobes_common.hlsli"
#include "placement_ground.hlsli"
#include "cloud_layers.hlsli"
#include "canopy_lighting.hlsli"

// Material fetch override (mesh-shader path): the mesh FS twin feeds
// per-draw material through a flat varying (one dispatch covers many
// materials, so the per-range pc.materialId push cannot work there).
// Default = the classic push; the mesh twin defines GFX_MATERIAL_ID as
// (IN.meshMaterial) before including this body.
#ifndef GFX_MATERIAL_ID
#define GFX_MATERIAL_ID (pc.materialId)
#endif
// The mesh FS twin declares its own PSIn (extra TEXCOORD5 material) and
// defines GFX_MESH_PSIN to skip this one.
#ifndef GFX_MESH_PSIN
struct PSIn
{
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(4)]] float4 tangent : TANGENT;
    [[vk::location(5)]] float2 lightmapUv : TEXCOORD3; // lightmap UV (uv2 stream)
    // Lightmap chunk (flat, per-draw; 0xFFFFFFFF = none —
    // dynamic/unbaked draws sample the 3D probe grids instead).
    [[vk::location(6)]] nointerpolation uint lmChunk : TEXCOORD4;
    // Dither-on-closeup flag (flat, per-draw; TransformHierarchy::
    // ditherCloseup — see common.hlsli CloseupDitherKeep). Both paths
    // deliver it: default.vert forwards the direct legs' pc word, the
    // filtered VS / mesh MS forward the Draw ring's flag bit.
    // ALL inputs carry EXPLICIT locations (DXC rejects partial explicit
    // assignment): without them DXC assigns sequentially by declaration
    // order, which made this member land on 7 (after stripping) while
    // the vertex shaders write 8 - the FS read an UNWRITTEN location
    // (garbage) and the closeup dissolve fired on unflagged draws
    // ("too strong, starts too early"). gbuffer_masked already pinned 8.
    [[vk::location(8)]] nointerpolation uint ditherCloseup : TEXCOORD7;
    // The resolved per-draw material userdata (flat, per-draw; see
    // lit_hooks_api.hlsli): the hooks' runtime input. Both paths deliver
    // it exactly like ditherCloseup (direct pc byte 244 / Draw ring
    // misc3.x), pinned at EXPLICIT location 9 for the same reason.
    [[vk::location(9)]] nointerpolation uint userData : TEXCOORD8;
    [[vk::location(10)]] nointerpolation uint lightLayerMask : TEXCOORD9;
    bool isFrontFace : SV_IsFrontFace;
};
#endif
// NOTE: deliberately NO SV_Depth output. Bench data (RTX 5070 Ti, bistro
// foliage view): DepthReplacing routes Main's depth writes through the
// post-shader path for every material — in 2x MSAA that costs early-write
// on ALL opaque geometry (~+6ms), and in 1x Main depth is read-only so the
// declared bound buys nothing (drivers already early-test demote-discard).
// Conservative depth stays on the discard+write passes (shadow_body) where
// seeded depth can pre-reject masked fragments.
struct PSOut
{
    float4 outColor : SV_Target;
    // SSGI AO export (target1): the summed AO-sensitive lighting, PRE-AO —
    // the SSGI compose pass reconstructs hdr - aoTerm*(1-aoEff) exactly
    // (ssao_compose.frag.hlsl). Every early return below writes 0:
    // unwritten MRT attachment content is undefined.
    float4 outAoTerm : SV_Target1;
    // SSR ENV-SPECULAR EXPORT (target2): the environment/probe specular
    // term as it sits in outColor — the exact slice the SSR composite
    // REPLACES on a hit (the energy-conserving swap: base + conf *
    // (ssrLayer - envSpec) instead of stacking the true reflection on
    // top of the IBL approximation of the same integral). Exports the
    // FINAL ambientSpec (post envVis / GI-specular crossovers / far-LOD
    // gates) x occlusion — the same depth it holds in the aoTerm above,
    // so the AO compose's aoEff scaling (the paired second attachment
    // on the compose pass) keeps it tracking the base exactly. RGB =
    // the term, A unused (0). Every early return writes 0 (the flat
    // debug views leave it at the clear; SSR is gated off under debug
    // views anyway).
    float4 outEnvSpec : SV_Target2;
};

// Must be defined after common.hlsli symbols
#include "shadows.hlsli"
// JHFAA-style shading-normal validity correction (experimental, frame-
// flag gated — see the file header + docs/jhfaa_normal_fix.md).
#include "shading_normal_fix.hlsli"
#include "gpu_platform.hlsli"
// The lit-hook API (docs/shader_library_design.md): typed structs +
// PROTOTYPES only. The entry wrapper's include chain defines the actual
// implementation BEFORE this body (lit_hooks_default.hlsli for the
// engine's StandardLit family; a project hook library for ProjectLit) —
// a wrapper that ships no implementation fails the DXC compile loudly
// at the call sites below (undefined function), never a silent
// stock-shading fallback.
#include "lit_hooks_api.hlsli"

static const float PI = 3.14159265359f;

// Color-preserving shadow compression below 10% of open sky.
// Zero energy stays black. Cap gain to limit noise in deep shade.
float ProbeShadowGain(float3 E, float skyIntensity) {
    const float luma = dot(E, float3(0.2126f, 0.7152f, 0.0722f));
    const float pivot = 0.1f * PI * max(0.0f, skyIntensity);
    return clamp(sqrt(pivot / max(luma, 1e-5f)), 1.0f, 16.0f);
}

// -------------------------------------------------------------------------
// Nsight diagnostic switch: compile the entire baked-GI family out to test
// register pressure / local-memory spills. Set to 0 to restore production GI.
// -------------------------------------------------------------------------
#ifndef TEST_DISABLE_BAKED_GI
#define TEST_DISABLE_BAKED_GI 1
#endif

// -------------------------------------------------------------------------
// PBR helpers – Cook-Torrance microfacet
// -------------------------------------------------------------------------

float DistributionGGX(float3 N, float3 H, float roughness)
{
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0f);
    float NdotH2 = NdotH * NdotH;
    float denom = (NdotH2 * (a2 - 1.0f) + 1.0f);
    denom = PI * denom * denom;
    return a2 / max(denom, 1e-7f);
}

float GeometrySchlickGGX(float NdotV, float roughness)
{
    float r = roughness + 1.0f;
    float k = (r * r) / 8.0f;
    float denom = NdotV * (1.0f - k) + k;
    return NdotV / max(denom, 1e-7f);
}

float GeometrySmith(float3 N, float3 V, float3 L, float roughness)
{
    float NdotV = max(dot(N, V), 0.0f);
    float NdotL = max(dot(N, L), 0.0f);
    float ggx1 = GeometrySchlickGGX(NdotV, roughness);
    float ggx2 = GeometrySchlickGGX(NdotL, roughness);
    return ggx1 * ggx2;
}

// A zero second width selects ordinary GGX. Both lobes share Fresnel
// and the Cook-Torrance denominator, but each needs its own visibility.
float DirectGGX(float3 N, float3 H, float3 V, float3 L, float roughness, float skinWide)
{
    float dg = DistributionGGX(N, H, roughness) * GeometrySmith(N, V, L, roughness);
    if (skinWide > 0.0f)
    {
        float wide = DistributionGGX(N, H, skinWide) * GeometrySmith(N, V, L, skinWide);
        dg = lerp(dg, wide, 0.75f);
    }
    return dg;
}

float3 FresnelSchlick(float cosTheta, float3 F0)
{
    // pow(x, 5) -> 4 FMAs: the fresnel falloff is exactly the fifth power of
    // the clamped (1 - cosTheta) term, cheaper than the pow() transcendental.
    const float k = max(1.0f - cosTheta, 0.0f);
    const float k2 = k * k;
    return F0 + (1.0f - F0) * (k2 * k2 * k);
}

// Optional: with roughness adjustment for smoother Fresnel at grazing
float3 FresnelSchlickRoughness(float cosTheta, float3 F0, float roughness)
{
    const float k = max(1.0f - cosTheta, 0.0f);
    const float k2 = k * k;
    const float k5 = k2 * k2 * k;
    return F0 + (max(float3(1.0f - roughness, 1.0f - roughness, 1.0f - roughness), F0) - F0) * k5;
}

// -------------------------------------------------------------------------
// Geometric specular AA (Filament-style, GGX-alpha^2 domain).
// Widens the microfacet lobe from screen-space normal variance so a
// sub-pixel normal-mapped lobe at rough~0.04 does not sparkle.
// Input/output are perceptual roughness (shader convention: alpha=rough^2,
// D uses alpha^2 == rough^4, hence the fourth root).
// N must be the final normalized shading normal (after normal mapping).
// -------------------------------------------------------------------------
float SpecularAARoughness(float perceptualRoughness, float3 N)
{
    float3 dNdx = ddx(N);
    float3 dNdy = ddy(N);
    float variance = 0.15f * (dot(dNdx, dNdx) + dot(dNdy, dNdy));
    // NaN guard (bistro glass editor crash, 10/8): a NaN/Inf variance —
    // degenerate derivative inputs (see the N guard below) — survives
    // min/saturate as NaN on this hardware (NaN comparisons are false),
    // and the NaN roughness then flows into the shadow-cascade and env-
    // specular sampler coordinate math. A NaN texture coordinate wedges
    // the GPU sampler past the Windows TDR window: nvlddmkm reset 4101,
    // VK_ERROR_DEVICE_LOST at the editor's first hosted frame. Collapse
    // to the un-filtered roughness instead (the AA kernel is meaningless
    // without valid derivatives anyway).
    if (!(variance >= 0.0f) || variance > 1e30f)
        return perceptualRoughness;
    float alpha = perceptualRoughness * perceptualRoughness;
    // Clamp keeps silhouettes / UV seams from turning everything rough.
    float kernel = min(2.0f * variance, 0.20f);
    float alpha2AA = saturate(alpha * alpha + kernel);
    return sqrt(sqrt(alpha2AA)); // pow(rough^4 + kernel, 0.25)
}

// -------------------------------------------------------------------------
// Unlit / helpers
// -------------------------------------------------------------------------

float3 LinearToSRGB(float3 c)
{
    // approximate, not used for output if swapchain is sRGB
    return c;
}

// -------------------------------------------------------------------------

// Per-forward-plus-light accumulation shared by the inline forward+
// shadow path and the deferred-shadow consumer (below): bounds/cone
// rejects, Frostbite windowed falloff, cookie + light function and
// Cook-Torrance. Only the shadow factor source differs: sampled inline
// (useInlineShadow, A/B path) or precomputed visibility from the
// deferred-shadow pipeline (vis). Takes baseColor + metallic (NOT a
// precomputed diffuse): the diffuse Fresnel complement must come from
// THIS light's half-vector (see the kD note at the tail of the body).
// Cheap angular diffusion approximation. No screen-space buffer or LUT.
// Normalize projected lobe energy over the full sphere; zero strength is Lambert.
float3 EvaluateSubsurfaceDiffuse(float facing, float strength)
{
    float3 w = float3(0.6f, 0.3f, 0.15f) * saturate(strength);
    float3 scale = 1.0f + w;
    return saturate((facing + w) / scale) / scale;
}

void EvaluateForwardPlusLight(ForwardPlusLight pl, float3 worldPos,
    float3 geomN, float3 N, float3 V, float3 F0, float roughness, float skinWide,
    float3 baseColor, float metallic, float translucency, float NdotV, bool useInlineShadow,
    float vis, float2 pix, float time, inout float3 direct)
{
    // Cheapest reject first: squared distance vs squared range.
    // No sqrt / division until the light survives this test.
    float3 toLight = pl.position - worldPos;
    float dist2 = dot(toLight, toLight);
    if (pl.range > 0.0f && dist2 > pl.range * pl.range)
        return;
    float dist = sqrt(dist2);
    float3 Lp = toLight / max(dist, 1e-6f);

    // Regular materials still reject rear-facing lights immediately.
    float facing = dot(N, Lp);
    float NdotLp = max(facing, 0.0f);
    if (NdotLp <= 0.0f && translucency <= 0.0f)
        return;

    // Angular falloff for spots.
    float angular = 1.0f;
    float2 spotUV = float2(0.5f, 0.5f);
    if (pl.type == 1)
    {
        float3 axis = normalize(pl.direction);
        float cosA = dot(-Lp, axis);
        float cosInner = cos(pl.innerAngle);
        float cosOuter = cos(pl.outerAngle);
        if (cosA < cosOuter)
            return;
        angular = smoothstep(cosOuter, cosInner, cosA);
        // Cone UV for the cookie / spatial light functions (same
        // projection as the spot-shadow tiles). LAZY: only the cookie
        // and the spatial band function (type 3) consume it — the
        // projection basis (normalize/cross/tan/divide) is per-pixel
        // per-light ALU the plain cone falloff never needs, so compute
        // it only when a consumer actually exists.
        if (pl.cookieIndex >= 0 || pl.functionType == 3)
            spotUV = SpotConeUV(axis, -Lp, pl.outerAngle);
    }

    // Frostbite-style windowed falloff, candela convention:
    // radiance = color * intensity * window / (4 * PI * r^2).
    float window_ = 1.0f;
    if (pl.range > 0.0f)
    {
        float x = dist / max(pl.range, 1e-6f);
        window_ = pow(saturate(1.0f - x * x * x * x), 2.0f);
    }
    float atten = window_ / max(4.0f * PI * dist * dist, 1e-2f);
    float3 plColor = pl.color.rgb * pl.intensity;

    // Light cookie (spot): gobo texture projected through the
    // cone; modulates the light color (diffuse + specular).
    if (pl.type == 1 && pl.cookieIndex >= 0)
    {
        uint cookieIdx = NonUniformResourceIndex((uint) pl.cookieIndex);
        plColor *= textures[cookieIdx].Sample(samplers[0], spotUV).rgb;
    }

    // Light function: procedural per-light intensity curve
    // (flicker / pulse / cone bands).
    // Uses the frame clock (passed in — FramePSHot::time via mainPS's hot).
    if (pl.functionType > 0)
    {
plColor *= EvaluateLightFunction(
            pl.functionType, pl.functionSpeed, pl.functionScale,
            g_time(time), spotUV, pl.type == 1);
    }

    // Keep existing unshadowed thin transmission. Wrapped diffuse is
    // evaluated separately with the ordinary light visibility.
    if (NdotLp <= 0.0f)
    {
        direct += (baseColor * (1.0f - metallic) / PI) * plColor
            * (translucency * saturate(-facing) * atten * angular);
        if (facing <= -0.6f * translucency || metallic >= 1.0f)
            return;
    }

    // Shadow factor: inline local-light atlas sample (legacy path) or the
    // deferred-shadow pipeline's precomputed per-pixel visibility.
    // Spots: EVSM (frame.evsmMode) addresses the blurred moments via
    // pl.shadowMapIndex; linear sampler 0, PCSS penumbra from the moment
    // blocker (tile pads carry the knobs). Points: six cube-face tiles,
    // PCF depth atlas by default and the SAME moment atlas under EVSM
    // (per-light shadowMapIndex flips to the blurred moments when EVSM is
    // active; the dominant-axis face selection is identical in both paths).
    float shadowFactor = vis;
    if (useInlineShadow && pl.type == 1 && pl.shadowTile >= 0)
    {
        uint evsm = pc.frameUniforms.Get().evsmMode;
        if (evsm != 0u && pl.shadowMapIndex >= 0)
            shadowFactor = GetSpotShadowFactorEvsmFromPC(0, worldPos, geomN,
                pl.direction, pl.outerAngle, pl.shadowTile,
                (uint) pl.shadowMapIndex, EVSM_EXPONENT, pix);
        else
            // PCF depth atlas: hardware SampleCmpLevelZero (visibility
            // interpolation) — the COMPARISON sampler (pc.comparison-
            // SamplerId, slot 1), never the regular sampler.
            shadowFactor = GetSpotShadowFactorFromPC(pc.comparisonSamplerId, worldPos, geomN,
                pl.direction, pl.outerAngle, pl.shadowTile);
    }
    else if (useInlineShadow && pl.type == 0 && pl.shadowTile >= 0)
    {
        // Point cube-face tiles: dominant-axis face + the spot tile math
        // (GetPointShadowFactorFromPC). Under EVSM the per-light index
        // addresses the blurred moments and the same face selection
        // drives the spot-shaped moment sampler (GetPointShadowFactor
        // EvsmFromPC) - PCF depth atlas stays the exact fallback.
        // PCF: the COMPARISON sampler (pc.comparisonSamplerId); EVSM keeps
        // the regular linear sampler (moments are VALUES to filter).
        uint evsm2 = pc.frameUniforms.Get().evsmMode;
        if (evsm2 != 0u && pl.shadowMapIndex >= 0)
            shadowFactor = GetPointShadowFactorEvsmFromPC(0, worldPos, geomN,
                pl.position, pl.shadowTile, pl.shadowMapIndex,
                EVSM_EXPONENT, pix);
        else
            shadowFactor = GetPointShadowFactorFromPC(pc.comparisonSamplerId, worldPos, geomN,
                pl.position, pl.shadowTile, pl.shadowMapIndex);
    }
    if (shadowFactor <= 0.0f)
        return;

    // Per-light diffuse Fresnel: the complement uses THIS light's
    // half-vector, mirroring the sun lobe's kD = (1 - F) * (1 -
    // metallic). The old code reused the SUN's kD (passed in
    // precomputed) for every point/spot — moving the sun direction
    // perturbed the diffuse term of otherwise unchanged local lights
    // while their own specular lobe correctly used Fp.
    // (Same far-LOD gate as the sun lobe above: no per-light specular
    // when the material programs simplified far shading — and the
    // diffuse drops the Fresnel complement, pure Lambert.)
    float3 diffuseP = (1.0f - metallic) * baseColor / PI;
    float3 specP = float3(0.0f, 0.0f, 0.0f);
    if (litSpecular != 0u)
    {
        float3 Hp = normalize(V + Lp);
        float dgP = DirectGGX(N, Hp, V, Lp, roughness, skinWide);
        float3 Fp = FresnelSchlick(max(dot(Hp, V), 0.0f), F0);
        if (NdotLp > 0.0f)
            specP = (dgP * Fp) / max(4.0f * NdotV * NdotLp, 1e-7f);
        diffuseP *= 1.0f - Fp;
    }

    float3 diffuseCos = NdotLp.xxx;
    if (translucency > 0.0f && metallic < 1.0f)
        diffuseCos = EvaluateSubsurfaceDiffuse(facing, translucency);
    direct += (diffuseP * diffuseCos + specP * NdotLp)
        * plColor * (atten * angular * shadowFactor);
}

// -------------------------------------------------------------------------
// Forward+ tiled decals (projected splats and glow/wear projections).
// Iterates the pixel's tile decal list (see forwardplus.cs.hlsl) and blends
// each decal over the composed material parameters:
//   albedo  – lerp(baseColor, tex.rgb * tint, a)
//   normal  – tangent-space map through the decal basis, lerped by a
//   rough/metal – lerp toward the decal targets by a (wet blood reads
//             glossy at roughnessTarget ~0.1, metal stays 0)
//   emissive – additive color * strength * a (optional glow decals)
// a = texture coverage * opacity * facing fade * depth fade. The facing
// test uses the GEOMETRIC normal (geomN): a normal-mapped surface must
// not lose its splat where the map happens to point away; the depth fade
// (smoothstep from depthFadeStart to 1 over |local.z|) keeps offset boxes
// from popping on curved surfaces. FrameUniforms carries the decal buffer
// + tile list pointers; decalCount > 0 implies the cull dispatch ran and
// the lists are fresh (see forwardplus.cs.hlsl).
// -------------------------------------------------------------------------
void ApplyForwardPlusDecals(FrameUniforms frame, float2 pix, float3 worldPos,
    float3 geomN, inout float3 baseColor, inout float3 N,
    inout float metallic, inout float roughness, inout float3 emissive)
{
    const uint decalCount = frame.decalCount;
    if (decalCount == 0u)
        return;

    // Hoist buffer pointers out of the loop — keeps descriptors in registers,
    // avoids repeated address calculations, reduces register pressure.
    GPU_PTR(ForwardPlusDecalTileIndexBuffer) decalTileIdxBuf= frame.decalTileIndices;
    GPU_PTR(ForwardPlusDecalBuffer) decalBuf= frame.decals;

    // Tile lookup (same 16px tiling as the forward+ light lists).
    uint fpTileSizeD = max(pc.fpTileSize, 1u);
    uint tx = (uint) (pix.x / (float) fpTileSizeD);
    uint ty = (uint) (pix.y / (float) fpTileSizeD);
    if (tx >= pc.fpTileCountX)
        return;
    uint tileIdx = ty * pc.fpTileCountX + tx;
    if (tileIdx >= (uint) MAX_FP_TILES)
        return;

    // perTile (clamped to the shader capacity) only bounds the walk; the
    // ROW STRIDE is the desc's decalMaxPerTile — the same value the C++
    // allocation and the cull's decal writeback index with (see
    // forwardplus.cs.hlsl), so producer and consumer always agree on the
    // row layout whatever the configured maximum.
    const uint perTile = min(frame.decalMaxPerTile, (uint) MAX_FP_DECALS_PER_TILE);
    const uint stride = max(frame.decalMaxPerTile, 1u);
    const uint listCount = min(frame.decalTileCounts.Get().counts[tileIdx], perTile);

    [loop]
    for (uint s = 0u; s < listCount; ++s)
    {
        uint di = decalTileIdxBuf.Get().indices[tileIdx * stride + s];
        if (di >= decalCount)
            continue;
        ForwardPlusDecal D = decalBuf.Get().decals[di];

        // World position -> decal unit cube.
        float3 lp;
        lp.x = dot(D.xform0.xyz, worldPos) + D.xform0.w;
        lp.y = dot(D.xform1.xyz, worldPos) + D.xform1.w;
        lp.z = dot(D.xform2.xyz, worldPos) + D.xform2.w;
        if (any(abs(lp) > 1.0f))
            continue;

        // Surface must face the projector (axisZ points at the surface).
        float3 axisZ = normalize(D.xform2.xyz);
        float facing = dot(geomN, axisZ);
        if (facing > -0.05f)
            continue; // backfacing / grazing to the projection
        const float faceFade = saturate((-facing - 0.05f) * 4.0f);

        // Depth fade toward the box faces (no hard pops on offsets).
        const float fadeStart = clamp(D.params.w, 0.1f, 0.99f);
        const float depthFade = 1.0f - smoothstep(fadeStart, 1.0f, abs(lp.z));

        const float2 uv = lp.xy * 0.5f + 0.5f;

        float4 albedoS = float4(1.0f, 1.0f, 1.0f, 1.0f);
        if (D.material.x >= 0)
        {
            albedoS = textures[NonUniformResourceIndex((uint) D.material.x)]
                .Sample(samplers[0], uv);
        }
        const float a = saturate(albedoS.a) * saturate(D.color.a) * faceFade * depthFade;
        if (a <= 1.0f / 255.0f)
            continue;

        if ((D.material.z & FP_DECAL_ALBEDO) != 0)
        {
            baseColor = lerp(baseColor, albedoS.rgb * D.color.rgb, a);
        }

        if (D.emissive.a > 0.0f)
        {
            emissive += D.emissive.rgb * D.emissive.a * albedoS.rgb * a;
        }

        if ((D.material.z & FP_DECAL_NORMAL) != 0 && D.material.y >= 0)
        {
            // Tangent-space map through the decal's world basis (Z
            // reconstructed on the unit sphere like engine normal maps).
            float2 mapXY = textures[NonUniformResourceIndex((uint) D.material.y)]
                .Sample(samplers[0], uv).xy * 2.0f - 1.0f;
            mapXY *= D.params.x;
            float mapZ = sqrt(saturate(1.0f - dot(mapXY, mapXY)));
            float3 axisX = normalize(D.xform0.xyz);
            float3 axisY = normalize(D.xform1.xyz);
            float3 dn = normalize(axisX * mapXY.x + axisY * mapXY.y + axisZ * mapZ);
            N = normalize(lerp(N, dn, a));
        }

        if ((D.material.z & FP_DECAL_MATERIAL) != 0)
        {
            roughness = clamp(lerp(roughness, D.params.y, a), 0.04f, 1.0f);
            metallic = saturate(lerp(metallic, D.params.z, a));
        }
    }
}

PSOut mainPS(float4 clipPos : SV_Position, PSIn IN)
{
    PSOut OUT;

    // Frame data up front: the hot slab is reached through FrameUniforms
    // (frame.frameHot — a pc member shifted every sub-192 pc field and
    // broke the direct-VS mirrors; see Engine/Renderer/Renderer.h). The spot
    // cookie eval below needs hot.time, the tail needs both.
    FrameUniforms frame = pc.frameUniforms.Get();
    FramePSHot hot = frame.frameHot.Get();

    MaterialValues mat = pc.bMats.Get().mats[GFX_MATERIAL_ID];

    // Dither-on-closeup (per-draw flag, flat; TransformHierarchy::ditherCloseup — see
    // common.hlsli CloseupDitherKeep): the flagged subtree screen-doors
    // away as the camera closes on its anchor. Placed FIRST so discarded
    // fragments skip texture fetches (the depth legs pair the same
    // pattern, so the holes see the real background). Debug views use
    // the same keep test. The A2C variant expresses the fade through the
    // output coverage instead (no OpKill — see the remap at the output).
#if !defined(ALPHA_TO_COVERAGE)
#ifdef GFX_MESH_PSIN
    // Only the sorted indexed VS sets bit 1. This keeps mixed-sided
    // transparent surfaces in depth order with one two-sided pipeline.
    if ((IN.ditherCloseup & 2u) != 0u && !IN.isFrontFace)
        discard;
#endif
#ifdef GPU_SCENE_DITHER_RELATIVE
    if ((IN.ditherCloseup & 1u) != 0u
        && !CloseupDitherKeep(IN.cameraRelativePos, clipPos.xy, mat))
        discard;
#else
    if ((IN.ditherCloseup & 1u) != 0u
        && !CloseupDitherKeep(IN.worldPos - hot.cameraPos, clipPos.xy, mat))
        discard;
#endif
#else
#ifdef GPU_SCENE_DITHER_RELATIVE
    const float closeupKeepA2C = (IN.ditherCloseup != 0u)
        ? CloseupDitherFactor(IN.cameraRelativePos, mat) : 1.0f;
#else
    const float closeupKeepA2C = (IN.ditherCloseup != 0u)
        ? CloseupDitherFactor(IN.worldPos - hot.cameraPos, mat) : 1.0f;
#endif
#endif

    // ---------------------------------------------------------------
    // Layered materials (vertex-color blending).
    // mat.layerMaterials.w == 0: legacy path (vertex color tints albedo).
    // Otherwise 2..4: blend that many layers with the vertex color RGBA
    // channels as weights (normalized below). Layer 0 is this material;
    // layers 1..3 are the materials addressed by layerMaterials.xyz
    // (world material ids, remapped at load; -1 = reuse layer 0).
    // Factors and sampled texture results blend per layer; enum-like
    // state (shading model, alpha mode) always comes from layer 0.
    // ---------------------------------------------------------------
    int layerMode = mat.layerMaterials.w;
#if defined(MAT_STANDARD)
    // Standard-material variant (MAT_STANDARD — the .std / .giNstd twins):
    // the layered machinery (the 3 extra MaterialValues fetches + the
    // per-layer unrolled texture loops) compiles out entirely — DXC
    // const-folds the false branches (verified with a probe: zero
    // OpBranch/OpImageSample emitted, register pressure drops with the
    // dead paths). The runtime bind picks this twin for materials with
    // layerMaterials.w <= 1; layered materials keep the monolith twin
    // (fail-safe: a missed bind renders correct, just slower).
    const bool layered = false;
#else
    const bool layered = (layerMode > 1);
#endif
    float4 layerW = layered
        ? IN.color / max(IN.color.x + IN.color.y + IN.color.z + IN.color.w, 1e-6f)
        : float4(1.0f, 0.0f, 0.0f, 0.0f);
    MaterialValues ml0 = mat;
    MaterialValues ml1 = mat;
    MaterialValues ml2 = mat;
    MaterialValues ml3 = mat;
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

    // ---------------------------------------------------------------
    // Decode material indices and factors
    // tex: x=baseColor, y=metallicRoughness, z=normal, w=occlusion
    // tex2: x=emissive, y=cavity, z=cavity strength, w=channel selectors (-1=legacy)
    // params: x=alphaCutoff, y=metallic, z=roughness, w=shadingModel
    // params2: x=occlusionStrength, y=normalScale, z=emissiveStrength
    // (Layered: factors blend below; indices are per-layer.)
    // ---------------------------------------------------------------
    int baseColorIdx = mat.tex.x;
    int mrIdx = mat.tex.y;
    int normalIdx = mat.tex.z;
    int occIdx = mat.tex.w;
    int emissiveIdx = mat.tex2.x;
    int cavityIdx = mat.tex2.y;

    // Fast path for recipe-composed RGBA scalar maps: a single texture
    // fetch supplies AO (R), cavity (G), roughness (B) and metallic (A).
    // The selector word and shared index are persisted with the material,
    // so legacy glTF and independently authored slots take the old path.
    const bool canonicalScalar = !layered && mrIdx >= 0 &&
        mrIdx == occIdx && mrIdx == cavityIdx &&
        mat.tex2.w == ((1 << 2) | (2 << 4) | (3 << 6));
    float4 canonicalScalarSample = float4(1, 1, 1, 1);
    if (canonicalScalar)
    {
        Texture2D packedScalar = textures[NonUniformResourceIndex((uint)mrIdx)];
        canonicalScalarSample = packedScalar.Sample(samplers[0], IN.uv);
    }

    float alphaCutoff = mat.params.x;
    float metallicFactor = layered
        ? ml0.params.y * layerW.x + ml1.params.y * layerW.y
        + ml2.params.y * layerW.z + ml3.params.y * layerW.w
        : mat.params.y;
    float roughnessFactor = layered
        ? ml0.params.z * layerW.x + ml1.params.z * layerW.y
        + ml2.params.z * layerW.z + ml3.params.z * layerW.w
        : mat.params.z;
    float shadingModelF = mat.params.w;
    float occlusionStrength = layered
        ? ml0.params2.x * layerW.x + ml1.params2.x * layerW.y
        + ml2.params2.x * layerW.z + ml3.params2.x * layerW.w
        : mat.params2.x;
    float normalScale = layered
        ? ml0.params2.y * layerW.x + ml1.params2.y * layerW.y
        + ml2.params2.y * layerW.z + ml3.params2.y * layerW.w
        : mat.params2.y;
    float emissiveStrength = layered
        ? ml0.params2.z * layerW.x + ml1.params2.z * layerW.y
        + ml2.params2.z * layerW.z + ml3.params2.z * layerW.w
        : mat.params2.z;

    float3 baseColorFactor = layered
        ? ml0.diffuse.rgb * layerW.x + ml1.diffuse.rgb * layerW.y
        + ml2.diffuse.rgb * layerW.z + ml3.diffuse.rgb * layerW.w
        : mat.diffuse.rgb;
    float baseAlphaFactor = layered
        ? ml0.diffuse.a * layerW.x + ml1.diffuse.a * layerW.y
        + ml2.diffuse.a * layerW.z + ml3.diffuse.a * layerW.w
        : mat.diffuse.a;
    float3 emissiveFactor = layered
        ? ml0.emissiveFactor.rgb * layerW.x + ml1.emissiveFactor.rgb * layerW.y
        + ml2.emissiveFactor.rgb * layerW.z + ml3.emissiveFactor.rgb * layerW.w
        : mat.emissiveFactor.rgb;

    // ---------------------------------------------------------------
    // Sample baseColor / alpha (blended across layers when layered)
    // ---------------------------------------------------------------
    float4 baseSample = float4(1, 1, 1, 1);
    if (!layered && baseColorIdx >= 0)
    {
        uint slot = (uint) baseColorIdx;
        Texture2D baseTex = textures[NonUniformResourceIndex(slot)];
        baseSample = baseTex.Sample(samplers[0], IN.uv);
    }
    if (layered)
    {
        baseSample = float4(0, 0, 0, 0);
        int4 bcIdx = int4(ml0.tex.x, ml1.tex.x, ml2.tex.x, ml3.tex.x);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y : (li == 2) ? layerW.z : layerW.w;
            int idx = (li == 0) ? bcIdx.x : (li == 1) ? bcIdx.y : (li == 2) ? bcIdx.z : bcIdx.w;
            if (w < 0.004f)
                continue; // below RGBA8 quantization: saves a fetch
            float4 s = float4(1, 1, 1, 1);
            if (idx >= 0)
            {
                uint slot = (uint) idx;
                Texture2D t = textures[NonUniformResourceIndex(slot)];
                s = t.Sample(samplers[0], IN.uv);
            }
            baseSample += s * w;
        }
    }
    // glTF: baseColor = baseColorFactor * vertexColor * texture
    // (layered: vertex color already consumed as weights, tint stays white).
    const uint surfaceFlags = asuint(mat.emissiveFactor.w);
    const bool vegetation = !layered && (surfaceFlags & MATERIAL_VEGETATION) != 0u;
    float4 leafSurface = float4(1, 1, 0, 0);
    float3 vcolTint = (layered || vegetation) ? float3(1.0f, 1.0f, 1.0f) : IN.color.rgb;
    float3 baseColor = baseColorFactor * vcolTint * baseSample.rgb;
    // glTF COLOR_0 alpha is part of vertex coverage (seam ribbons use it).
    float baseAlpha = TM_CoverageAlpha(baseAlphaFactor, baseSample.a, layered ? 1.0f : IN.color.a);

#if defined(ALPHA_TO_COVERAGE)
    // A2C variant: NO discard anywhere in the module (OpKill disables the
    // early-Z path the variant exists for). Cutout is expressed through
    // the coverage remap at the output below; the dithered-Blend leg is
    // never bound to this PSO (bindForMaterial selects it for Masked
    // materials only), so its discard is compiled out here.
    const float alphaModeF = mat.params2.w;
    const bool ditheredTransp = (pc.pad_pc == 0);
    const bool isBlendMat = (alphaModeF == 2.0f);
#else
    // Alpha test for cutouts, including unlit cards, plus dithered
    // transparency for Blend (alphaMode == 2) — the ONE keep test shared
    // with the depth prepass, G-buffer and debug FS (TM_CoverageKeep), so
    // every consumer agrees on which samples survive.
    float alphaModeF = mat.params2.w;
    const bool ditheredTransp = (pc.pad_pc == 0);
    const bool isBlendMat = (alphaModeF == 2.0f);
    if (!TM_CoverageKeep(baseAlpha, alphaCutoff, shadingModelF, alphaModeF,
                         ditheredTransp, clipPos.xy))
        discard;
#endif

    // ---------------------------------------------------------------
    // Metallic-roughness
    // glTF metallicRoughnessTexture: G=roughness, B=metallic
    // (Layered: per-layer G/B multipliers blend by weight.)
    // ---------------------------------------------------------------
    float metallic = metallicFactor;
    float roughness = roughnessFactor;
    if (!layered && mrIdx >= 0)
    {
        if (canonicalScalar)
        {
            roughness *= canonicalScalarSample.b;
            metallic *= canonicalScalarSample.a;
        }
        else
        {
            uint slot = (uint) mrIdx;
            Texture2D mrTex = textures[NonUniformResourceIndex(slot)];
            float4 mrSample = mrTex.Sample(samplers[0], IN.uv);
            if (vegetation) {
                // Thin leaves reuse the MR fetch. Blue replaces metallic and
                // alpha protects bark and stems from ecotope pigmentation.
                leafSurface = mrSample;
                float habitat = saturate(IN.color.b) * 2.0f - 1.0f;
                float3 tint = habitat < 0.0f ? float3(1.42f, 1.02f, 0.54f)
                                              : float3(0.65f, 1.13f, 1.20f);
                baseColor *= lerp(1.0f.xxx, tint, abs(habitat) * leafSurface.a);
            }
            // Legacy glTF uses G=roughness, B=metallic.
            roughness *= MaterialChannelSample(mrSample, MaterialChannelIndex(mat.tex2.w, 4u, 1));
            metallic *= MaterialChannelSample(mrSample, MaterialChannelIndex(mat.tex2.w, 6u, 2));
        }
    }
    if (layered)
    {
        float roughMult = 0.0f;
        float metalMult = 0.0f;
        int4 mIdx = int4(ml0.tex.y, ml1.tex.y, ml2.tex.y, ml3.tex.y);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y : (li == 2) ? layerW.z : layerW.w;
            int idx = (li == 0) ? mIdx.x : (li == 1) ? mIdx.y : (li == 2) ? mIdx.z : mIdx.w;
            if (w < 0.004f)
                continue;
            float2 gb = float2(1.0f, 1.0f);
            if (idx >= 0)
            {
                uint slot = (uint) idx;
                Texture2D mrTex = textures[NonUniformResourceIndex(slot)];
                float4 mrSample = mrTex.Sample(samplers[0], IN.uv);
                int selectors = li == 0 ? ml0.tex2.w : li == 1 ? ml1.tex2.w : li == 2 ? ml2.tex2.w : ml3.tex2.w;
                gb = float2(MaterialChannelSample(mrSample, MaterialChannelIndex(selectors, 4u, 1)),
                    MaterialChannelSample(mrSample, MaterialChannelIndex(selectors, 6u, 2)));
            }
            roughMult += gb.x * w;
            metalMult += gb.y * w;
        }
        roughness *= roughMult;
        metallic *= metalMult;
    }
    metallic = saturate(metallic);
    roughness = clamp(roughness, 0.04f, 1.0f); // avoid 0 roughness singularities

    // ---------------------------------------------------------------
    // Normal mapping
    // ---------------------------------------------------------------
    float3 N = normalize(IN.normal);
    // Degenerate-interpolation guard (bistro glass editor crash, 10/8): a
    // near-zero INTERPOLATED normal — opposite-facing vertex normals of the
    // same double-sided pane crossing zero on sliver triangles — underflows
    // normalize() to NaN (length2 denormal-flushes to 0, rsqrt(0) = Inf,
    // tiny * Inf = NaN). NaN N then NaNs every downstream consumer that
    // feeds sampler coordinates (shadow-cascade bias/projection, env
    // specular), and a NaN texture coordinate wedges the GPU sampler past
    // the Windows TDR window (nvlddmkm reset, VK_ERROR_DEVICE_LOST at the
    // editor's first hosted frame — only sliver pixels on far LOD glass
    // hit it, so the whole frame died for a handful of texels). The dot
    // test rejects NaN (comparisons with NaN are false) and non-unit
    // garbage alike; the Y axis is the same fallback the TBN frame below
    // uses for degenerate tangents.
    if (!(dot(N, N) >= 0.5f))
        N = float3(0.0f, 1.0f, 0.0f);
    // Double-sided handling: flip if backface when no culling
    if (FlipMaterialNormal(mat, IN.isFrontFace))
        N = -N;
    // Geometric (unmapped) normal for shadow-bias facing classification.
    // ODB must key off the face orientation, not the normal-mapped shading
    // normal: map perturbation would flip the +/-k sign per-pixel and the
    // bias would sprinkle acne/detachment noise over textured surfaces.
    float3 geomN = N;

    // Far-LOD quality (SPEC_LIT_NORMALMAP): skip the tangent-space fetch
    // and keep the geometric normal - no normal-texture sample, no TBN
    // work. The degenerate guard + double-sided flip above already ran,
    // so N is a valid shading normal either way.
    if (litNormalMap != 0u && !layered && normalIdx >= 0)
    {
        // Build TBN from interpolated vertex data. Gram-Schmidt re-orthogonalize
        // the tangent against the normal so interpolation doesn't skew the frame.
        // Guard the degenerate case (T near-parallel to N, e.g. mirrored UV
        // seams interpolating through zero): normalize(~0) is NaN/INF and would
        // poison B, then N, then the whole pixel down to HDR.
        float3 T = IN.tangent.xyz;
        float3 Tg = T - N * dot(N, T);
        float tgLen = length(Tg);
        if (tgLen > 1e-6f)
        {
            T = Tg / tgLen;
        }
        else
        {
            // Fallback: any axis non-parallel to N gives a valid frame.
            // N is unit here, so cross() is safely non-zero.
            float3 axis = abs(N.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
            T = normalize(cross(axis, N));
        }

        // tangent.w carries the tangent-space handedness (bitangent sign).
        // Sanitize it: 0 (placeholder) or NaN (corrupt data) would zero/poison
        // B below. Default +1 matches the importer's Lengyel convention.
        float tw = IN.tangent.w;
        tw = (tw == 0.0f || isnan(tw)) ? 1.0f : sign(tw);
        float3 B = cross(N, T) * tw;

        float2 mapXY = textures[NonUniformResourceIndex((uint) normalIdx)]
            .Sample(samplers[0], IN.uv).xy * 2.0f - 1.0f;

        // glTF normalTexture.scale applies to XY.
        mapXY *= normalScale;

        // Normal maps are cooked two-channel (toktx --normal_mode, UASTC
        // RRRG): the Z channel is dropped and transcodes to B=0. Sampled
        // as Z, 0*2-1 = -1 flips every normal into the surface and
        // peppered black/white acne. Reconstruct Z on the unit sphere.
        float mapZ = sqrt(saturate(1.0f - dot(mapXY, mapXY)));
        float3 mapN = normalize(float3(mapXY, mapZ));

        // Tangent-space -> world-space. Final length check: with T,B unit and
        // orthogonal this is near-unit already, but never normalize blind.
        float3 Nc = T * mapN.x + B * mapN.y + N * mapN.z;
        float ncLen = length(Nc);
        N = ncLen > 1e-12f ? Nc / ncLen : N;
    }
    if (litNormalMap != 0u && layered)
    {
        // Layered normal blend: build the TBN frame once (shared by all
        // layers — same vertex), blend each layer's tangent-space normal
        // by weight (missing maps contribute flat +Z), then transform once.
        float3 T = IN.tangent.xyz;
        float3 Tg = T - N * dot(N, T);
        float tgLen = length(Tg);
        if (tgLen > 1e-6f)
        {
            T = Tg / tgLen;
        }
        else
        {
            float3 axis = abs(N.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
            T = normalize(cross(axis, N));
        }
        float tw = IN.tangent.w;
        tw = (tw == 0.0f || isnan(tw)) ? 1.0f : sign(tw);
        float3 B = cross(N, T) * tw;

        float3 mapAcc = float3(0.0f, 0.0f, 0.0f);
        int4 nIdx = int4(ml0.tex.z, ml1.tex.z, ml2.tex.z, ml3.tex.z);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y : (li == 2) ? layerW.z : layerW.w;
            int idx = (li == 0) ? nIdx.x : (li == 1) ? nIdx.y : (li == 2) ? nIdx.z : nIdx.w;
            if (w < 0.004f)
                continue;
            float3 mapN = float3(0.0f, 0.0f, 1.0f);
            if (idx >= 0)
            {
                uint slot = (uint) idx;
                Texture2D nTex = textures[NonUniformResourceIndex(slot)];
                float2 mapXY = nTex.Sample(samplers[0], IN.uv).xy * 2.0f - 1.0f;
                mapXY *= normalScale;
                float mapZ = sqrt(saturate(1.0f - dot(mapXY, mapXY)));
                mapN = float3(mapXY, mapZ);
            }
            mapAcc += mapN * w;
        }
        float accLen = length(mapAcc);
        if (accLen > 1e-12f)
        {
            float3 mapN = mapAcc / accLen;
            float3 Nc = T * mapN.x + B * mapN.y + N * mapN.z;
            float ncLen = length(Nc);
            N = ncLen > 1e-12f ? Nc / ncLen : N;
        }
    }
    // ---------------------------------------------------------------
    // Occlusion (layered: per-layer R samples blend by weight)
    // ---------------------------------------------------------------
    float occlusion = leafSurface.r;
    if (!layered && occIdx >= 0)
    {
        float occSample = canonicalScalar ? canonicalScalarSample.r : 1.0f;
        if (!canonicalScalar)
        {
            uint slot = (uint) occIdx;
            Texture2D occTex = textures[NonUniformResourceIndex(slot)];
            occSample = MaterialChannelSample(occTex.Sample(samplers[0], IN.uv),
                MaterialChannelIndex(mat.tex2.w, 0u, 0));
        }
        occlusion = lerp(1.0f, occSample, occlusionStrength);
    }
    if (layered)
    {
        float occAcc = 0.0f;
        int4 oIdx = int4(ml0.tex.w, ml1.tex.w, ml2.tex.w, ml3.tex.w);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y : (li == 2) ? layerW.z : layerW.w;
            int idx = (li == 0) ? oIdx.x : (li == 1) ? oIdx.y : (li == 2) ? oIdx.z : oIdx.w;
            if (w < 0.004f)
                continue;
            float s = 1.0f;
            if (idx >= 0)
            {
                uint slot = (uint) idx;
                Texture2D occTex = textures[NonUniformResourceIndex(slot)];
                int selectors = li == 0 ? ml0.tex2.w : li == 1 ? ml1.tex2.w : li == 2 ? ml2.tex2.w : ml3.tex2.w;
                s = MaterialChannelSample(occTex.Sample(samplers[0], IN.uv),
                    MaterialChannelIndex(selectors, 0u, 0));
            }
            occAcc += s * w;
        }
        occlusion = lerp(1.0f, occAcc, occlusionStrength);
    }

    // ---------------------------------------------------------------
    // Cavity: small-scale indirect occlusion, independently authored
    // from glTF AO. tex2.z is an optional fixed-point strength; -1
    // preserves full strength for older 128-byte packed material rows.
    // Keep direct lighting, emissive and screen-space AO untouched.
    // ---------------------------------------------------------------
    float cavity = 1.0f;
    if (!layered && cavityIdx >= 0)
    {
        float sampleCavity = canonicalScalar ? canonicalScalarSample.g : 1.0f;
        if (!canonicalScalar)
        {
            Texture2D cavityTex = textures[NonUniformResourceIndex((uint)cavityIdx)];
            sampleCavity = MaterialChannelSample(cavityTex.Sample(samplers[0], IN.uv),
                MaterialChannelIndex(mat.tex2.w, 2u, 0));
        }
        float strength = mat.tex2.z < 0 ? 1.0f : saturate((float)mat.tex2.z * 0.001f);
        cavity = lerp(1.0f, saturate(sampleCavity), strength);
    }
    if (layered)
    {
        float cavityAcc = 0.0f;
        int4 cIdx = int4(ml0.tex2.y, ml1.tex2.y, ml2.tex2.y, ml3.tex2.y);
        int4 cStrength = int4(ml0.tex2.z, ml1.tex2.z, ml2.tex2.z, ml3.tex2.z);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y : (li == 2) ? layerW.z : layerW.w;
            if (w < 0.004f)
                continue;
            int idx = cIdx[li];
            float sampleCavity = 1.0f;
            if (idx >= 0)
            {
                Texture2D cavityTex = textures[NonUniformResourceIndex((uint)idx)];
                int selectors = li == 0 ? ml0.tex2.w : li == 1 ? ml1.tex2.w : li == 2 ? ml2.tex2.w : ml3.tex2.w;
                sampleCavity = saturate(MaterialChannelSample(cavityTex.Sample(samplers[0], IN.uv),
                    MaterialChannelIndex(selectors, 2u, 0)));
            }
            float strength = cStrength[li] < 0 ? 1.0f : saturate((float)cStrength[li] * 0.001f);
            cavityAcc += lerp(1.0f, sampleCavity, strength) * w;
        }
        cavity = cavityAcc;
    }

    // ---------------------------------------------------------------
    // Emissive (layered: per-layer RGB samples blend by weight)
    // ---------------------------------------------------------------
    float3 emissive = emissiveFactor * emissiveStrength;
    if (!layered && emissiveIdx >= 0)
    {
        uint slot = (uint) emissiveIdx;
        Texture2D eTex = textures[NonUniformResourceIndex(slot)];
        float3 eSample = eTex.Sample(samplers[0], IN.uv).rgb;
        emissive *= eSample;
    }
    if (layered)
    {
        float3 eAcc = float3(0.0f, 0.0f, 0.0f);
        int4 eIdx = int4(ml0.tex2.x, ml1.tex2.x, ml2.tex2.x, ml3.tex2.x);
        [unroll]
        for (int li = 0; li < 4; ++li)
        {
            float w = (li == 0) ? layerW.x : (li == 1) ? layerW.y : (li == 2) ? layerW.z : layerW.w;
            int idx = (li == 0) ? eIdx.x : (li == 1) ? eIdx.y : (li == 2) ? eIdx.z : eIdx.w;
            if (w < 0.004f)
                continue;
            float3 s = float3(1.0f, 1.0f, 1.0f);
            if (idx >= 0)
            {
                uint slot = (uint) idx;
                Texture2D eTex = textures[NonUniformResourceIndex(slot)];
                s = eTex.Sample(samplers[0], IN.uv).rgb;
            }
            eAcc += s * w;
        }
        emissive *= eAcc;
    }

    // ---------------------------------------------------------------
    // Unlit path – early out (KHR_materials_unlit)
    // ---------------------------------------------------------------
    // ShadingModel::Unlit == 1
    if (shadingModelF == 1.0f)
    {
        float3 color = baseColor + emissive;
        // Fog still applies so unlit cards (e.g. foliage impostors) fade
        // with the rest of the scene. `frame` is already hoisted at the top
        // of mainPS — reuse it instead of re-loading the whole struct.
        float viewDistU = length(frame.cameraPos - IN.worldPos);
        float fogFU = ComputeFogFactor(viewDistU, IN.worldPos.y, frame.env);
        if (fogFU > 0.0f)
        {
            float3 fogHdrU = frame.env.fogColor.rgb * max(frame.env.fogColor.w, 0.0f);
            color = lerp(color, fogHdrU, fogFU);
        }
        // Still apply occlusion? Spec says occlusion not for unlit, but we keep none.
        // Dithered Blend writes opaque (alpha 1): no blending downstream.
        // Clamp to finite half range: the RGBA16F target rounds anything
        // above 65504 to +inf (specular x lux-scale intensity overflows),
        // and inf texels NaN the bloom/tonemap chain.
        // MRT contract (see PSOut): every early return writes ALL outputs
        // — unwritten attachment content is undefined, and the SSGI compose
        // pass reconstructs hdr - aoTerm*(1-aoEff) from it (garbage aoTerm
        // poisons unlit pixels the moment AO is on).
        OUT.outAoTerm = float4(0.0f, 0.0f, 0.0f, 0.0f);
        OUT.outEnvSpec = float4(0.0f, 0.0f, 0.0f, 0.0f);
#if defined(ALPHA_TO_COVERAGE)
    // Coverage remap (2x MSAA): below-cutoff texels drop to 0 covered
    // samples (matches the discard cutout plane of the 1x depth passes);
    // above-cutoff scales into partial coverage for AA'd silhouettes.
    // Dither-on-closeup folds its keep factor into the coverage (the A2C
    // variant never discards — OpKill kills the early-Z it exists for).
    OUT.outColor = float4(SanitizeHdr(color),
        saturate((baseAlpha - alphaCutoff) / max(1.0f - alphaCutoff, 1e-4f)) * closeupKeepA2C);
#else
        OUT.outColor = float4(SanitizeHdr(color), (isBlendMat && ditheredTransp) ? 1.0f : baseAlpha);
#endif
        return OUT;
    }

    // ---------------------------------------------------------------
    // PBR lighting – directional light + ambient
    // ---------------------------------------------------------------
    // Frame data was loaded up front (frame/hot hoisted at the top of
    // mainPS — the spot cookie eval needs hot.time before this point).

    // ---------------------------------------------------------------
    // Forward+ tiled decals (projected splats; per-tile lists written
    // by the forward+ cull dispatch — see forwardplus.cs.hlsl). Applied
    // to the composed material BEFORE the lighting terms are derived, so
    // decal albedo / normal / roughness / metallic feed V, F0, specular
    // AA and every light below. Gating: pixel inside the decal OBB unit
    // cube + geometric normal facing the projector + depth fade near the
    // box faces. geomN keys the facing test so normal-map perturbation
    // cannot punch holes at texel granularity.
    // ---------------------------------------------------------------
    ApplyForwardPlusDecals(frame, clipPos.xy, IN.worldPos, geomN,
        baseColor, N, metallic, roughness, emissive);

    // ---------------------------------------------------------------
    // LIT HOOK #1 — TM_ModifySurface (lit_hooks_api.hlsli): the
    // project's chance to edit the EVALUATED SURFACE after textures +
    // layers + decals and BEFORE the BRDF derives F0 / specular AA /
    // any lighting (the wetness-hook home: physically meaningful
    // roughness/baseColor changes flow through the normal PBR path).
    // Runs ONLY in the lit branch (the unlit/debug early returns above
    // deliberately exclude it — no promise those paths honor hooks).
    // The re-clamp below is part of the CONTRACT: custom code may not
    // push metallic/roughness out of legal range, and a non-finite
    // baseColor/emissive would poison every term below (NaN compares
    // are false, so the range test rejects them).
    // ---------------------------------------------------------------
    {
        // Rain darkens porous dielectrics. Preserve polished metal,
        // emissive output and the project's final material override.
        float film = frame.clouds.rain * saturate(.28f + .72f * N.y) * (1.f - metallic);
        baseColor *= 1.f - .32f * film;
        roughness = lerp(roughness, min(roughness, .17f), film);
        TMSurface surface;
        surface.baseColor = baseColor;
        surface.metallic = metallic;
        surface.roughness = roughness;
        surface.emissive = emissive;
        TMLitInput hookIn;
        hookIn.userData = IN.userData;
        hookIn.uv = IN.uv;
        hookIn.worldPos = IN.worldPos;
        hookIn.normalWS = N;
        hookIn.time = hot.time;
        hookIn.materialId = TM_LIT_MATERIAL_ID(IN);
        hookIn.lightmapAtlasUv = IN.lightmapUv;
        hookIn.lightmapLobes = IN.lmChunk;
        TM_ModifySurface(surface, hookIn);
        baseColor = surface.baseColor;
        metallic = surface.metallic;
        roughness = surface.roughness;
        emissive = surface.emissive;
        metallic = saturate(metallic);
        roughness = saturate(roughness);
        if (!(dot(baseColor, baseColor) >= 0.0f))
            baseColor = float3(0.0f, 0.0f, 0.0f);
        if (!(dot(emissive, emissive) >= 0.0f))
            emissive = float3(0.0f, 0.0f, 0.0f);
    }

    float3 V = normalize(hot.cameraPos - IN.worldPos);

    // ---------------------------------------------------------------
    // JHFAA-style shading-normal validity correction (experimental —
    // shading_normal_fix.hlsli; TOURMALINE_NORMAL_FIX pin, default off).
    //
    // Runs AFTER decals + normal mapping (the final shading normal) and
    // BEFORE every consumer below: NdotV, SpecularAARoughness, the sun
    // lobe, the forward+ lights, the env/probe reflection vector and the
    // GI specular crossovers all key off the ONE corrected normal, so
    // direct specular, probes and SSR's replaced env slice never disagree
    // about the reflection direction (the seams a correction applied to
    // only one consumer would open).
    //
    // The geometric face normal comes from SCREEN-SPACE derivatives of
    // the world position — the actual rasterized triangle's plane — not
    // the interpolated vertex normal (geomN): the interpolated normal is
    // exactly what disagrees with the real geometry at smooth-shaded
    // silhouettes. Derivative placement follows the SpecularAARoughness
    // precedent (uniform-flow reads after the alpha-test discards; helper
    // invocations keep the quad derivatives defined).
    //
    // The debug overlay bit is independent of the correction bit: it
    // paints violations of the UN-corrected normal so the baseline
    // extent (correction off) and the residue (on) can be compared.
    // ---------------------------------------------------------------
    float3 normalFixViz = float3(0.0f, 0.0f, 0.0f);
    {
        const uint64_t nfFlags = frame.flags
            & (FRAME_FLAG_NORMAL_FIX | FRAME_FLAG_NORMAL_FIX_DEBUG);
        if (nfFlags != uint64_t(0))
        {
            float3 faceN = ScreenSpaceFaceNormal(IN.worldPos, V, geomN);
            if ((nfFlags & FRAME_FLAG_NORMAL_FIX_DEBUG) != uint64_t(0))
                normalFixViz = ShadingNormalViolationColor(N, faceN, V);
            if ((nfFlags & FRAME_FLAG_NORMAL_FIX) != uint64_t(0))
                N = CorrectShadingNormal(N, faceN, V);
        }
    }

    float NdotV = max(dot(N, V), 0.0f);

    // F0 for dielectrics 0.04, lerped to baseColor for metals
    float3 F0 = float3(0.04f, 0.04f, 0.04f);
    F0 = lerp(F0, baseColor, metallic);

    // Variance-based specular AA: filter the GGX lobe width from the final
    // shading normal's screen-space variance. Material F0/albedo stay on the
    // unfiltered values; every specular width below uses shadingRoughness.
    float shadingRoughness = SpecularAARoughness(roughness, N);
    // Defense in depth (see the guards above): a NaN/Inf shadingRoughness
    // feeds the shadow/env sampler coordinate math downstream — never let
    // one through (NaN comparisons are false, so the range test rejects it).
    if (!(shadingRoughness >= 0.0f && shadingRoughness <= 1.0f))
        shadingRoughness = roughness;

    Light light = pc.bLights.Get().lights[0];
    float3 L = normalize(-light.direction);
    float3 H = normalize(V + L);
    float NdotL = max(dot(N, L), 0.0f);
    float NdotH = max(dot(N, H), 0.0f);
    float HdotV = max(dot(H, V), 0.0f);

    // Keep indirect illumination independent of the direct-light linking mask.
    float3 lightColor = light.color.rgb * light.intensity;
    if ((asuint(light.flags) & IN.lightLayerMask) == 0u)
        lightColor = float3(0.0f, 0.0f, 0.0f);

    // Raster plane, not smooth vertex normals: the slope bias must
    // describe the depth actually written by the shadow caster. Keep this
    // independent of the normal map and of the opt-in shading-normal fix.
    // Derivatives are evaluated before the per-pixel shadow mode branch.
    float3 shadowFaceN = ScreenSpaceFaceNormal(IN.worldPos, V, geomN);
    float shadow = 1.0f;
    if (light.shadow_map_index >= 0)
    {
        if (pc.numCascades > 0)
        {
            // EVSM (hot.evsmMode): shadow_map_index addresses the blurred
            // moments instead of the depth atlas; linear sampler 0. Soft
            // variant: solar penumbra from the moment blocker (per-cascade
            // pad2.x scale, pad2.y softness UI).
            uint evsm = hot.evsmMode;
            if (evsm != 0u)
                shadow = GetShadowFactorEvsmCascadedFromPC(0, IN.worldPos, shadowFaceN, light,
                    (uint) light.shadow_map_index, EVSM_EXPONENT, clipPos.xy);
            else
                // PCF depth atlas: hardware SampleCmpLevelZero (visibility
                // interpolation) — the COMPARISON sampler
                // (pc.comparisonSamplerId), never the regular sampler.
                shadow = GetShadowFactorCascadedFromPC(pc.comparisonSamplerId, IN.worldPos, shadowFaceN, light);
        }
        // PARKED: legacy single-map path kept in shadows.hlsli but disabled.
        // else
        //     shadow = GetShadowFactor(1, IN.worldPos, light);
    }

    const float crownShadow = 1.f - shadow;
    // Sun contact shadows (Engine/Rendergraph/contact_shadow.h - the
    // pre-Main depth raymarch): short-range screen-space sun occlusion
    // the CSM texel size cannot resolve, min'd with the cascade factor
    // - NOT multiplied: both are partial-visibility estimates of the
    // SAME light, a product would double-darken the penumbra overlap
    // (the artistic-approximation union, not a physically exact one).
    // frame.contactShadowIndex is the frame-uniform publish whose gate
    // mirrors the emission gate exactly, so the tap never reads a
    // stale/unwritten texture. Sampler 0 = linear (the EVSM moments'
    // slot): the half-res target bilinearly upsamples, full-res is
    // 1:1. Runs identically over the PCF and EVSM branches above.
    // Per-material receive gate (MATERIAL_RECEIVE_CONTACT_SHADOWS -
    // the emissiveFactor.w flags word): a material can opt out of
    // RECEIVING the march's visibility (mirror-like surfaces,
    // emissive props); the march itself still runs and the cascade
    // shadow is untouched. Opt-in bit - paks cooked before the flag
    // carry w=0 and receive nothing (recook, the no-conversion policy).
    const bool receiveContactShadows =
        (asuint(mat.emissiveFactor.w) & MATERIAL_RECEIVE_CONTACT_SHADOWS) != 0u;
    if (frame.contactShadowIndex != 0xffffffffu && receiveContactShadows)
    {
        float2 csUv = clipPos.xy * frame.invViewportSize;
        float contactVisibility = textures[
            NonUniformResourceIndex(frame.contactShadowIndex)]
            .Sample(samplers[0], csUv).r;
        shadow = min(shadow, saturate(contactVisibility));
    }

    // Opt-in microfiber cloth BRDF (Neubelt & Pettineo, The Order: 1886).
    // Reuses the existing roughness control, normal map and specular AA.
    const bool clothSheen = (surfaceFlags & MATERIAL_CLOTH_SHEEN) != 0u;
    float skinWide = 0.0f;
    if (litSpecular != 0u && !clothSheen && (surfaceFlags & MATERIAL_SKIN_DUAL_LOBE) != 0u)
    {
        // Add independent broadening in the same roughness^4 domain as
        // specular AA. Preserve the normal variance already in both lobes.
        float alpha = shadingRoughness * shadingRoughness;
        const float wideAlpha = 0.55f * 0.55f;
        skinWide = sqrt(sqrt(saturate(alpha * alpha + wideAlpha * wideAlpha)));
    }
    float dg = DirectGGX(N, H, V, L, shadingRoughness, skinWide);
    float3 F = FresnelSchlick(HdotV, F0);

    float3 kS = F;
    float3 kD = float3(1.0f, 1.0f, 1.0f) - kS;
    kD *= 1.0f - metallic;

    float3 numerator = dg * F;
    float denominator = max(4.0f * NdotV * NdotL, 1e-7f);
    // Far-LOD quality (SPEC_LIT_SPECULAR): Lambert-only "simplified
    // BRDF" - the lobe is zero and kD loses the Fresnel complement, so
    // the far program shades pure diffuse. The specular env sample, the
    // per-light specular and the GI specular crossover key off the same
    // constant below.
    float3 specular = (litSpecular != 0u)
        ? numerator / denominator : float3(0.0f, 0.0f, 0.0f);
    if (clothSheen && litSpecular != 0u)
    {
        // Modified Ashikhmin-Premoze velvet distribution (Order: 1886).
        // Broad grazing-angle backscatter; stable at NdotH = 1.
        const float alpha2 = max(shadingRoughness * shadingRoughness, 0.0016f);
        const float sin2ThetaH = saturate(1.0f - NdotH * NdotH);
        const float velvetD = (2.0f + 1.0f / alpha2) *
            pow(max(sin2ThetaH, 1e-6f), 0.5f / alpha2) / (2.0f * PI);
        // The Order's smooth visibility denominator, rather than GGX Smith.
        const float velvetVisibility = 1.0f /
            max(4.0f * (NdotL + NdotV - NdotL * NdotV), 1e-4f);
        specular = F * min(velvetD * velvetVisibility, 64.0f);
    }
    if (litSpecular == 0u)
        kD = float3(1.0f - metallic, 1.0f - metallic, 1.0f - metallic);

    // Diffuse is Lambert * (1/PI) folded into kD
    float3 diffuse = kD * baseColor / PI;

    // Thin cutout foliage (MASK) transmits light: wrap the diffuse NdotL
    // so backlit/shaded leaves stay readable instead of pitch black.
    // Front-lit (NdotL=1) is unchanged; specular keeps the true NdotL.
    // Opaque PBR materials are untouched.
    const float translucency = saturate(mat.ambient.w) * (vegetation ? leafSurface.b : 1.0f);
    float3 NdotLWrap = NdotL.xxx;
    if (shadingModelF == 2.0f)
    {
        const float w = 0.5f;
        float t = saturate((NdotL + w) / (1.0f + w));
        NdotLWrap = (t * t).xxx;
    }
    if (translucency > 0.0f && metallic < 1.0f)
        NdotLWrap = EvaluateSubsurfaceDiffuse(dot(N, L), translucency);

    float3 direct = (diffuse * NdotLWrap + specular * NdotL) * lightColor * shadow;

    // Thin-surface backlighting for fully opaque materials. The existing
    // material-buffer ambient.w lane defaults to 0, so legacy materials
    // keep their rendering and the existing opaque GPU-driven PSO/batches.
    // Vegetation keeps a diffuse transmission floor to avoid treating
    // self-shadow on the front of a leaf as complete rear occlusion.
    if (translucency > 0.0f)
    {
        float back = saturate(-dot(N, L));
        float3 transmitted = baseColor * (1.0f - metallic);
        if (vegetation) {
            // Transmitted sunlight warms when looking through the leaf.
            // Retain a small diffuse term under self-shadow, attenuate by AO.
            float through = saturate(dot(-V, L));
            through *= through;
            transmitted *= float3(1.24f, 1.12f, 0.75f) * (1.1f + 1.4f * through * through)
                         * (0.48f + 0.52f * shadow) * leafSurface.r;
        }
        direct += (transmitted / PI) * lightColor * (translucency * back);
    }

    // ---------------------------------------------------------------
    // Forward+ tiled point/spot lights (depth-prepassed, GPU-culled).
    // Uses Deferred Shadows (hot.dsEnabled): iterate the phase-4 FINAL
    // light list of the pixel's 8x8 Shadow Tile; per-light shadow
    // factor is the precomputed VisibilityBuffer value (fully-lit
    // flag or one byte from the tile's 64B slot) — no atlas sampling
    // in the lighting pass. Legacy inline spot-shadow path removed.
    // Directional light + CSM above is separate.
    // ---------------------------------------------------------------
    const uint nlights = min(pc.fpLightCount, (uint) MAX_FP_LIGHTS);
    
    // Hoist buffer pointers — keeps descriptors in registers, reduces
    // address calculation overhead inside the hot loops.
    GPU_PTR(ForwardPlusLightBuffer) fpLightsBuf= pc.fpLights;

    if (hot.dsEnabled != 0u && hot.dsTileCountX > 0u)
    {
        const uint2 pix = (uint2) clipPos.xy;
        if (pix.x < (uint) hot.viewportSize.x && pix.y < (uint) hot.viewportSize.y)
        {
            // Hoist the DS BDA fields too: the per-pixel light loop reads
            // the tile state, the light list and the visibility slots, and
            // every inline frame.ds*.Get() re-loads its 64-bit address out
            // of `frame` first. Same reason fpLightsBuf is hoisted above.
            GPU_PTR(DsTileStateBuffer) dsTileState = frame.dsTileState;
            GPU_PTR(DsLightListBuffer) dsLightList = frame.dsLightList;
            GPU_PTR(DsVisibilityBuffer) dsVisibility = frame.dsVisibility;
            const uint tileIdx = (pix.y >> 3) * hot.dsTileCountX + (pix.x >> 3);
            const uint2 st = uint2(
                dsTileState.Get().states[tileIdx * 4u],
                min(dsTileState.Get().states[tileIdx * 4u + 1u],
                    (uint) DS_MAX_LIGHTS_PER_TILE));
            // Pixel index inside the Shadow Tile (phase-4 byte mapping).
            const uint localIdx = (pix.x & 7u) + (pix.y & 7u) * 8u;
            for (uint i = 0u; i < st.y; ++i)
            {
                if (st.x + i >= (uint) DS_MAX_LIST_UINTS)
                    break; // saturated/invalid slot: nothing valid follows
                const uint entry = dsLightList.Get().entries[st.x + i];
                const uint li = entry & 0x3FFu;
                const uint slotInfo = entry >> DS_LIGHT_IDX_BITS;
                float vis = 1.0f;
                if (slotInfo != DS_SLOT_ALL_LIT)
                    vis = DsLoadVisibility(dsVisibility, slotInfo, localIdx);
                if (li >= nlights)
                    continue;
                if ((fpLightsBuf.Get().lights[li].layerMask & IN.lightLayerMask) == 0u)
                    continue;
                EvaluateForwardPlusLight(fpLightsBuf.Get().lights[li],
                    IN.worldPos, geomN, N, V, F0, shadingRoughness, skinWide,
                    baseColor, metallic, translucency, NdotV,
                    false, vis, clipPos.xy, hot.time, direct);
            }
        }
    }
    // Legacy inline spot-shadow path (pc.fpTileIndices.Get().indices[] + 
    // GetSpotShadowFactorFromPC) removed — use Deferred Shadows instead.

    // Ambient / sky-IBL floor (hemispherical sky) plus baked GI.
    // The baked sources (below) carry the COMPLETE ambient — sky +
    // sun/spot bounce, real materials — so a covered pixel takes its
    // source ALONE: the analytic sky IBL (and the legacy material
    // ambient) is the FALLBACK for pixels no baked source covers,
    // never an additive base. No blind ambient value rides on top of
    // a covered pixel (that was the historical ~30x sky double-count:
    // sky baked into the source AND added again here).
    float3 irradiance = EvaluateIrradiance(N, frame.env);
    // Match the near-field canopy transmission on the terrain. Restrict
    // this estimate to the sky fallback. Local GI still replaces it.
    [branch] if (frame.canopyGround != 0 && crownShadow > 0.f &&
                 frame.env.sunColor.w > 0.f && L.y > 0.f && metallic < 1.f)
    {
        float distanceToEye = length(frame.cameraPos.xyz - IN.worldPos);
        [branch] if (distanceToEye < 512.f)
        {
            float cover = GroundCrownCover(frame.canopyGround, IN.worldPos);
            if (cover > 0.f)
                cover *= StandCrownArea(frame.canopyGround, IN.worldPos.xz, frame.canopyArea.xx).x;
            float bounce = CanopyShadowWeight(cover, crownShadow, distanceToEye);
            [branch] if (bounce > 0.f)
            {
                float3 beam = frame.env.sunColor.rgb * frame.env.sunColor.w;
                if (frame.clouds.cloudUvScale > 0.f)
                    beam *= CloudSunVisibility(IN.worldPos, L, frame.time, frame.clouds);
                irradiance += CanopyScatter(beam, L, geomN, irradiance) * bounce;
            }
        }
    }
    if (vegetation && translucency > 0.0f) {
        // Thin leaves see both hemispheres. Redistribute the sky response
        // before the ordinary GI fallback so covered pixels retain their GI.
        float3 reverseSky = EvaluateIrradiance(-N, frame.env);
        irradiance = lerp(irradiance, reverseSky, 0.45f * translucency);
    }
    float iblOn = saturate(frame.env.fogEndAndFlags.w);
    // Linear-HDR diffuse-irradiance capture (SPEC_GI_EXPORT_IRRADIANCE):
    // the combined GI-volume + sky-fallback diffuse E, exported BEFORE
    // albedo — the scenario-quality-comparison input. Set in the
    // GI_VOLUMES block below, written to outEnvSpec at the output.
    float3 giExportE = float3(0.0, 0.0, 0.0);
    float giExportCovered = 0.0;
    // SSGI AO (profiler-driven rework): this shader NO LONGER samples or
    // applies AO. Every AO-sensitive term below (legacyAmbient,
    // ambientDiffuse, envSpec, the baked-GI ambient/specular branches) is
    // accumulated un-occluded into `ambient`/`ambientSpec` and exported
    // PRE-AO through outAoTerm (target1); the SSGI compose pass subtracts
    // aoTerm*(1-aoEff) from the HDR — an exact reconstruction, so AO
    // placement no longer constrains the lighting pass to run after the
    // AO chain (see ssao_compose.frag.hlsl + Engine/Rendergraph/ssgi.h).
    float3 legacyAmbient = baseColor * mat.ambient.rgb * occlusion;
    // Sky IBL diffuse is the ambient FALLBACK, not an additive base: it
    // applies only where no baked source covered the pixel (composed
    // after the source branches below). Baked-covered pixels take the
    // baked field alone — the sum starts EMPTY so no blind ambient
    // value rides on top of a covered pixel (mat.ambient joins only
    // through the uncovered lerp below).
    float3 ambient = float3(0.0f, 0.0f, 0.0f);
    // Specular IBL: reflection-vector env sample weighted by Fresnel.
    // Tile index for the bucketed probe path (same 16px tiling as the FP
    // light/decal lists; 0xffffffffu = no tile -> global probe scan).
    // envVis (GI-visibility proxy) damps the env where the surface cannot
    // actually see the environment its probe captured — set by whichever
    // baked source covers the pixel below; 1 when none does.
    // R/Fenv stay unconditional (cheap ALU): the GI specular crossovers
    // below still reference them - the far program zeroes the composed
    // ambientSpec instead (see the gate before aoTerm). Only the probe
    // SAMPLE (the expensive fetch) is skipped when simplified.
    float3 R = reflect(-V, N);
    float3 Fenv = FresnelSchlickRoughness(NdotV, F0, shadingRoughness);
    // (Same far-LOD gate: no specular env fetch when simplified.)
    float3 rawEnvSpec = float3(0.0f, 0.0f, 0.0f);
    float3 envSpec = float3(0.0f, 0.0f, 0.0f);
    bool envCovered = false; // cubemap probe covered this pixel (specular IBL)
    if (litSpecular != 0u)
    {
        uint specTileIdx = 0xffffffffu;
        {
            uint specTs = max(pc.fpTileSize, 1u);
            uint stx = (uint) (clipPos.x / (float) specTs);
            uint sty = (uint) (clipPos.y / (float) specTs);
            if (stx < pc.fpTileCountX)
                specTileIdx = sty * pc.fpTileCountX + stx;
        }
        rawEnvSpec = EvaluateSpecularEnv(R, Fenv, shadingRoughness, frame.env, IN.worldPos, pc.frameUniforms.Get(), specTileIdx,
            pc.fpLightCount, pc.fpMaxPerTile, pc.fpTileCounts, pc.fpTileIndices, pc.fpLights, metallic, envCovered);
        envSpec = rawEnvSpec * occlusion;
    }
float envVis = 1.0f;
    float3 ambientSpec = envSpec;

    // Common GI variables (declared once, assigned per permutation)
    uint giSource = 0u;
    float3 bakedE = float3(0.0f, 0.0f, 0.0f);
    // F8 must also report missing coverage in GI_NONE (magenta).
    // Previously the no-GI permutation left this at zero, silently
    // rendering ordinary lighting even with the debug flag set.
    uint giDbgMode = frame.giDebug & 0xffu;
    // The "GI intensity" slider is the AMBIENT scale: it must move the
    // sky-IBL fallback too, not only the baked sources. Uncovered
    // pixels used to ignore it entirely (the fallback composed after
    // the scaled branches), so the slider looked dead on unbaked
    // scenes / uncovered geometry.
    const float giScale = max(frame.giIntensity, 0.0f);

    // ---------------------------------------------------------------
    // Static lightmaps (highest-priority static source): draws carrying
    // a cooked lobe count (IN.lmChunk 5..12) sample the atlas at the
    // cooked chart uv. Skipped in the GI_NONE permutation (no baked GI
    // by contract) — every other variant resolves lightmapped pixels
    // here, and the permutation chain below only ever sees pixels no
    // baked source covered (its sky fallback keys on giSource == 0u).
    // ---------------------------------------------------------------
#if !defined(GI_NONE)
    // IN.lmChunk = cooked lobe count (5/6/9/12; 0xFFFFFFFF = none).
    // Transmissive (AlphaMode::Blend) materials sample no baked DIFFUSE
    // (same rule as every source): glass has no diffuse lobe, and shading
    // one as if opaque makes every probe-lit pane glow. The source is
    // still resolved (giSource/bakedE drive the debug views) and its
    // SPECULAR below still applies; only the diffuse add is skipped.
    if (frame.lmEnabled != 0u && IN.lmChunk >= 5u && IN.lmChunk <= 12u)
    {
        float3 lmAmps[SG_LM_MAX_LOBES];
        if (SgLmSampleAtlas(frame, IN.lmChunk, IN.lightmapUv, lmAmps))
        {
            const uint lmLobes = IN.lmChunk;
            const float lmScale = max(frame.giIntensity, 0.0f);
            // Lightmap evaluation uses the GEOMETRIC normal (geomN),
            // never the normal-mapped N: the amplitudes were fit
            // per-texel for the surface's own orientation, and the SG
            // reconstruction is only constrained around that
            // hemisphere — per-pixel normal-map tilts read it in
            // poorly-constrained directions and present flat surfaces
            // as curved/domed. Normal maps stay in force for the
            // direct sun/spot terms and the env specular below.
            const float3 lmE = SgLmDiffuseIrradiance(lmAmps, lmLobes, geomN) * lmScale;
            giSource = 1u;
            bakedE = lmE;
            // Spec occlusion from the baked field (same normal the
            // lightmap was fit for): gold trim under roofs must not
            // mirror the sunlit courtyard it cannot see.
            envVis = SpecularOcclusionFromGI(lmE, lmScale, geomN, frame.env, shadingRoughness);
            ambientSpec = envSpec * envVis;
            if (!isBlendMat)
                ambient += kD * baseColor * (lmE / PI) * occlusion;
            const float lmRoughW = saturate((shadingRoughness - 0.15f) / 0.25f);
            if (lmRoughW > 0.0f)
            {
                // Reflection-SG specular (SgGiSpecular's model): anchored
                // to the GEOMETRIC normal like the diffuse above (the SG
                // reconstruction is only constrained around the surface
                // orientation the amplitudes were fit for), Fresnel
                // applied once here instead of per-lobe. The roughness
                // early-out keeps smooth surfaces on the env cubemap.
                const float3 Rlm = reflect(-V, geomN);
                const float3 lmSpec = SgLmSpecular(lmAmps, lmLobes, Rlm,
                    shadingRoughness) * lmScale * Fenv * occlusion;
                ambientSpec = lerp(ambientSpec, lmSpec, lmRoughW);
            }
        }
    }
#endif

    // ---------------------------------------------------------------
    // GI permutations (set via SPEC_GI_VARIANT specialization constant):
    //   GI_NONE    (0): No baked GI, sky IBL fallback only
    //   [1]        : RETIRED — the legacy sparse-octree world field (the
    //                .sggi runtime is deleted; the ID stays reserved so
    //                the shared specialization ABI never renumbers)
    //   GI_REGULAR (2): Regular 3D probe grids (SgRegularSampleFrame)
    //   GI_VOLUMES (3): Convex volumes over the sky base (the GI_FULL
    //                rename — the octree underneath is gone; volumes
    //                blend by ordered priority, the sky serves the
    //                uncovered fade)
    // ---------------------------------------------------------------
#if defined(GI_NONE)
    // All uncovered surfaces share the fallback after the GI permutations.
#elif defined(GI_REGULAR)
    // Regular 3D probe grids (artist OBBs)
    giDbgMode = frame.giDebug & 0xffu;

    if (frame.regEnabled != 0u)
    {
        float3 regAmps[SG_GI_LOBES];
        if (SgRegularSampleFrame(frame, IN.worldPos, regAmps))
        {
            const float3 regE = SgGiDiffuseIrradiance(regAmps, N) * giScale;
            giSource = 2u;
            bakedE = regE;
            envVis = SpecularOcclusionFromGI(regE, giScale, N, frame.env, shadingRoughness);
            ambientSpec = envSpec * envVis;
            if (!isBlendMat)
                ambient += kD * baseColor * (regE / PI) * occlusion;
            // Grid/volume SG specular crossover (0.45)
            const float regRoughW = saturate((shadingRoughness - 0.45f) / 0.25f);
            if (regRoughW > 0.0f)
            {
                const float3 regSpec = SgGiSpecular(regAmps, R, shadingRoughness)
                    * giScale * Fenv * occlusion;
                ambientSpec = lerp(ambientSpec, regSpec, regRoughW);
            }
        }
    }

#elif defined(GI_VOLUMES)
    // Volumes-over-sky GI: convex volumes composited by ordered priority
    // (the high->low transmittance form, sg_gi_volume.hlsli). A volume
    // with weight 1 fully owns the pixel — the transmission drops to 0
    // and the sky gather below never runs; the deep-inside pixel pays
    // its 7 texture taps and nothing else. The RETIRED octree base is
    // gone (stage 3 of the .sggi retirement): the uncovered fade rides
    // the analytic sky diffuse, iblOn-gated so the isolation modes
    // (Baked/Probes) keep their meaning at the fade edges.
    giDbgMode = frame.giDebug & 0xffu;
    float3 E;
    float3 specAmps[SG_GI_LOBES];
    bool covered = false;

    // Convex volumes: the SG path blends 9 lobes then evaluates diffuse +
    // specular; the octahedral path (giOctaCompile) fetches pre-evaluated
    // diffuse per corner and drops the SG specular crossover (cubemap-only);
    // the hybrid path (giHybridCompile) keeps the octahedral diffuse but
    // restores the SG roughW specular crossover, fetching SG coefficients
    // ONLY on the rough (roughW > 0) subset.
    // The compact atlases contain A only. Paired probes need the SG
    // composite for both diffuse and specular, including at the endpoints.
    const bool singleSet = frame.giBlendEnabled == 0u;
    if (giHybridCompile != 0u && singleSet)
    {
        float3 octaE;
        float volTrans = 1.0;
        bool volHit = false;
        SgGiVolumeCompositeOctahedral(pc.frameUniforms, SgGiVolumeTileMask(pc.frameUniforms, clipPos.xy),
            IN.worldPos, N, octaE, volTrans, volHit);
        E = octaE;
        E += irradiance * (iblOn * volTrans); // analytic sky diffuse base
        covered = volHit;
        if (covered)
        {
            const float3 giE = E * giScale;
            giSource = 4u;
            bakedE = giE;
            envVis = SpecularOcclusionFromGI(giE, giScale, N, frame.env, shadingRoughness);
            if ((frame.flags & FRAME_FLAG_GI_FIXED_ENVVIS) != uint64_t(0))
                envVis = 1.0;
            ambientSpec = envSpec * envVis;
            if (!isBlendMat)
                ambient += kD * baseColor * (giE / PI) * occlusion;
            // SG specular crossover, GATED: the expensive 9-lobe fetch only
            // runs on the rough subset (roughW > 0). The crossover math
            // matches the SG path below exactly.
            const float roughW = saturate((shadingRoughness - 0.45f) / 0.25f);
            if (roughW > 0.0f)
            {
                float3 specAmps[SG_GI_LOBES];
                float specTrans;
                bool specHit;
                SgGiVolumeComposite(pc.frameUniforms, SgGiVolumeTileMask(pc.frameUniforms, clipPos.xy), IN.worldPos,
                    specAmps, specTrans, specHit);
                const float3 giSpecular =
                    SgGiSpecular(specAmps, R, shadingRoughness) * giScale * Fenv * occlusion;
                ambientSpec = lerp(ambientSpec, giSpecular, roughW);
            }
        }
    }
    else if (giCompactSpecCompile != 0u && singleSet)
    {
        // Compact rough-specular path: octahedral diffuse + the baked SG
        // specular response sampled from the compact atlas (the 9-lobe SG
        // amplitude reconstruction replaced by directional lookups). The
        // cubemap control region + roughW crossover semantics are unchanged.
        float3 octaE;
        float volTrans = 1.0;
        bool volHit = false;
        SgGiVolumeCompositeOctahedral(pc.frameUniforms, SgGiVolumeTileMask(pc.frameUniforms, clipPos.xy),
            IN.worldPos, N, octaE, volTrans, volHit);
        E = octaE;
        E += irradiance * (iblOn * volTrans); // analytic sky diffuse base
        covered = volHit;
        if (covered)
        {
            const float3 giE = E * giScale;
            giSource = 4u;
            bakedE = giE;
            envVis = SpecularOcclusionFromGI(giE, giScale, N, frame.env, shadingRoughness);
            if ((frame.flags & FRAME_FLAG_GI_FIXED_ENVVIS) != uint64_t(0))
                envVis = 1.0;
            ambientSpec = envSpec * envVis;
            if (!isBlendMat)
                ambient += kD * baseColor * (giE / PI) * occlusion;
            const float roughW = saturate((shadingRoughness - 0.45f) / 0.25f);
            if (roughW > 0.0f)
            {
                float3 compactSpec;
                SgGiVolumeCompositeSpecular(pc.frameUniforms, SgGiVolumeTileMask(pc.frameUniforms, clipPos.xy),
                    IN.worldPos, R, shadingRoughness, compactSpec);
                const float3 giSpecular = compactSpec * giScale * Fenv * occlusion;
                ambientSpec = lerp(ambientSpec, giSpecular, roughW);
            }
        }
    }
    else if (giOctaCompile != 0u && singleSet)
    {
        float3 octaE;
        float volTrans = 1.0;
        bool volHit = false;
        SgGiVolumeCompositeOctahedral(pc.frameUniforms, SgGiVolumeTileMask(pc.frameUniforms, clipPos.xy),
            IN.worldPos, N, octaE, volTrans, volHit);
        E = octaE;
        E += irradiance * (iblOn * volTrans); // analytic sky diffuse base
        covered = volHit;
        if (covered)
        {
            const float3 giE = E * giScale;
            giSource = 4u;
            bakedE = giE;
            envVis = SpecularOcclusionFromGI(giE, giScale, N, frame.env, shadingRoughness);
            if ((frame.flags & FRAME_FLAG_GI_FIXED_ENVVIS) != uint64_t(0))
                envVis = 1.0;
            ambientSpec = envSpec * envVis;
            if (!isBlendMat)
                ambient += kD * baseColor * (giE / PI) * occlusion;
            // No SgGiSpecular crossover here — the octahedral atlas stores
            // diffuse only, so rough surfaces keep the GGX cubemap specular.
        }
    }
    else
    {
        float3 volAmps[SG_GI_LOBES];
        float volTrans = 1.0;
        bool volHit = false;
        SgGiVolumeComposite(pc.frameUniforms, SgGiVolumeTileMask(pc.frameUniforms, clipPos.xy), IN.worldPos,
            volAmps, volTrans, volHit);

        // Base + volumes — every consumer (E, spec amps, the fog-leg mean)
        // is LINEAR in the lobe amps, so the one accumulated amp set
        // evaluates them all:
        //   E    = irr(volAmps) + skyE * volTrans
        //   spec = volAmps      (the sky's specular lives in ambientSpec —
        //                        the uncovered spec base is ZERO amps, and
        //                        the first volume blends in by its weight
        //                        like every other source)
        E = SgGiDiffuseIrradiance(volAmps, N);
        [unroll]
        for (uint sA = 0; sA < SG_GI_LOBES; ++sA)
            specAmps[sA] = volAmps[sA];
        E += irradiance * (iblOn * volTrans); // analytic sky diffuse base
        covered = volHit;

        if (covered)
        {
            const float3 giE = E * giScale;
            giSource = 4u;
            bakedE = giE;
            envVis = SpecularOcclusionFromGI(giE, giScale, N, frame.env, shadingRoughness);
            if ((frame.flags & FRAME_FLAG_GI_FIXED_ENVVIS) != uint64_t(0))
                envVis = 1.0;
            ambientSpec = envSpec * envVis;
            if (!isBlendMat)
                ambient += kD * baseColor * (giE / PI) * occlusion;
            const float roughW = saturate((shadingRoughness - 0.45f) / 0.25f);
            if (roughW > 0.0f)
            {
                const float3 giSpecular =
                    SgGiSpecular(specAmps, R, shadingRoughness) * giScale
                    * Fenv * occlusion;
                ambientSpec = lerp(ambientSpec, giSpecular, roughW);
            }
        }
    }
    // Capture the combined diffuse irradiance (before albedo) for the
    // scenario-quality-comparison export. E + covered are in scope here
    // (the GI_VOLUMES permutation); the export is GI-volume A/B only.
    giExportE = E;
    giExportCovered = covered ? 1.0 : 0.0;
#endif // GI permutations

    // ---------------------------------------------------------------
    // Sky IBL fallback: pixels no baked source covered take the
    // analytic sky diffuse (or the legacy constant ambient when the IBL
    // flag is off). Covered pixels keep the baked field alone — the
    // sky never adds on top of a baked source. Blend pixels take no
    // diffuse fallback either (same glow reason as above): transmitted
    // background plus specular IBL only.
    // ---------------------------------------------------------------
    if (giSource == 0u && !isBlendMat)
    {
        ambient = lerp(legacyAmbient, kD * baseColor * irradiance * occlusion, iblOn) * giScale;
    }

    // ---------------------------------------------------------------
    // DDGI (dynamic diffuse GI, Rendergraph/ddgi.h): blend the probe
    // field over the baked/sky diffuse ambient slice (the spec §6
    // replacement — lerp(existing, kD*baseColor*E/pi, strength)). ONE
    // diffuse owner at a time: DDGI composes over the existing slice,
    // never adds a second full term. Skipped for blend materials (no
    // diffuse lobe) and for points outside/without a valid probe.
    // DdgiParams.debug = 1 renders the raw probe irradiance E
    // (HDR, no albedo) so the field is directly visible — magenta = the
    // point is outside every volume / no valid probe (sky fallback).
    // ---------------------------------------------------------------
    const DdgiParams ddgiParams = frame.ddgiParams.Get();
    if (ddgiParams.enabled != 0u || ddgiParams.bakedPageCount != 0u)
    {
        // With no live cascades the guarded samplers return zero coverage.
        // Apply strength once, after choosing the probe field at this pixel.
        const float strength = saturate(ddgiParams.strength);
        const float outerWeight = DdgiOuterWeight(ddgiParams, frame.cameraPos, IN.worldPos);
        const float roughW = saturate((shadingRoughness - 0.2f) / 0.5f);
        const bool wantSpecular = !envCovered && litSpecular != 0u && roughW > 0.0f &&
                                  ddgiParams.debug == 0u;
        DdgiSamplePair field = (DdgiSamplePair)0;
        if (outerWeight > 0.0f &&
            ((!isBlendMat && ddgiParams.debug == 0u) || ddgiParams.debug == 1u))
            field = DdgiSampleIrradiance(ddgiParams, frame.cameraPos, IN.worldPos, geomN,
                                         N, R, wantSpecular);
        const DdgiSampleResult ddgi = field.diffuse;
        const float dynamicWeight = outerWeight * ddgi.valid;
        // Visibility-aware pages own covered interiors beyond the fine grid.
        // Keep the baked visibility as the camera recedes from an enclosed surface.
        const bool needPage = ddgiParams.bakedPageCount != 0u && dynamicWeight < 1.0f;
        if (ddgiParams.debug == 1u)
        {
            OUT.outAoTerm = float4(0.0f, 0.0f, 0.0f, 0.0f);
            OUT.outEnvSpec = float4(0.0f, 0.0f, 0.0f, 0.0f);
            // The field now carries the shadow-tested SUN (§4 landed), so its
            // energy scale is the sun's (sunColor.w, lux) — NOT the analytic
            // sky (ground.w) this view used to normalize against. Normalize by
            // the LARGER of the two so sun-lit reads ≈ 1 and shadowed ≈ 0;
            // dividing by the sky scale alone blew the sun-lit field up to ~1e3
            // and clipped it to white.
            const float ddgiNorm = max(max(frame.env.ground.w, frame.env.sunColor.w / PI), 1e-4f);
            // E/pi is the diffuse radiance; dividing by the source scale
            // normalizes sun/sky-lit to ~1.0 and occluded to ~0. The debug-view
            // exposure is a FIXED 0.001 (kDebugViewExposure), so pre-scale by
            // its inverse so the normalized field survives the tonemap (the
            // flat debug shaders get the same 1/exposure gain from the C++
            // side; the lit-path DDGI branch hardcodes it).
            //
            // Far-cascade base: mirror the lit path so this view shows the SAME
            // E the shader shades with — the baked pages (when present) are the
            // field the dynamic cascade fades into; near the camera the dynamic
            // field wins, beyond the coarse cascade the baked field is the owner.
            float3 E = float3(0.0f, 0.0f, 0.0f);
            float valid = 0.0f;
            if (needPage)
            {
                const DdgiSampleResult page =
                    DdgiSampleBakedPages(ddgiParams, IN.worldPos, geomN, N);
                if (page.valid > 0.0f)
                {
                    E = page.irradiance;
                    valid = 1.0f;
                }
            }
            if (valid == 0.0f && giSource != 0u)
            {
                // The regular baked-GI base also covers gaps between pages.
                E = bakedE;
                valid = 1.0f;
            }
            if (dynamicWeight > 0.0f)
            {
                E = valid > 0.0f ? lerp(E, ddgi.irradiance, dynamicWeight) : ddgi.irradiance;
                valid = 1.0f;
            }
            OUT.outColor = valid > 0.0f
                               ? float4(SanitizeHdr(E / PI / ddgiNorm * 1000.0f), 1.0f)
                               : float4(800.0f, 0.0f, 800.0f, 1.0f); // magenta, pre-scaled like E
            return OUT;
        }
        if (ddgiParams.debug == 2u)
        {
            OUT.outAoTerm = float4(0.0f, 0.0f, 0.0f, 0.0f);
            OUT.outEnvSpec = float4(0.0f, 0.0f, 0.0f, 0.0f);
            // Color-coded cascade coverage: fine = green, coarse = blue,
            // baked = red; the fine->coarse and coarse->baked blend edges mix
            // the adjacent colors by their weights.
            const DdgiCascadeDebug cascades =
                DdgiSampleCascades(ddgiParams, frame.cameraPos, IN.worldPos, geomN, N);
            OUT.outColor = float4(SanitizeHdr(DdgiCascadeDebugColor(cascades) * 1000.0f), 1.0f);
            return OUT;
        }
        if (ddgiParams.debug == 3u)
        {
            OUT.outAoTerm = float4(0.0f, 0.0f, 0.0f, 0.0f);
            OUT.outEnvSpec = float4(0.0f, 0.0f, 0.0f, 0.0f);
            // Baked-page field ONLY (raw irradiance, same normalization as the
            // debug==1 view) — an A/B for whether the frozen far field carries
            // the same energy (sun + indirect) as the live field.
            const float ddgiNorm = max(max(frame.env.ground.w, frame.env.sunColor.w / PI), 1e-4f);
            const DdgiSampleResult page =
                DdgiSampleBakedPages(ddgiParams, IN.worldPos, geomN, N);
            OUT.outColor = page.valid > 0.0f
                               ? float4(SanitizeHdr(page.irradiance / PI / ddgiNorm * 1000.0f), 1.0f)
                               : float4(800.0f, 0.0f, 800.0f, 1.0f);
            return OUT;
        }
        if (!isBlendMat)
        {
            // Interpolate linear irradiance first so shadow lift is independent
            // of the current mix of live probes, solar keys and baked pages.
            DdgiSampleResult page = (DdgiSampleResult)0;
            if (needPage)
                page = DdgiSampleBakedPages(ddgiParams, IN.worldPos, geomN, N);
            const float live = ddgiParams.debug == 4u ? 0.0f : dynamicWeight;
            const float coverage = page.valid > 0.0f ? 1.0f : live;
            float3 E = page.valid > 0.0f ? lerp(page.irradiance, ddgi.irradiance, live)
                                         : ddgi.irradiance;
            const float gain = ProbeShadowGain(E, frame.env.ground.w);
            E *= lerp(1.0f, gain, ddgiParams.shadowLift);
            const float3 ddgiTarget = kD * baseColor * (E / PI) * occlusion;
            if (live > 0.0f)
            {
                // DDGI rough-specular fallback: an uncovered pixel (no cubemap
                // probe) would mirror the UNOCCLUDED analytic sky — far too bright
                // inside. Use the OCCLUDED DDGI field toward R as the rough-spec
                // environment instead. Sharp lobes keep the sky/SSR (E(R)/pi is a
                // rough proxy only), so the fallback ramps in with roughness.
                if (field.specular.valid > 0.0f)
                {
                    const float gloss = 1.0f - clamp(shadingRoughness, 0.0f, 1.0f);
                    const float3 ddgiSpecCol = field.specular.irradiance / PI
                        * Fenv * EnvSpecFade(gloss, metallic) * occlusion;
                    // Directional bins can lose coarse coverage independently.
                    // Apply the shared fine fade only once when both fall back.
                    const float specWeight = outerWeight * min(ddgi.valid, field.specular.valid);
                    ambientSpec = lerp(ambientSpec, ddgiSpecCol, strength * specWeight * roughW);
                }
            }
            ambient = lerp(ambient, ddgiTarget, strength * coverage);
        }
    }

    // ---------------------------------------------------------------
    // Screen-space irradiance belongs to the opaque receiver at this
    // raster pixel. Material UVs can wrap, be mirrored or be absent.
    [branch] if (frame.ssProbesEnabled != 0u && !isBlendMat)
    {
        Texture2D field = textures[NonUniformResourceIndex(frame.ssProbesImageIndex)];
        Texture2D positions = textures[NonUniformResourceIndex(frame.ssProbesWorldPosIndex)];
        const int2 grid = int2(frame.ssProbesTileGrid & 0xffffu, frame.ssProbesTileGrid >> 16u);
        const float2 tileUV = clipPos.xy * frame.invViewportSize * float2(grid);
        if (frame.ssProbesDebug == 2u)
        {
            OUT.outAoTerm = 0.0f;
            OUT.outEnvSpec = 0.0f;
            const int2 cell = clamp(int2(tileUV), 0, grid - 1);
            const float age = positions.Load(int3(cell, 0)).w;
            float3 col = age < 0.0f ? float3(0.02f, 0.02f, 0.12f) :
                lerp(float3(0.10f, 0.85f, 0.15f), float3(0.90f, 0.10f, 0.10f), saturate(age / 4.0f));
            const float2 edge = min(frac(tileUV), 1.0f - frac(tileUV));
            // Cyan centres identify tiles with an additional depth layer.
            if (field.Load(int3(cell, 0)).a < 0.0f && min(edge.x, edge.y) > 0.35f)
                col = float3(0.0f, 0.9f, 1.0f);
            if (min(edge.x, edge.y) < 0.04f)
                col = float3(1.0f, 0.0f, 1.0f);
            OUT.outColor = float4(SanitizeHdr(col * (0.18f / max(frame.exposure, 1e-6f))), 1.0f);
            return OUT;
        }

        // A 2x2 gather can lose its only matching sample at a grid line.
        // Overlap three centres per axis and fade continuously to a local
        // estimate when thin surfaces miss all the well-aligned samples.
        const int2 base = int2(floor(tileUV));
        const float3 wx = SsSpline(frac(tileUV.x));
        const float3 wy = SsSpline(frac(tileUV.y));
        const float step = SsFootprint(rcp(max(clipPos.w, 1e-6f)), frame.proj[1][1], float(grid.y));
        const float invStep = rcp(step);
        const float invPlane = rcp(0.01f + 0.32f * step);
        float3 sum = 0.0f;
        float total = 0.0f;
        float coverage = 0.0f;
        [unroll] for (int i = 0; i < 9; ++i)
        {
            const int2 offset = int2(i % 3, i / 3) - 1;
            const int3 tap = int3(clamp(base + offset, 0, grid - 1), 0);
            const float4 first = field.Load(tap);
            const float spatial = wx[i % 3] * wy[i / 3];
            float tileCoverage = 0.0f;
            // Negative alpha in the filtered grid announces a second
            // surface. A flat tile only pays for the original two loads.
            [unroll] for (int layer = 0; layer < 2; ++layer)
            {
                [branch] if (layer != 0 && first.a >= 0.0f)
                    break;
                const int3 coord = tap + int3(0, layer * grid.y, 0);
                const float4 E = layer == 0 ? first : field.Load(coord);
                const float3 delta = positions.Load(coord).xyz - IN.worldPos;
                const float3 n = SsUnpackNormal(abs(E.a));
                const float facing = saturate((dot(n, geomN) - 0.25f) * 2.0f);
                const float plane = dot(delta, n) * invPlane;
                const float d2 = dot(delta, delta) * invStep * invStep;
                const float nearWeight = E.a != 0.0f ? spatial * rcp(1.0f + 0.12f * d2) : 0.0f;
                const float surface = facing * rcp(1.0f + plane * plane);
                const float w = nearWeight * (surface * surface + 0.02f);
                sum += w * E.rgb;
                total += w;
                tileCoverage = max(tileCoverage, nearWeight);
            }
            // Two depths in a tile must never double its screen coverage.
            coverage += tileCoverage;
        }
        // A continuous handoff also matters for specular occlusion. A hard
        // cut here exposes unoccluded sky along the edges of the grid.
        const float support = smoothstep(0.0f, 0.12f, coverage);
        const float3 raw = sum / max(total, 1e-6f);
        const float gain = ProbeShadowGain(raw, frame.env.ground.w);
        bakedE = raw * lerp(1.0f, gain, ddgiParams.shadowLift) * giScale;
        giSource = support > 0.0f ? 5u : 0u;
        ambient = lerp(ambient, kD * baseColor * (bakedE / PI) * occlusion, support);
        if (!envCovered)
            envVis = lerp(envVis, SpecularOcclusionFromGI(bakedE, giScale, geomN, frame.env,
                                                         shadingRoughness), support);
        ambientSpec = envSpec * envVis;
        if (frame.ssProbesDebug == 1u)
        {
            OUT.outAoTerm = 0.0f;
            OUT.outEnvSpec = 0.0f;
            OUT.outColor = float4(SanitizeHdr(raw * support), 1.0f);
            return OUT;
        }
    }

    // ---------------------------------------------------------------
    // GI baked debug views (R / F8 cycle in the app UI):
    //   1 = flat irradiance of whichever source lit this pixel (no
    //       albedo, exposure-scaled) — coverage + brightness at a glance.
    //   2 = source palette (the static/dynamic separation): red =
    //       lightmap (deprecated), green = regular grid (legacy), blue =
    //       octree world field, cyan = convex volume, gold = screen probes.
    //   3 = isolated-level flat (the octree walk gathers ONLY the level
    //       in the frame's giDebug level byte — per-level captures: what
    //       each octave contributes alone; the full-volume fast path
    //       short-circuits the walk, so its flat stays the volume field).
    //   4 = visibility weight sum (wSum): red = 0, yellow = 0.5,
    //       green = 1 (clean/unfiltered).
    //   Magenta = no baked source at this pixel (sky fallback only).
    // The old probe-bisect modes (level isolation, coverage palettes,
    // disagreement heat, ...) are gone — bake-side analysis belongs to
    // GiBaker --analyze.
    // ---------------------------------------------------------------
    if (giDbgMode != 0u)
    {
        // Debug flat colors carry no AO-sensitive lighting: export 0.
        OUT.outAoTerm = float4(0.0f, 0.0f, 0.0f, 0.0f);
        OUT.outEnvSpec = float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (giSource == 0u)
        {
            OUT.outColor = float4(0.8f, 0.0f, 0.8f, 1.0f);
            return OUT;
        }
        if (giDbgMode == 1u)
        {
            // bakedE is HDR radiance (lux-scale): output it RAW — the
            // tonemap applies the exposure (hdr * exposure) exactly once,
            // like the lit path. The old * exposure here double-applied it
            // (exposure ~0.001 -> ~1e-6) and crushed the view to black.
            OUT.outColor = float4(SanitizeHdr(bakedE), 1.0f);
            return OUT;
        }
        if (giDbgMode >= 3u && giDbgMode <= 7u)
        {
            // PROBE DISTANCE / WEIGHT SUM: the nearest probe's minimum 6-axis
            // obstacle distance for the pixel's cell in the first
            // covering volume (the coplanarity check). Red = the
            // probe is ON or IN a surface (dist 0, blocked), yellow
            // = near-surface (the rejection ramp is active), green
            // = open (no rejection). Splotchy clusters of red/yellow
            // reveal the unlucky probe positions.
            // WALK BACKWARD (highest priority first — mirrors
            // SgGiVolumeComposite's selection order): overlapping
            // volumes' debug reads the one that OWNS the lighting.
            // Guard: no covering volume (regular grids only, or the
            // volumes are off) falls to the source palette instead
            // of accessing an invalid volume index.
            uint dbgVol = 0xFFFFFFFFu; // no volume found yet
            [loop]
            for (int dv = int(min(frame.giVolumeCount, (uint)8)) - 1;
                dv >= 0; --dv)
            {
                if ((SgGiVolumeTileMask(pc.frameUniforms, clipPos.xy)
                    & (1u << uint(dv))) == 0u)
                    continue;
                const GiVolumeGpu dV =
                    frame.giVolumes.Get().volumes[uint(dv)];
                if (SgGiVolumeWeight(pc.frameUniforms, dV, IN.worldPos) > 0.0)
                {
                    dbgVol = uint(dv);
                    break;
                }
            }
            if (dbgVol == 0xFFFFFFFFu)
            {
                // No convex volume covers this pixel (regular-grid GI
                // or no GI at all): show the palette, not a bad read.
                float3 pal = (giSource == 2u)
                    ? float3(0.0f, 1.0f, 0.0f)
                    : float3(0.0f, 0.25f, 1.0f);
                OUT.outColor = float4(SanitizeHdr(pal
                    * (0.18f / max(frame.exposure, 1e-6f))), 1.0f);
                return OUT;
            }
            if (giDbgMode == 5u)
            {
                // RAW SG: the plain hardware trilinear read of the 9 baked
                // lobe amplitudes with NO visibility weighting and NO
                // clean-flag gate (SgGiVolumeSample's fast path, taken
                // unconditionally). HDR, like mode 1 — the A/B partner to
                // the visibility-weighted bakedE that mode 1 already shows.
                float3 rawAmps[SG_GI_LOBES];
                SgGiVolumeSampleRaw(pc.frameUniforms, dbgVol, IN.worldPos, rawAmps);
                OUT.outColor = float4(
                    SanitizeHdr(SgGiDiffuseIrradiance(rawAmps, N)), 1.0f);
                return OUT;
            }
            float3 dbgCol;
            if (giDbgMode == 3u)
            {
                const float probeDist =
                    SgGiVolumeDebugProbeDistance(pc.frameUniforms, dbgVol, IN.worldPos);
                dbgCol = probeDist < 0.3
                    ? lerp(float3(1, 0, 0), float3(1, 1, 0), probeDist / 0.3)
                    : lerp(float3(1, 1, 0), float3(0, 1, 0),
                        (probeDist - 0.3) / 0.7);
            }
            else if (giDbgMode == 6u)
            {
                // Weight REDISTRIBUTION (D = 1/2 sum |q_i - t_i|): how much
                // the visibility filter CHANGES the contributing probe
                // mixture even when the total weight is ~1 (the case the
                // wSum view cannot see). Green = no redistribution, red =
                // strong. This is the deciding A/B for the roof lattice.
                const float D =
                    SgGiVolumeDebugRedistribution(pc.frameUniforms, dbgVol, IN.worldPos);
                dbgCol = D < 0.5
                    ? lerp(float3(0, 1, 0), float3(1, 1, 0), D * 2.0)
                    : lerp(float3(1, 1, 0), float3(1, 0, 0), (D - 0.5) * 2.0);
            }
            else if (giDbgMode == 7u)
            {
                // DILATED COVERAGE (W_dilated): the interpolation-weighted
                // fraction of irradiance from DILATED probes, using the
                // ordinary trilinear weights (no visibility rejection — the
                // A/B to mode 5's raw SG). Blue = 0 (no dilated contribution),
                // red = 1 (fully dilated). Directly answers whether the roof
                // lattice tracks the dilated-probe population.
                const float wDilated =
                    SgGiVolumeDebugDilatedCoverage(pc.frameUniforms, dbgVol, IN.worldPos);
                dbgCol = lerp(float3(0, 0, 1), float3(1, 0, 0), wDilated);
            }
            else
            {
                // Pre-normalization sum from the same eight weighted taps
                // as SgGiVolumeSample. Low values show coverage holes.
                const float wSum =
                    SgGiVolumeDebugWeightSum(pc.frameUniforms, dbgVol, IN.worldPos);
                dbgCol = wSum < 0.5
                    ? lerp(float3(1, 0, 0), float3(1, 1, 0), wSum * 2.0)
                    : lerp(float3(1, 1, 0), float3(0, 1, 0),
                        (wSum - 0.5) * 2.0);
            }
            // dbgCol is a flat 0..1 palette (not HDR): pre-scale by
            // 1/exposure so the tonemap's hdr * exposure reproduces it —
            // the same convention as the source-palette + no-coverage paths.
            OUT.outColor = float4(SanitizeHdr(dbgCol
                / max(frame.exposure, 1e-6f)), 1.0f);
            return OUT;
        }
        float3 pal = (giSource == 1u) ? float3(1.0f, 0.0f, 0.0f)
            : (giSource == 2u) ? float3(0.0f, 1.0f, 0.0f)
            : (giSource == 4u) ? float3(0.0f, 1.0f, 1.0f)
            : (giSource == 5u) ? float3(1.0f, 0.65f, 0.0f)
            : float3(0.0f, 0.25f, 1.0f);
        OUT.outColor = float4(SanitizeHdr(pal
            * (0.18f / max(frame.exposure, 1e-6f))), 1.0f);
        return OUT;
    }


    // SSGI AO export (target1): everything AO is allowed to attenuate,
    // summed PRE-AO, carrying the SAME occlusion depth it sits at in the
    // final color below (occ once from the ambient chain + once from the
    // legacy re-apply — the distributive split of the old
    // (direct + ambient + ambientSpec) * occlusion). The compose pass
    // reconstructs exactly — every factor between here and the HDR store
    // is linear (occ, emissive, the fog lerp, alpha blending, the 2x
    // resolve), so the export survives all of them untouched.
    // (Same far-LOD gate: the GI specular crossovers above still ran on
    // fetched amps — the far program zeroes the composed term instead of
    // restructuring every GI path. The remaining GI-spec ALU is trivial
    // next to the skipped env fetch.)
    if (litSpecular == 0u)
        ambientSpec = float3(0.0f, 0.0f, 0.0f);
    float3 aoTerm = (ambient + ambientSpec) * occlusion * cavity;
    float3 color = direct * occlusion + aoTerm;

    // Emissive additive
    color += emissive;

    // Distance + height fog (configurable, HDR pre-tonemap).
    // viewDepth from camera distance; fog color is HDR (fogColor * intensity).
    float viewDist = length(hot.cameraPos - IN.worldPos);
    float fogF = ComputeFogFactor(viewDist, IN.worldPos.y, frame.env);
    if (fogF > 0.0f)
    {
        float3 fogHdr = frame.env.fogColor.rgb * max(frame.env.fogColor.w, 0.0f);
        color = lerp(color, fogHdr, fogF);
    }

    // ---------------------------------------------------------------
    // LIT HOOK #2 — TM_ModifyLitColor (lit_hooks_api.hlsli): the
    // project's chance to tint the ASSEMBLED, FOGGED lit color before
    // the HDR sanitization/output (the damage-flash home). Artistic
    // color-only: outAoTerm/outEnvSpec/alpha stay untouched, so the
    // AO compose + SSR exports keep their exact reconstruction
    // contracts — effects needing full post-composite consistency
    // belong in a dedicated later post pass (design §6). The
    // non-finite guard is part of the CONTRACT (SanitizeHdr clamps
    // magnitude but a NaN survives it).
    // ---------------------------------------------------------------
    {
        TMLitInput hookIn;
        hookIn.userData = IN.userData;
        hookIn.uv = IN.uv;
        hookIn.worldPos = IN.worldPos;
        hookIn.normalWS = N;
        hookIn.time = hot.time;
        hookIn.materialId = TM_LIT_MATERIAL_ID(IN);
        hookIn.lightmapAtlasUv = IN.lightmapUv;
        hookIn.lightmapLobes = IN.lmChunk;
        TM_ModifyLitColor(color, hookIn);
        if (!(dot(color, color) >= 0.0f))
            color = float3(0.0f, 0.0f, 0.0f);
    }

    // ---------------------------------------------------------------
    // JHFAA violation overlay (TOURMALINE_NORMAL_FIX_DEBUG=1): flat
    // palette replacement like the GI debug views — red = back-facing
    // shading normal, orange = reflection below the geometric horizon
    // (see ShadingNormalViolationColor). MRT targets 1/2 write 0: the
    // palette carries no AO-sensitive lighting and SSR is gated off
    // under debug views anyway. Pre-scaled 1/exposure so the flat
    // readout survives the physical-units HDR + ACES chain (the shared
    // debug-view convention, see the exposure note in UpdateFrameUniforms).
    // ---------------------------------------------------------------
    if ((frame.flags & FRAME_FLAG_NORMAL_FIX_DEBUG) != uint64_t(0))
    {
        OUT.outAoTerm = float4(0.0f, 0.0f, 0.0f, 0.0f);
        OUT.outEnvSpec = float4(0.0f, 0.0f, 0.0f, 0.0f);
        OUT.outColor = float4(SanitizeHdr(normalFixViz
            * (0.18f / max(frame.exposure, 1e-6f))), 1.0f);
        return OUT;
    }

#if defined(DS_DEBUG_VIZ)
    // Deferred-shadow debug visualizers (paper 5.3/5.4): per-tile light
    // counts + per-light culling/list diagnostics, over the lit image
    // (debug builds only; compiled out of release entirely). Like the
    // other debug views the output is pre-scaled by 1/exposure so the
    // flat palette survives the physical-units HDR + ACES chain. The viz
    // params ride the standalone DsVizParams payload (FrameUniforms::
    // dsVizParams BDA) — one extra indirection, debug builds only. The
    // flags bit lets the shader skip the BDA chase when viz is off.
    if (frame.dsEnabled != 0u && (frame.flags & DS_FLAG_VIZ) != uint64_t(0))
    {
        const DsVizParams viz = frame.dsVizParams.Get();
        if (viz.mode != (uint)DS_VIZ_OFF)
        {
            const uint2 vizPix = (uint2)clipPos.xy;
            if (vizPix.x < (uint)frame.viewportSize.x
                && vizPix.y < (uint)frame.viewportSize.y)
            {
                float3 vizColor = DsVisualize(frame, viz, pc.fpLights, nlights, IN.worldPos,
                    vizPix, viz.mode, viz.light);
                vizColor /= max(frame.exposure, 1e-6f);
                if ((viz.flags & 1u) != 0u)
                    color = lerp(color, vizColor, 0.65f); // over the game
                else
                    color = vizColor;                    // flat replacement
            }
        }
    }
#endif

    // Handle alpha blending output
    // For Opaque/Masked we output baseAlpha, for Blend pipeline handles blending.
    // Dithered Blend outputs opaque alpha (the discard above did the work).
    // SanitizeHdr: Cook-Torrace x lux-scale lightColor can exceed the half-
    // float max of the RGBA16F target (65504); unclamped it stores as +inf
    // and NaNs the tonemap (inf/inf) / bloom chain.
    // SSGI AO export: written on every non-debug path (target1's content
    // must be defined for every lit pixel — unwritten MRT attachments are
    // undefined). Alpha carries nothing (target1 has no alpha consumer;
    // the transparent blend on target1 mirrors the RGB factors).
    OUT.outAoTerm = float4(aoTerm, 0.0f);
    // SSR env-specular export (target2, see PSOut): the final ambientSpec x
    // occlusion — the EXACT slice aoTerm holds it at (the same variables at
    // the same point), so the AO compose's paired aoEff scaling keeps this
    // export tracking the base's env-spec slice through the AO apply. Alpha
    // unused (0). Sanitize like the color (the probe content x Fenv can
    // exceed the half max). SPEC_GI_EXPORT_IRRADIANCE swaps the payload for
    // the linear-HDR diffuse irradiance + covered flag instead.
    if (giExportConstantCompile != 0u)
        OUT.outEnvSpec = float4(1.0, 1.0, 1.0, 1.0);
    else if (giExportRawEnvSpecCompile != 0u)
        OUT.outEnvSpec = float4(rawEnvSpec, 1.0); // stage A: raw cubemap response
    else if (giExportEnvSpecCompile != 0u)
        OUT.outEnvSpec = float4(envSpec, 1.0); // stage B: rawEnvSpec x occlusion
    else if (giExportInitSpecCompile != 0u)
        OUT.outEnvSpec = float4(envSpec * envVis, 1.0); // stage C: pre-crossover ambientSpec
    else if (giExportDiagCompile != 0u)
        OUT.outEnvSpec = float4(occlusion, envVis,
                                saturate((shadingRoughness - 0.45f) / 0.25f), 1.0);
    else if (giExportIrradianceCompile != 0u)
        OUT.outEnvSpec = float4(giExportE, giExportCovered);
    else
        OUT.outEnvSpec = float4(
            SanitizeHdr(ambientSpec * occlusion), 0.0f); // stage D: SSR export
#if defined(ALPHA_TO_COVERAGE)
    // Coverage remap (2x MSAA): below-cutoff texels drop to 0 covered
    // samples (matches the discard cutout plane of the 1x depth passes);
    // above-cutoff scales into partial coverage for AA'd silhouettes.
    // Coverage masks BOTH attachments' samples identically, so the
    // resolved aoTerm stays the exact companion of the resolved color.
    // Dither-on-closeup folds its keep factor into the coverage (the A2C
    // variant never discards — OpKill kills the early-Z it exists for).
    OUT.outColor = float4(SanitizeHdr(color),
        saturate((baseAlpha - alphaCutoff) / max(1.0f - alphaCutoff, 1e-4f)) * closeupKeepA2C);
#else
    OUT.outColor = float4(SanitizeHdr(color), (isBlendMat && ditheredTransp) ? 1.0f : baseAlpha);
#endif
    return OUT;
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Validation flag bits (the inspector's error vocabulary; the C++ mirror
// lands with the Phase-3 pixel inspector — the shader owns the canonical
// bit order). ERROR bits mean the input is OUT OF RANGE for the renderer;
// WARNING bits mean suspicious-but-legal values worth an artist's review.
// A green Material Health pixel means "passes the configured checks", NOT
// "physically correct" — the renderer cannot know whether a surface was
// SUPPOSED to be copper or concrete without material classification.
#define PBR_VALID                (0u)
#define PBR_INVALID_BASECOLOR    (1u << 0)  // any channel outside [0,1]
#define PBR_INVALID_METALLIC     (1u << 1)  // raw resolved metallic outside [0,1]
#define PBR_INVALID_ROUGHNESS    (1u << 2)  // raw resolved roughness outside [0,1]
#define PBR_NONFINITE_INPUT      (1u << 3)  // NaN / Inf anywhere in the chain
#define PBR_ALBEDO_WARNING       (1u << 4)  // dielectric luminance < 0.02 / > 0.80
#define PBR_MIXED_METAL_WARNING  (1u << 5)  // metallic in the (0.05, 0.95) transition
#define PBR_ROUGHNESS_CLAMPED    (1u << 6)  // authored roughness below the 0.04 floor

// Artist-facing validation thresholds. Deliberately conservative PROJECT
// DEFAULTS (tunable later via push/uniform when the inspector lands) —
// these are heuristics worth reviewing, not universal physical laws.
#define PBR_ALBEDO_LUMA_MIN  0.02f  // near-black dielectric (charcoal legality edge)
#define PBR_ALBEDO_LUMA_MAX  0.80f  // near-white dielectric (snow legality edge)
#define PBR_METAL_DIELECTRIC 0.05f  // <= this reads as a dielectric
#define PBR_METAL_FULL       0.95f  // >= this reads as a metal
#define PBR_ROUGHNESS_FLOOR  0.04f  // the renderer's own clamp (lit body)

// The one-evaluation-site result shared by every debugger consumer.
struct EvaluatedPbrMaterial
{
    // Effective (renderer-convention) values — what the lit path shades.
    float3 baseColorLinear;      // factor * vertexTint * texture (glTF chain)
    float3 diffuseLinear;        // baseColor * (1 - metallic) — the METALLIC
                                 // workflow's diffuse material input (NOT the
                                 // final BRDF diffuse term: no Fresnel, no 1/PI)
    float3 F0;                   // lerp(0.04, baseColor, metallic)
    float  alpha;                // factor.a * texture.a (pre-cutout, pre-dither)
    float  metallic;             // saturate(raw) — the lit body's effective value
    float  perceptualRoughness;  // clamp(raw, 0.04, 1) — the lit body's value

    // Raw authored values BEFORE the renderer's clamps (the debugger's
    // whole reason to exist: which texture produced a clamped input).
    float  rawMetallic;
    float  rawRoughness;

    // PBR_* validation bits (errors | warnings; PBR_VALID = 0).
    uint   validationFlags;

    // Layered-material state (consumers downstream may want it: layer 0
    // is the draw's own material; w = layer mode 0..4, see MaterialValues).
    bool   layered;
    float4 layerWeights;         // normalized vertex-color RGBA weights
};

// The mesh evaluator, terrain and canopy resolve textures differently.
// Check the resolved values with the same thresholds and metallic workflow.
EvaluatedPbrMaterial ValidatePbrMaterial(EvaluatedPbrMaterial e)
{
    // The lit body's effective clamps (mirrored, not invented).
    e.metallic = saturate(e.rawMetallic);
    e.perceptualRoughness = clamp(e.rawRoughness, PBR_ROUGHNESS_FLOOR, 1.0f);

    // Metallic workflow derivations (lit body conventions).
    e.diffuseLinear = e.baseColorLinear * (1.0f - e.metallic);
    e.F0 = lerp(float3(0.04f, 0.04f, 0.04f), e.baseColorLinear, e.metallic);

    // ---------------------------------------------------------------
    // Validation. Errors: the resolved input is outside what the renderer
    // considers legal (range / finiteness). Warnings: legal but suspicious
    // for a dielectric/metal classification. Non-finite is checked FIRST
    // (NaN comparisons are false — every range test below a NaN must not
    // accidentally pass it through).
    // ---------------------------------------------------------------
    e.validationFlags = PBR_VALID;

    const bool finiteInput =
        all(isfinite(e.baseColorLinear))
        && isfinite(e.rawMetallic) && isfinite(e.rawRoughness)
        && isfinite(e.alpha);
    if (!finiteInput)
        e.validationFlags |= PBR_NONFINITE_INPUT;

    if (any(e.baseColorLinear < 0.0f) || any(e.baseColorLinear > 1.0f))
        e.validationFlags |= PBR_INVALID_BASECOLOR;
    if (!(e.rawMetallic >= 0.0f && e.rawMetallic <= 1.0f))
        e.validationFlags |= PBR_INVALID_METALLIC;
    if (!(e.rawRoughness >= 0.0f && e.rawRoughness <= 1.0f))
        e.validationFlags |= PBR_INVALID_ROUGHNESS;

    const bool dielectric = (e.metallic <= PBR_METAL_DIELECTRIC);
    const bool intermediateMetal =
        (e.metallic > PBR_METAL_DIELECTRIC && e.metallic < PBR_METAL_FULL);
    if (intermediateMetal)
        e.validationFlags |= PBR_MIXED_METAL_WARNING;

    if (dielectric)
    {
        const float luma = dot(e.baseColorLinear,
            float3(0.2126f, 0.7152f, 0.0722f));
        if (luma < PBR_ALBEDO_LUMA_MIN || luma > PBR_ALBEDO_LUMA_MAX)
            e.validationFlags |= PBR_ALBEDO_WARNING;
    }

    // The renderer clamps authored roughness below 0.04 to 0.04 (the lit
    // body's singularity guard): the FINAL image cannot show which
    // textures authored smaller values — this bit is exactly that signal.
    if (e.rawRoughness < PBR_ROUGHNESS_FLOOR)
        e.validationFlags |= PBR_ROUGHNESS_CLAMPED;

    return e;
}

// True when any ERROR bit is set (the Material Health red class).
bool PbrHasError(uint flags)
{
    return (flags & (PBR_INVALID_BASECOLOR | PBR_INVALID_METALLIC
        | PBR_INVALID_ROUGHNESS | PBR_NONFINITE_INPUT)) != 0u;
}

// True when any WARNING bit is set (the Material Health yellow class).
bool PbrHasWarning(uint flags)
{
    return (flags & (PBR_ALBEDO_WARNING | PBR_MIXED_METAL_WARNING
        | PBR_ROUGHNESS_CLAMPED)) != 0u;
}

// Modes match PBR_MODE and the contiguous ViewMode::PbrHealth through
// ViewMode::PbrF0 range. Mark invalid values even outside the heatmap.
float3 PbrReadout(EvaluatedPbrMaterial e, uint mode)
{
    bool invalid = PbrHasError(e.validationFlags);
    if ((e.validationFlags & PBR_NONFINITE_INPUT) != 0u || (mode != 0u && invalid))
        return float3(1.f, 0.f, 1.f);
    if (mode == 0u)
    {
        if (invalid)
            return float3(1.f, 0.f, .15f);
        return PbrHasWarning(e.validationFlags) ? float3(1.f, .72f, 0.f) : float3(.05f, .70f, .14f);
    }
    if (mode == 1u) return e.baseColorLinear;
    if (mode == 2u) return e.diffuseLinear;
    if (mode == 3u) return e.perceptualRoughness.xxx;
    if (mode == 4u)
    {
        // Blue distinguishes a blended metal/dielectric boundary.
        return (e.validationFlags & PBR_MIXED_METAL_WARNING) != 0u
            ? lerp(e.metallic.xxx, float3(.15f, .35f, 1.f), .65f) : e.metallic.xxx;
    }
    return e.F0;
}

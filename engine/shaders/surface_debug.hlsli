// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#ifndef TOUR_SURFACE_DEBUG
#define TOUR_SURFACE_DEBUG

// ViewMode values for surfaces that do not use the scene material table.
// Keep coverage, alpha and deformation in the caller, including swash and dust.
static const uint VIEW_UNLIT = 1u;
static const uint VIEW_MESHLETS = 2u;
static const uint VIEW_CASCADES = 3u;
static const uint VIEW_LODS = 4u;
static const uint VIEW_VERTEX_COLORS = 5u;
static const uint VIEW_UV0 = 6u;
static const uint VIEW_UV1 = 7u;
static const uint VIEW_SSR_MASK = 10u;
static const uint VIEW_NORMALS = 12u;
static const uint VIEW_NORMALS_MAPPED = 18u;
static const uint VIEW_CONTACT_SHADOWS = 20u;
static const uint VIEW_PBR_HEALTH = 21u;
static const uint VIEW_PBR_BASE_COLOR = 22u;
static const uint VIEW_PBR_DIFFUSE = 23u;
static const uint VIEW_PBR_ROUGHNESS = 24u;
static const uint VIEW_PBR_METALLIC = 25u;
static const uint VIEW_PBR_F0 = 26u;
static const uint VIEW_CLAY = 39u;

bool DebugSurfaceColor(uint view, float3 base, float3 geometric, float3 mapped,
                       float exposure, out float3 color)
{
    color = 0.f;
    if (view == VIEW_UNLIT || view == VIEW_PBR_BASE_COLOR || view == VIEW_PBR_DIFFUSE)
        color = base;
    else if (view == VIEW_NORMALS || view == VIEW_NORMALS_MAPPED)
        color = (view == VIEW_NORMALS ? geometric : mapped) * .5f + .5f;
    else
        return false;
    color = SanitizeHdr(color / max(exposure, 1.e-6f));
    return true;
}

float3 CascadeDebugColor(int cascade)
{
    if (cascade == 0) return float3(1.0f, 0.15f, 0.15f);
    if (cascade == 1) return float3(0.15f, 1.0f, 0.15f);
    if (cascade == 2) return float3(0.25f, 0.45f, 1.0f);
    if (cascade == 3) return float3(1.0f, 0.9f, 0.15f);
    return float3(1.0f, 0.15f, 1.0f); // beyond / unshadowed
}

float3 DebugUvGrid(float2 dbgUv, bool lightmap)
{
    // Checker + gradient + grid lines.
    const float2 cell = dbgUv * 16.0f;
    const float2 fl = floor(cell);
    const float checker = (fmod(fl.x + fl.y, 2.0f) < 1.0f) ? 1.0f : 0.0f;
    float3 color = lerp(float3(0.16f, 0.18f, 0.22f),
        float3(0.72f, 0.74f, 0.78f), checker);
    color += float3(saturate(dbgUv.x), saturate(dbgUv.y), 0.12f) * 0.28f;
    const float2 grid = abs(frac(cell) - 0.5f)
        / max(fwidth(cell), float2(1e-4f, 1e-4f));
    const float gridLine = 1.0f - saturate(min(grid.x, grid.y));
    color += gridLine * 0.30f;

    // Derivative glow: triangles whose uv spans a huge atlas distance per
    // pixel (lightmap seam corners interpolating across chart rects) show
    // up as magenta streaks. Channel 0 tilings legitimately vary, so its
    // threshold is looser than the atlas-space channel.
    const float2 duvx = ddx(dbgUv);
    const float2 duvy = ddy(dbgUv);
    const float kStretch = lightmap ? 2.0f : 8.0f;
    const float stretch = saturate((abs(duvx.x) + abs(duvx.y)
        + abs(duvy.x) + abs(duvy.y)) * kStretch);
    color = lerp(color, float3(1.0f, 0.10f, 1.0f), stretch);

    return color;
}

#include "material_validation.hlsli"

// The material ID and COLOR channels of procedural draws need not describe
// their actual pigment. Supply the surface resolved by the owning shader.
bool DebugResolvedMaterial(uint view, float3 base, float roughness, float metallic,
                           float2 uv, float exposure, out float3 color)
{
    color = 0.f;
    if (view >= VIEW_PBR_HEALTH && view <= VIEW_PBR_F0)
    {
        EvaluatedPbrMaterial e = (EvaluatedPbrMaterial)0;
        e.baseColorLinear = base;
        e.rawRoughness = roughness;
        e.rawMetallic = metallic;
        e.alpha = 1.f;
        color = PbrReadout(ValidatePbrMaterial(e), view - VIEW_PBR_HEALTH);
    }
    else if (view == VIEW_UV0)
        color = DebugUvGrid(uv, false);
    else if (view == VIEW_UV1)
        color = .18f; // No lightmap atlas coordinates.
    else if (view == VIEW_SSR_MASK)
        color = roughness >= .94f ? 0.f : metallic >= .5f
            ? float3(0.f, .25f, 1.f) : float3(.20f, .90f, .30f);
    else
        return false;
    color = SanitizeHdr(color / max(exposure, 1.e-6f));
    return true;
}

float3 ContactReadout(float nl, float csm, uint index, float2 screen)
{
    if (index == 0xffffffffu)
        return float3(1.f, 0.f, 1.f);
    if (nl <= 0.f)
        return float3(.05f, .05f, .35f);
    float contact = textures[NonUniformResourceIndex(index)].SampleLevel(samplers[0], screen, 0).r;
    return float3(saturate(contact), saturate(csm), 0.f);
}
#endif

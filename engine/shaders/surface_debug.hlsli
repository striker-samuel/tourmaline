// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#ifndef TOUR_SURFACE_DEBUG
#define TOUR_SURFACE_DEBUG

// ViewMode values for surfaces that do not use the scene material table.
// Keep coverage, alpha and deformation in the caller, including swash and dust.
static const uint VIEW_UNLIT = 1u;
static const uint VIEW_MESHLETS = 2u;
static const uint VIEW_VERTEX_COLORS = 5u;
static const uint VIEW_NORMALS = 12u;
static const uint VIEW_NORMALS_MAPPED = 18u;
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
#endif

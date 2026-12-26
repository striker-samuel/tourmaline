// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// VSOut comes from terrain_grid.hlsli (the terrain VS's own header, so the
// interpolated interface matches terrain.vert / terrainfar.vert exactly).
#include "terrain_grid.hlsli"

// Solid-color terrain debug (TOURMALINE_TERRAIN_SOLID=1): a uniform neutral
// gray with no shading, textures or coverage clipping. The vertex stage
// (terrain.vert / terrainfar.vert) still runs the FULL relief displacement,
// so the geometry and silhouette match the lit terrain exactly; only the
// fragment stage is swapped. This turns culling holes into clean sky-colored
// gaps in an otherwise uniform surface (the definitive "is the geometry
// actually missing?" test). Writes the same three MRT targets as
// terrain.frag (color / aoTerm / envSpec) so it rides the Main pass unchanged.
//
// NO fog: like the flat debug FS family, this is a readout - it must not be
// Beer-Lamberted (see DebugVisualizationActive's fog kill).

float4 mainPS(VSOut IN, out float4 aoTerm : SV_Target1, out float4 envSpec : SV_Target2) : SV_Target0
{
    // Pre-scale by 1/exposure like the flat debug FS family, so the neutral
    // gray survives the hdr * exposure -> ACES path as a visible mid-gray
    // (the terrain FS emits physical-HDR sun, which would crush a raw 0..1
    // gray to black).
    FrameUniforms frame = pcT.frameUniforms.Get();
    const float3 gray = float3(0.58f, 0.58f, 0.58f) / max(frame.exposure, 1e-6f);
    aoTerm = float4(0.0f, 0.0f, 0.0f, 1.0f);
    envSpec = float4(0.0f, 0.0f, 0.0f, 1.0f);
    return float4(SanitizeHdr(gray), 1.0f);
}

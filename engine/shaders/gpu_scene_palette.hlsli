// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// LOD palette (mirrors world_renderer.cpp kLodPalette): green LOD0 -> yellow
// LOD1 -> orange LOD2 -> red LOD3 -> magenta LOD4+. Authored display colors.
float3 LodPaletteColor(uint lod) {
    if (lod == 0u) return float3(0.20f, 0.90f, 0.30f);
    if (lod == 1u) return float3(0.95f, 0.85f, 0.20f);
    if (lod == 2u) return float3(1.00f, 0.55f, 0.15f);
    if (lod == 3u) return float3(1.00f, 0.20f, 0.20f);
    return float3(1.00f, 0.20f, 1.00f);
}

// PSO-bin color (debugMode 4): one hue per raster pipeline class, so
// masked alpha-tested surfaces (plants/vegetation, bit 1) are instantly
// distinguishable from opaque single-sided architecture (bit 0/1 clear).
// rasterClass mirrors World::PsoClassFor's low 3 bits: bit0 double-sided,
// bit1 masked, bit2 ProjectLit.
float3 PsoBinColor(uint cls) {
    const float3 palette[8] = {
        float3(0.55f, 0.55f, 0.55f), // 0: opaque single-sided (architecture)
        float3(0.00f, 0.80f, 0.80f), // 1: double-sided
        float3(0.90f, 0.15f, 0.10f), // 2: masked (plants/vegetation)
        float3(1.00f, 0.70f, 0.00f), // 3: double-sided + masked
        float3(0.25f, 0.35f, 0.95f), // 4: ProjectLit opaque
        float3(0.85f, 0.20f, 0.90f), // 5: ProjectLit double-sided
        float3(0.20f, 0.80f, 0.20f), // 6: ProjectLit masked
        float3(1.00f, 0.40f, 0.40f), // 7: ProjectLit double-sided + masked
    };
    return palette[cls & 7u];
}

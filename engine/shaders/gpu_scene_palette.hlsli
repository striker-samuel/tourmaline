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

// GPU-Scene-native debug color (debugMode 1 = meshlet hash hue, mirroring
// GfxRenderer::DebugClusterColor mode 0): stable golden-ratio hash of the
// GLOBAL cluster id -> HSV hue -> RGB. Authored in display space, so the
// caller pre-scales by the debug-view gain (1/kDebugViewExposure) to survive
// the HDR + ACES chain exactly like the direct meshdebug path.
float3 MeshletDebugColor(uint clusterId) {
    uint h = clusterId * 2654435761u;
    h ^= h >> 15u;
    h *= 2246822519u;
    h ^= h >> 13u;
    const float hue = float(h % 1024u) / 1024.0f;
    const float s = 0.85f;
    const float v = 0.95f;
    const float c = v * s;
    const float hh = hue * 6.0f;
    const float x = c * (1.0f - abs(fmod(hh, 2.0f) - 1.0f));
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (hh < 1.0f) { r = c; g = x; }
    else if (hh < 2.0f) { r = x; g = c; }
    else if (hh < 3.0f) { g = c; b = x; }
    else if (hh < 4.0f) { g = x; b = c; }
    else if (hh < 5.0f) { r = x; b = c; }
    else { r = c; b = x; }
    const float m = v - c;
    return float3(r + m, g + m, b + m);
}

// Cone heat (mirrors GfxRenderer::DebugClusterColor mode 1): cutoff ~1
// (degenerate/wide, never culls) -> red; tight useful cones -> green/cyan.
// Reuses the cluster's baked cone metadata (c.c.w = coneCutoff), no extra
// GPU buffer.
float3 ConeHeatColor(float cutoff) {
    const float t = clamp((cutoff + 1.0f) * 0.5f, 0.0f, 1.0f);
    return float3(t, 1.0f - abs(t - 0.5f), 1.0f - t);
}

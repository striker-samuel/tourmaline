// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Main and mirrored views read the same interpolated mask at every LOD.
// In the ecotope layout G is reserved for placement and A for coverage.
float3 TerrainGroundAlbedo(float3 paint, float up, uint ecotopes, float elevation)
{
    float3 soil;
    if (ecotopes != 0u)
    {
        float3 meadow = float3(0.195, 0.305, 0.094);
        float3 heath = float3(0.52, 0.306, 0.112);
        float3 wetland = float3(0.065, 0.157, 0.079);
        soil = heath * paint.r + wetland * paint.b
             + meadow * saturate(1.0 - paint.r - paint.b);
        // Cinder Sound. Steep coastal faces expose the same basalt as the
        // high ridges. Oxidised scree settles on gentler slopes.
        if (ecotopes == 2u)
        {
            float cliff = 1.0 - smoothstep(0.55, 0.96, up);
            float bare = max(cliff, smoothstep(240.0, 1440.0, elevation));
            float3 rock = lerp(float3(0.043, 0.037, 0.045), float3(0.18, 0.069, 0.032),
                               smoothstep(0.55, 0.975, up));
            return lerp(soil * 0.58, rock, bare);
        }
    }
    else
        soil = lerp(float3(0.16, 0.20, 0.11), float3(0.55, 0.56, 0.50), paint.r);
    return lerp(soil, float3(0.36, 0.33, 0.30), saturate((1.0 - up) * 3.2));
}

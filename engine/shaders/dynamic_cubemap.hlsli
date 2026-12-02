// SPDX-License-Identifier: MIT
#ifndef TOUR_DYNAMIC_CUBEMAP_HLSLI
#define TOUR_DYNAMIC_CUBEMAP_HLSLI

// KTX/Vulkan face convention, matching FaceUvToDirection in cubemap.h.
float3 DynamicCubeDirection(uint face, float2 uv) {
    float2 p = 2.0f * uv - 1.0f;
    if (face == 0u) return float3(1, -p.y, -p.x);
    if (face == 1u) return float3(-1, -p.y, p.x);
    if (face == 2u) return float3(p.x, 1, p.y);
    if (face == 3u) return float3(p.x, -1, -p.y);
    if (face == 4u) return float3(p.x, -p.y, 1);
    return float3(-p.x, -p.y, -1);
}

// Capture material hook: the previous *local* probe irradiance is E,
// not radiance. Do not feed the camera premix or postprocessed HDR here.
float3 DynamicCubeFeedback(float3 direct, float3 emissive, float3 previousE,
                           float3 albedo, float metallic, float damping) {
    return direct + emissive + saturate(albedo) * (1.0f - saturate(metallic)) *
           max(previousE, 0.0f) * (0.31830988618f * saturate(damping));
}

struct DynamicCubePush {
    uint source;
    uint history;
    uint destination;
    uint samplerIndex;
    uint size;
    uint firstFace;
    uint faceCount;
    uint historyValid;
    float historyWeight;
    float roughness;
    uint samples;
    uint diffuse;
};

#endif

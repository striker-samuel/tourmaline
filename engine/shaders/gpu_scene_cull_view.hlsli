// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#ifndef GPU_SCENE_CULL_VIEW_HLSLI
#define GPU_SCENE_CULL_VIEW_HLSLI

// Shared with HierarchyCullGpuView. All planes use coordinates relative
// to the same render origin. A zero receiver count keeps frustum-only culling.
struct GpuSceneCullView {
    DoubleFloat3 origin;
    float4 inwardPlanes[6];
    float4 receiverPlanes[12];
    uint4 receiverInfo; // plane count, padding
};

bool GpuSceneSphereVisible(GpuSceneInstance instance, GpuSceneCullView view) {
    const float3 translation =
        DoubleFloatRelative(instance.worldPosition, view.origin);
    const float3 bx = instance.basisX.xyz;
    const float3 by = instance.basisY.xyz;
    const float3 bz = instance.basisZ.xyz;
    const float3 local = instance.localSphere.xyz;
    const float3 center = translation + bx * local.x + by * local.y + bz * local.z;
    const float basisSquared = dot(bx, bx) + dot(by, by) + dot(bz, bz);
    const float radius = sqrt(max(basisSquared, 0.0f)) * instance.localSphere.w;
    if (!all(isfinite(center)) || !isfinite(radius) || radius < 0.0f)
        return true;
    [unroll]
    for (uint plane = 0; plane < 6u; ++plane) {
        const float4 p = view.inwardPlanes[plane];
        const float d = dot(p.xyz, center) + p.w;
        if (!isfinite(d) || !all(isfinite(p)))
            return true;
        const float slack = 0.02f + 2e-6f * (abs(d) + radius + 1.0f);
        if (d < -(radius + slack))
            return false;
    }
    // Additional PCF shadow planes are in the same camera-relative frame.
    // The local sphere's exact affine support along n is r * |transpose(B) n|.
    // This also bounds mirrored and sheared meshes without inflating by sqrt(3).
    for (uint j = 0u; j < view.receiverInfo.x; ++j) {
        const float4 p = view.receiverPlanes[j];
        const float d = dot(p.xyz, center) + p.w;
        const float3 axis = float3(dot(bx, p.xyz), dot(by, p.xyz), dot(bz, p.xyz));
        const float reach = instance.localSphere.w * length(axis);
        const float slack = 0.02f + 2e-6f * (abs(d) + reach + 1.0f);
        if (isfinite(d) && isfinite(reach) && d < -(reach + slack))
            return false;
    }
    return true;
}

#endif

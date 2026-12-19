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

// Support of a transformed local sphere along a plane normal. This also
// covers nonuniform scale, reflection and shear without assuming orthogonal axes.
float GpuScenePlaneReach(float3 bx, float3 by, float3 bz, float3 n, float localRadius) {
    const float3 axis = float3(dot(bx, n), dot(by, n), dot(bz, n));
    return localRadius * length(axis);
}

bool GpuSceneSphereVisible(GpuSceneInstance instance, GpuSceneCullView view) {
    const float3 translation =
        DoubleFloatRelative(instance.worldPosition, view.origin);
    const float3 bx = instance.basisX.xyz;
    const float3 by = instance.basisY.xyz;
    const float3 bz = instance.basisZ.xyz;
    const float3 local = instance.localSphere.xyz;
    const float3 center = translation + bx * local.x + by * local.y + bz * local.z;
    const float localRadius = instance.localSphere.w;
    if (!all(isfinite(center)) || !isfinite(localRadius) || localRadius < 0.0f)
        return true;
    [unroll]
    for (uint plane = 0; plane < 6u; ++plane) {
        const float4 p = view.inwardPlanes[plane];
        const float d = dot(p.xyz, center) + p.w;
        if (!isfinite(d) || !all(isfinite(p)))
            return true;
        // A center inside this half-space cannot be rejected by this plane.
        if (d < 0.0f) {
            const float reach = GpuScenePlaneReach(bx, by, bz, p.xyz, localRadius);
            if (!isfinite(reach))
                return true;
            const float slack = 0.02f + 2e-6f * (abs(d) + reach + 1.0f);
            if (d < -(reach + slack))
                return false;
        }
    }
    // Additional PCF shadow planes are in the same camera-relative frame.
    for (uint j = 0u; j < view.receiverInfo.x; ++j) {
        const float4 p = view.receiverPlanes[j];
        const float d = dot(p.xyz, center) + p.w;
        const float reach = GpuScenePlaneReach(bx, by, bz, p.xyz, localRadius);
        const float slack = 0.02f + 2e-6f * (abs(d) + reach + 1.0f);
        if (isfinite(d) && isfinite(reach) && d < -(reach + slack))
            return false;
    }
    return true;
}

#endif

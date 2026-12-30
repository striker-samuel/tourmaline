// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Both projections test the full conservative footprint against reversed-Z MIN.
bool PlacementOccluded(GPU_PTR_READ(RenderViewBuffer) views, uint view, float3 eye,
                       uint info, GPU_PTR_READ(HzbBuffer) hzb,
                       PlacementProtoRow row, PlacementRenderInstance inst)
{
    GfxHzbCtx ctx;
    ctx.viewProj = views.Get().views[view].m_viewProjectionMatrix;
    ctx.eye = eye;
    ctx.width = info & 0x3fffu;
    ctx.height = (info >> 14u) & 0x3fffu;
    ctx.mips = info >> 28u;
    ctx.hzb = hzb;
    // The placement VS applies uniform scale before rotating about the pivot.
    float3 center = inst.position +
        mul(PlacementQuatMatrix(inst.rotation), row.bounds.xyz * inst.scale.x);
    float4 sphere = float4(center, row.bounds.w * abs(inst.scale.x));
#ifdef PLACEMENT_BATCH
    // Keep x/w, y/w and especially oblique z/w correlated. For any
    // point c + d of the sphere, the displacement from NDC(c) on axis i
    // equals dot(row_i - NDC(c)_i * row_w, d) / w(c+d).
    float4 a = mul(ctx.viewProj, float4(center, 1));
    float3 w = float3(ctx.viewProj._41, ctx.viewProj._42, ctx.viewProj._43);
    float minW = a.w - sphere.w * length(w);
    if (!(minW > 1.e-6f))
        return false;
    float3 ndc = a.xyz / a.w;
    float3 x = float3(ctx.viewProj._11, ctx.viewProj._12, ctx.viewProj._13);
    float3 y = float3(ctx.viewProj._21, ctx.viewProj._22, ctx.viewProj._23);
    float3 z = float3(ctx.viewProj._31, ctx.viewProj._32, ctx.viewProj._33);
    float3 reach = float3(length(x - ndc.x*w), length(y - ndc.y*w), length(z - ndc.z*w))
                 * (sphere.w / minW);
    float nearest = ndc.z + reach.z;
    if (!(nearest > 0 && nearest < 1.f) || !all(isfinite(ndc.xy + reach.xy)))
        return false;
    float2 size = float2(ctx.width,ctx.height);
    float2 pixel = (ndc.xy * .5f + .5f) * size;
    float2 pad = reach.xy * .5f * size + .25f;
    // The mirror is single sampled. Test only texels whose pixel centers
    // are in the guarded rectangle, with no jitter from another frame.
    bool mirror = (views.Get().views[view].m_renderViewFlags & RENDERVIEW_FLAG_MAIN_VIEW) == 0;
    float2 lo = pixel - pad, hi = pixel + pad;
    if (mirror) {
        lo = ceil(lo - .5f) + .25f;
        hi = floor(hi - .5f) + .75f;
        if (any(lo > hi))
            return true;
    }
    BoundProjection p;
    p.testable = p.onTarget = true;
    p.rect = float4(max(0.f,lo), min(size,hi));
    p.dNear = nearest;
    return BoundHzbOccluded(p, ctx, .25f);
#else
    const float4x4 identity = float4x4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1);
    BoundProjection p = ProjectBound(sphere, identity, ctx);
    return p.testable && p.onTarget && BoundHzbOccluded(p, ctx);
#endif
}

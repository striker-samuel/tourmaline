// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Both camera kernels must use the same conservative projection and MIN test.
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
    const float4x4 identity = float4x4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1);
    BoundProjection p = ProjectBound(sphere, identity, ctx);
    return p.testable && p.onTarget && BoundHzbOccluded(p, ctx);
}

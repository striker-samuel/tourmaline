// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Grass and octahedral captures are filtered per cell by the cooker.
// The ordinary mip tail below the last corrected cell loses coverage.
// Keep the triangle's derivatives through cell selection and UV clamping.
// A trilinear lookup can touch the next coarser mip, whose half texel
// covers up to one footprint. Keep its radius within the cell.
void BoundFoliageAtlas(float2 grid, float cellSize, float maxSpan,
                      inout float2 uv, inout float4 gradients)
{
    float4 cellGrad = gradients * grid.xyxy;
    float span2 = max(dot(cellGrad.xy, cellGrad.xy), dot(cellGrad.zw, cellGrad.zw));
    float invSpan = rsqrt(max(span2, 1.e-16f));
    gradients *= min(1.f, maxSpan * invSpan);
    float guard = clamp(span2 * invSpan, .5f / cellSize, .5f * maxSpan);
    float2 at = uv * grid;
    uv = (floor(at) + clamp(frac(at), guard, 1.f-guard)) / grid;
}

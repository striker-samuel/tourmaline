// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// See RiverSegmentGpu. The last component of the first section is
// speed. The second holds foam and two section weights as raw bits.
struct RiverSection { float4 centerDistance; float4 acrossGradeParam; };
struct RiverSegment { RiverSection a; RiverSection b; };
struct RiverSegments { RiverSegment items[65536]; };

float RiverInletWeight(RiverSegment segment, float t)
{
    uint bits = asuint(segment.b.acrossGradeParam.w);
    return (bits >> 31u) ? lerp(float(bits & 63u), float((bits >> 6u) & 63u), t) * (1.f / 63.f) : 0.f;
}

// Shared with GPU emitters. st is [left..right, upstream..downstream].
float3 RiverSurface(RiverSegment segment, float2 st, out float4 flow, out float4 river)
{
    // Use the original triangle diagonal. Bilinear interpolation of
    // four non-coplanar corners would move the flood line on bends.
    float2 a = segment.a.acrossGradeParam.xy;
    float2 b = segment.b.acrossGradeParam.xy;
    float2 weights = st.x + st.y <= 1.f ? float2(2.f*st.x + st.y - 1.f, -st.y)
                                          : float2(1.f-st.y, 2.f*st.x + st.y - 2.f);
    float4 center = segment.a.centerDistance*(1.f-st.y) + segment.b.centerDistance*st.y;
    float2 xz = center.xz + (weights.x*a + weights.y*b);
    float2 width = float2(length(a), length(b));
    float2 direction = lerp(a/width.x, b/width.y, st.y);
    float grade = lerp(segment.a.acrossGradeParam.z, segment.b.acrossGradeParam.z, st.y);
    flow = float4(direction.y, -direction.x, grade, lerp(width.x,width.y,st.y));
    uint bits = asuint(segment.b.acrossGradeParam.w);
    float foam = asfloat((bits >> 31u) ? (bits & 0x7ffff000u) : bits);
    river = float4(dot(weights,width), center.w, segment.a.acrossGradeParam.w, foam);
    return float3(xz.x, center.y, xz.y);
}

float RiverStrength(float grade, float d)
{
    return smoothstep(.08f,.27f,grade) * (1.f-smoothstep(78.f,160.f,d));
}

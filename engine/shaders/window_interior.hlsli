// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One UV tile spans the front of a unit cube. Capture axes are right,
// up and into the room. Map the exit point (relative to the capture
// center) through the inverse of FaceUvToDirection in cubemap.h.
float3 WindowFaceUV(float3 p)
{
    float3 a = abs(p);
    float2 st;
    uint face;
    if (a.x >= max(a.y, a.z))
    {
        face = p.x > 0 ? 0u : 1u;
        st = float2(p.x > 0 ? -p.z : p.z, -p.y) / a.x;
    }
    else if (a.y >= a.z)
    {
        face = p.y > 0 ? 2u : 3u;
        st = float2(p.x, p.y > 0 ? p.z : -p.z) / a.y;
    }
    else
    {
        face = p.z > 0 ? 4u : 5u;
        st = float2(p.z > 0 ? p.x : -p.x, -p.y) / a.z;
    }
    return float3(saturate(st * 0.5f + 0.5f), float(face));
}

float3 SampleWindowInterior(Texture2D atlas, float2 uv, float3 toEye,
                            float3 n, float4 tangent, float sunY, float footprint)
{
    uint w, h, levels;
    atlas.GetDimensions(0, w, h, levels);
    uint size = w / 6u;
    if (size < 4u || (size & (size - 1u)) != 0u || size * 6u != w ||
        h % (2u * max(size, 1u)) != 0u)
        return 0.0f;

    float3 t = tangent.xyz - n * dot(tangent.xyz, n);
    float len2 = dot(t, t);
    if (!(len2 > 1e-8f && dot(toEye, n) > 0.0f))
        return 0.0f;
    t *= rsqrt(len2);
    float3 b = cross(n, t) * (tangent.w < 0 ? -1.0f : 1.0f);
    float3 ray = float3(-dot(toEye, t), dot(toEye, b), dot(toEye, n));
    ray /= max(length(ray), 1e-8f);
    float3 origin = float3(frac(uv) * float2(2, -2) + float2(-1, 1), -1);
    // Parallel axes never win, even for an origin on a tile edge.
    float3 distance = (1.0f - sign(ray) * origin) / max(abs(ray), 1e-7f);
    float exitT = min(distance.x, min(distance.y, distance.z));
    float3 faceUV = WindowFaceUV(origin + ray * exitT);

    // Hash only the integer cell. Both endpoints share the same room.
    uint2 cell = asuint(int2(floor(uv)));
    uint hash = cell.x * 0x9e3779b9u + cell.y * 0x85ebca6bu;
    hash = (hash ^ (hash >> 16)) * 0x7feb352du;
    uint variant = (hash ^ (hash >> 15)) % (h / (2u * size));
    // Stop before adjacent faces mix. Power-of-two face size keeps
    // texel boundaries aligned at every sampled mip.
    float lod = clamp(round(log2(max(1.0f, footprint * size))), 0.0f,
                      min(float(levels - 1u), log2(float(size)) - 1.0f));
    float inset = 0.5f * exp2(lod) / size;
    float2 scale = float(size) / float2(w, h);
    float2 coord = (float2(faceUV.z, 2u * variant) +
                    clamp(faceUV.xy, inset, 1.0f - inset)) * scale;
    // Solar elevation in sine space, independent of reflection/GI residency.
    float night = 1.0f - smoothstep(-0.10452846f, 0.13917310f, sunY);
    float2 next = coord + float2(0, scale.y);
    float3 color = atlas.SampleLevel(samplers[0], night >= 1 ? next : coord, lod).rgb;
    if (night > 0 && night < 1)
        color = lerp(color, atlas.SampleLevel(samplers[0], next, lod).rgb, night);
    // Schlick transmission through clear glass. StandardLit keeps exterior specular.
    float grazing = 1.0f - saturate(ray.z);
    return color * (0.96f * (1.0f - pow(grazing, 5.0f)));
}

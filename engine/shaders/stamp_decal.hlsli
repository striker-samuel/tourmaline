// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Forward+ pressure projectors reuse the 128-byte decal row. The two
// texture slots carry an immutable packed R8 buffer address for this type.
#define FP_DECAL_PRESSURE 8
#define FP_DECAL_PARALLAX 16

struct StampSampler {
    uint64_t address;
    uint first;
    uint2 size;
};
float PressureByte(StampSampler mask, uint index) {
    uint word = vk::RawBufferLoad<uint>(mask.address + uint64_t(index & ~3u));
    return float((word >> ((index & 3u) * 8u)) & 255u) * (1.f/255.f);
}
float SampleStamp(StampSampler mask, float2 uv) {
    if (any(uv < 0.f) || any(uv > 1.f)) return 0.f;
    uint2 end = mask.size - 1u;
    float2 xy = uv * float2(end);
    uint2 a = uint2(xy), b = min(a + 1u, end);
    float2 t = frac(xy);
    uint top = mask.first + a.y * mask.size.x, bottom = mask.first + b.y * mask.size.x;
    return lerp(lerp(PressureByte(mask,top+a.x), PressureByte(mask,top+b.x), t.x),
                lerp(PressureByte(mask,bottom+a.x), PressureByte(mask,bottom+b.x), t.x), t.y);
}

// March from the receiver plane into the relief. Stop at the first
// intersection and interpolate the last two samples for a stable edge.
float StampIntersection(StampSampler mask, inout float2 uv, float2 ray, float initial) {
    float2 start = uv;
    float before = initial;
    uint steps = uint(clamp(ceil(length(ray * float2(mask.size))), 5.f, 18.f));
    float inv = rcp(float(steps));
    [loop] for (uint i = 1; i <= steps; ++i) {
        float depth = float(i) * inv;
        float after = SampleStamp(mask, start + ray*depth) - depth;
        if (after <= 0.f) {
            depth -= inv * saturate(-after / max(1.e-6f,before-after));
            uv = saturate(start + ray*depth);
            return depth;
        }
        before = after;
    }
    uv = saturate(start + ray);
    return 1.f;
}
void ApplyStampDecal(ForwardPlusDecal d, float2 uv, float3 view, float coverage,
                     inout float3 baseColor, inout float3 N, inout float roughness) {
    StampSampler mask;
    mask.address = uint64_t(asuint(d.material.x)) | (uint64_t(asuint(d.material.y)) << 32u);
    mask.first = uint(d.emissive.x);
    mask.size = uint2(asuint(d.material.w) & 65535u,asuint(d.material.w) >> 16u);
    float press = SampleStamp(mask,uv);
    if (press <= 0.f) return;
    float3 U = d.xform0.xyz * .5f, V = d.xform1.xyz * .5f;
    float depth = d.emissive.y;
    if (d.material.z & FP_DECAL_PARALLAX) {
        float cosView = dot(-normalize(d.xform2.xyz),view);
        // Fade parallax at grazing angles where the box cannot represent
        // the silhouette. Retain the normal and roughness response.
        float2 ray = -depth * float2(dot(view,U),dot(view,V))
                     * (smoothstep(.06f,.25f,cosView) / max(.15f,cosView));
        if (dot(ray,ray) > 1.e-8f)
            press = StampIntersection(mask,uv,ray,press);
    }
    float2 du = rcp(max(float2(mask.size)-1.f,1.f));
    float2 gradient = float2(
        SampleStamp(mask,uv+float2(du.x,0)) - SampleStamp(mask,uv-float2(du.x,0)),
        SampleStamp(mask,uv+float2(0,du.y)) - SampleStamp(mask,uv-float2(0,du.y))) * (.5f/du);
    float3 slope = (gradient.x*U + gradient.y*V) * (depth*d.params.x);
    float alpha = coverage * saturate(d.color.a);
    N = normalize(N + (slope - N*dot(slope,N)) * (alpha*saturate(press*8.f)));
    baseColor *= lerp(1.f.xxx, d.color.rgb, alpha*press);
    roughness = lerp(roughness,d.params.y,alpha*press);
}

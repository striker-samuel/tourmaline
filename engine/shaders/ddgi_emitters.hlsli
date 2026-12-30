// SPDX-License-Identifier: MIT
#pragma once

// Mirror tour::gi::DdgiEmitterSet. Trace an actual segment from a diffuse
// surface hit. A screen tile cannot tell us what illuminates an unseen wall.
float3 DdgiLocalIrradiance(uint64_t table, float3 hit, float3 start, float3 normal)
{
    float3 lo = vk::RawBufferLoad<float3>(table);
    float3 hi = vk::RawBufferLoad<float3>(table + 16u);
    if (!vk::RawBufferLoad<uint>(table + 28u) && (any(hit < lo) || any(hit > hi)))
        return 0.f;

    const uint count = min(vk::RawBufferLoad<uint>(table + 12u), 64u);
    float3 E = 0.f;
    [loop] for (uint i = 0; i < count; ++i) {
        uint64_t base = table + 32u + 48u * i;
        float4 lamp = vk::RawBufferLoad<float4>(base);
        float3 delta = lamp.xyz - hit;
        float d2 = dot(delta, delta);
        if (d2 < 1.e-6f || (lamp.w > 0.f && d2 >= lamp.w * lamp.w))
            continue;
        float3 l = delta * rsqrt(d2);
        float ndl = dot(normal, l);
        if (ndl <= 0.f)
            continue;
        float4 energy = vk::RawBufferLoad<float4>(base + 16u);
        if (energy.w > -1.f) {
            float4 axis = vk::RawBufferLoad<float4>(base + 32u);
            float cosAngle = dot(-l, axis.xyz);
            if (cosAngle < energy.w)
                continue;
            if (axis.w > energy.w)
                ndl *= smoothstep(energy.w, axis.w, cosAngle);
        }

        // Match SamplePunctualLight's inverse-square and finite-range
        // window. The stationary component excludes animated functions
        // and projected cookies. Guard the last few mm at the fixture.
        float x2 = lamp.w > 0.f ? d2 / (lamp.w * lamp.w) : 0.f;
        float taper = saturate(1.f - x2 * x2);
        float3 segment = lamp.xyz - start;
        float distance = length(segment);
        if (distance <= .005f)
            continue;
        RayDesc shadow;
        shadow.Origin = start;
        shadow.TMin = 0.f;
        shadow.Direction = segment / distance;
        shadow.TMax = distance - .004f;
        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
        q.TraceRayInline(rayScene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, 0xff, shadow);
        while (q.Proceed()) {}
        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
            E += energy.xyz * (ndl * taper * taper / max(4.f * DDGI_PI * d2, 1.e-2f));
    }
    return E;
}

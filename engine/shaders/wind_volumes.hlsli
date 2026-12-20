// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// WindVolumes.h. Only sample at surviving grass tips and on opted-in sprites.
float3 LocalWindLayer(uint64_t address, float3 p)
{
    float4 grid = vk::RawBufferLoad<float4>(address);
    float2 cell = (p.xz - grid.xy) * grid.zw;
    [branch] if (any(cell < 0.f) || any(cell >= 32.f))
        return 0.f;
    uint mask = vk::RawBufferLoad<uint>(address + 32u + 4u * uint(cell.x))
              & vk::RawBufferLoad<uint>(address + 160u + 4u * uint(cell.y));
    float3 flow = 0.f;
    [loop] while (mask != 0u)
    {
        uint64_t row = address + 288u + firstbitlow(mask) * 48u;
        mask &= mask - 1u;
        float4 head = vk::RawBufferLoad<float4>(row);
        float4 tail = vk::RawBufferLoad<float4>(row + 16u);
        float3 delta = p - head.xyz;
        float t = saturate(dot(delta, tail.xyz) * tail.w);
        delta -= tail.xyz * t;
        float falloff = saturate(1.f - dot(delta,delta) / (head.w * head.w));
        float4 air = vk::RawBufferLoad<float4>(row + 32u);
        // Roll the displaced air out to either side and up in the slipstream.
        air.xyz += (float3(delta.x,0.f,delta.z) / head.w * 2.f + float3(0,1,0)) * air.w;
        flow += air.xyz * (falloff * falloff * (1.f - t*t));
    }
    // Smooth saturation where several wakes overlap.
    return flow * rsqrt(1.f + dot(flow,flow) / 256.f);
}

float3 LocalWind(uint64_t address, float3 p, bool grass)
{
    float4 response = vk::RawBufferLoad<float4>(address + 16u);
    uint count = min(uint(response.z), 4u);
    float3 flow = LocalWindLayer(address,p) * (grass ? response.x : 1.f);
    [branch] if (count > 1u)
    {
        [loop] for (uint i = 1u; i < count; ++i)
        {
            uint64_t layer = address + i * 1824u;
            float bend = grass ? vk::RawBufferLoad<float>(layer + 16u) : 1.f;
            flow += LocalWindLayer(layer,p) * bend;
        }
        if (!grass)
            flow *= rsqrt(max(1.f, dot(flow,flow) / 256.f));
    }
    return flow;
}

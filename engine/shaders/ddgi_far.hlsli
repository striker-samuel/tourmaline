// SPDX-License-Identifier: MIT
// Compact directional copy of the validated world pages. Use only where
// the full-resolution streaming window cannot supply a valid probe.
// Mirror Engine/GI/ddgi_far_field.h. Page starts are word offsets.
float3 DdgiFarLight(uint rgb)
{
    return float3((rgb >> uint3(0, 9, 18)) & 511u) * exp2(float(rgb >> 27u) - 20.f);
}

float3 DdgiFarAxis(uint64_t base, uint axis, uint2 keys, float weight)
{
    uint64_t address = base + 40u + 4u * axis;
    float3 a = DdgiFarLight(vk::RawBufferLoad<uint>(address + 24u * keys.x));
    float3 b = DdgiFarLight(vk::RawBufferLoad<uint>(address + 24u * keys.y));
    return lerp(a, b, weight);
}

DdgiSampleResult DdgiFarField(DdgiParams p, float3 world, float3 geomN, float3 N)
{
    DdgiSampleResult miss = (DdgiSampleResult)0;
    [branch] if (!p.farMask)
        return miss;
    float pitch = p.farSpacing;
    float span = pitch * 7.f;
    int3 tile = int3(floor(world / span));
    uint hash = uint(tile.x) * 73856093u ^ uint(tile.y) * 19349663u ^ uint(tile.z) * 83492791u;
    uint word = 0u;
    [loop] for (uint j = 0; j <= p.farMask; ++j) {
        uint4 row = vk::RawBufferLoad<uint4>(p.farField + 16u * ((hash+j) & p.farMask));
        if (row.w == 0u)
            return miss;
        if (all(asint(row.xyz) == tile)) {
            word = row.w;
            break;
        }
    }
    if (!word)
        return miss;
    uint64_t page = p.farField + 4u * word;
    uint2 keys = uint2(p.bakedKeys & 255u, (p.bakedKeys >> 8u) & 255u);
    float3 receiver = world + geomN * (DDGI_NORMAL_BIAS * pitch);
    float3 origin = float3(tile) * span;
    float3 grid = clamp((receiver-origin) / pitch, 0.f, 7.f);
    uint3 cell = min(uint3(grid), 6u);
    float3 fraction = grid - float3(cell);
    uint3 axes = uint3(0u,2u,4u) + uint3(N >= 0.f);
    float3 light = 0.f;
    float weights = 0.f;
    [loop] for (uint i=0u; i<8u; ++i) {
        uint3 offset = (i >> uint3(0u,1u,2u)) & 1u;
        uint3 v = cell + offset;
        uint64_t probe = page + 280u * (v.x + v.y*8u + v.z*64u);
        uint4 meta = vk::RawBufferLoad<uint4>(probe);
        if (!meta.w)
            continue;
        float3 position = origin + float3(v)*pitch + asfloat(meta.xyz);
        float3 d = receiver - position;
        float distance = length(d);
        float3 dir = distance > 1.e-5f ? d / distance : geomN;
        uint3 sides = uint3(0u,2u,4u) + uint3(dir >= 0.f);
        float2 moments = 0.f;
        float3 e = 0.f;
        [unroll] for (uint a=0u; a<3u; ++a) {
            uint packed = vk::RawBufferLoad<uint>(probe + 16u + 4u*sides[a]);
            moments += (dir[a]*dir[a]) * float2(packed & 65535u, packed>>16u);
            e += (N[a]*N[a]) * DdgiFarAxis(probe, axes[a], keys, p.bakedWeight);
        }
        float range = 4.f*pitch;
        moments *= float2(range,range*range)/65535.f;
        float3 tri = lerp(1.f-fraction, fraction, float3(offset));
        float w = tri.x*tri.y*tri.z * DdgiFacing(geomN, position-world)
                   * DdgiVisibility(moments,distance);
        light += e*w;
        weights += w;
    }
    return DdgiNormalizeSample(light,weights);
}

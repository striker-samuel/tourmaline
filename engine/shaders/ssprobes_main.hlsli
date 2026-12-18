// SPDX-License-Identifier: MIT
#include "ssprobes_trace.hlsli"
#include "ssprobes_common.hlsli"

[[vk::binding(2, 0)]]
RWTexture2D<float4> ssProbesStorage[];

struct SsProbesPush {
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    GPU_PTR_READ(RayMaterialBuffer) rayMaterials;
    GPU_PTR_READ(GpuPositions) positions;
    GPU_PTR_READ(GpuIndices) indices;
    uint depthTextureIndex;
    uint prevImageIndex;
    uint outImageIndex;
    uint prevWorldPosIndex;
    uint outWorldPosIndex;
    uint outWidth;
    uint outHeight;
    float invDepthW;
    float invDepthH;
    uint bounces;
    uint updateIndex;
    uint updateDivisor;
    float indirectScale;
    float sunScale;
};
GPU_PUSH(SsProbesPush, sp);

// One group per tile. The first lane validates history, then independent
// lanes trace paths. No hardware subgroup size or wave operations required.
static const uint SS_RAYS = 32;
groupshared uint traceTile;
groupshared float3 tracePos, traceNormal, oldE;
groupshared float blend;
groupshared float3 rayResults[SS_RAYS];

void SsPrepare(uint2 tile, FrameUniforms frame) {
    traceTile = 0u;
    const float2 grid = float2(sp.outWidth, sp.outHeight);
    const float2 invExtent = float2(sp.invDepthW, sp.invDepthH);
    // Match the exact pixel whose depth we load, including partial tiles.
    const int2 p = int2((float2(tile) + 0.5f) / grid / invExtent);
    Texture2D depthTex = textures[NonUniformResourceIndex(sp.depthTextureIndex)];
    const float d = depthTex.Load(int3(p, 0)).r;
    if (DofIsBackgroundOrGarbage(d)) {
        ssProbesStorage[sp.outImageIndex][tile] = 0.0f;
        ssProbesStorage[sp.outWorldPosIndex][tile] = float4(0, 0, 0, -1);
        return;
    }

    const float3 pos = SsUnproject(frame.invViewProj, p, invExtent, d);
    const float3 dx = SsDerivative(depthTex, p, int2(1,0), d, pos, invExtent, frame.invViewProj);
    const float3 dy = SsDerivative(depthTex, p, int2(0,1), d, pos, invExtent, frame.invViewProj);
    const float3 eye = frame.cameraPos - pos;
    float3 normal = cross(dx, dy);
    const float n2 = dot(normal, normal);
    normal = n2 > 1e-20f ? normal * rsqrt(n2) : normalize(eye);
    if (dot(normal, eye) < 0.0f)
        normal = -normal;

    // Integer loads keep age, normal and irradiance from the same surface.
    // Never read uninitialized history after a resize, camera cut or mode switch.
    float3 history = 0.0f;
    float age = -1.0f;
    const float4 prev = mul(frame.prevViewProj, float4(pos, 1.0f));
    if (sp.updateIndex != 0u && prev.w > 1e-6f) {
        const float2 uv = prev.xy / prev.w * 0.5f + 0.5f;
        if (all(uv >= 0.0f) && all(uv < 1.0f)) {
            const float2 g = uv * grid - 0.5f;
            const float step = SsFootprint(prev.w, frame.proj[1][1], grid.y);
            float total = 0.0f;
            float best = 0.0f;
            [unroll] for (int i = 0; i < 4; ++i) {
                const int2 offset = int2(i & 1, i >> 1);
                const int2 t = int2(floor(g)) + offset;
                if (any(t < 0) || any(t >= int2(grid)))
                    continue;
                const int3 coord = int3(t, 0);
                const float4 old = textures[NonUniformResourceIndex(sp.prevImageIndex)].Load(coord);
                const float4 surface = textures[NonUniformResourceIndex(sp.prevWorldPosIndex)].Load(coord);
                const float3 delta = surface.xyz - pos;
                if (old.w > 0.0f && surface.w >= 0.0f && all(isfinite(old)) &&
                    dot(normal, SsUnpackNormal(old.a)) > 0.85f &&
                    dot(delta, delta) < 4.0f * step * step &&
                    abs(dot(delta, normal)) < 0.005f + 0.15f * step) {
                    const float2 f = lerp(1.0f - frac(g), frac(g), float2(offset));
                    const float w = f.x * f.y;
                    history += old.rgb * w;
                    total += w;
                    // Age is a counter. Carry it from the strongest match.
                    if (w > best) {
                        best = w;
                        age = surface.w;
                    }
                }
            }
            if (total >= 0.25f)
                history /= total;
            else {
                history = 0.0f;
                age = -1.0f;
            }
        }
    }

    // New surfaces get real rays immediately. Cap age even if reprojection
    // moves a carried probe between rotating subsets every frame.
    const uint mask = sp.updateDivisor - 1u;
    const bool scheduled = ((tile.x + 3u * tile.y + sp.updateIndex) & mask) == 0u;
    if (age >= 0.0f && !scheduled && age < float(mask)) {
        ssProbesStorage[sp.outImageIndex][tile] = float4(history, SsPackNormal(normal));
        ssProbesStorage[sp.outWorldPosIndex][tile] = float4(pos, age + 1.0f);
        return;
    }
    traceTile = 1u;
    tracePos = pos;
    traceNormal = normal;
    oldE = history;
    blend = age < 0.0f ? 1.0f : 0.20f;
}

[numthreads(SS_RAYS, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint2 tile = group.xy;
    const FrameUniforms frame = sp.frameUniforms.Get();
    if (lane == 0u)
        SsPrepare(tile, frame);
    GroupMemoryBarrierWithGroupSync();
    if (traceTile == 0u)
        return;

    const uint seed = DdgiMix(tile.x + tile.y * sp.outWidth) ^ DdgiMix(sp.updateIndex);
    const float2 phase = float2(DdgiMix(seed) >> 8, DdgiMix(~seed) >> 8) / 16777216.0f;
    const float3 dir = SsDirection(traceNormal, phase, lane, SS_RAYS);
    const DdgiRay path = TraceProbePath(frame, sp.rayMaterials, sp.positions, sp.indices,
        tracePos + traceNormal * 0.004f, dir, 512.0f, DdgiMix(seed + lane),
        sp.bounces, sp.indirectScale, sp.sunScale);
    rayResults[lane] = path.radiance;
    GroupMemoryBarrierWithGroupSync();

    if (lane == 0u) {
        float3 sum = 0.0f;
        [unroll] for (uint r = 0u; r < SS_RAYS; ++r)
            sum += rayResults[r];
        // Cosine sampling cancels cos(theta). Main consumes irradiance E.
        const float3 estimate = sum * (DDGI_PI / float(SS_RAYS));
        const float3 E = all(isfinite(estimate)) ? lerp(oldE, estimate, blend) : oldE;
        ssProbesStorage[sp.outImageIndex][tile] = float4(E, SsPackNormal(traceNormal));
        ssProbesStorage[sp.outWorldPosIndex][tile] = float4(tracePos, 0.0f);
    }
}

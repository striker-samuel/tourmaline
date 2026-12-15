// SPDX-License-Identifier: MIT
// Own push layout: define the pass guard so common.hlsli does not declare
// the scene-wide `pc` block (a single entry may carry one push block).
#define DYNAMIC_CUBEMAP_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"
#include "dynamic_cubemap.hlsli"

GPU_PUSH(DynamicCubePush, dcp);
[[vk::binding(2, 0)]]
RWTexture2DArray<float4> dynamicCubeStorage[];

// One dispatch per destination mip (GGX) or diffuse irradiance cube.
// Read a separate, complete mip-zero snapshot; do not sample the
// destination image while it is bound for storage writes.
[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    uint face = dcp.firstFace + tid.z;
    if (tid.x >= dcp.size || tid.y >= dcp.size || tid.z >= dcp.faceCount || face >= 6u)
        return;
    float3 n = normalize(DynamicCubeDirection(face, (float2(tid.xy) + 0.5f) / float(dcp.size)));
    SamplerState smp = samplers[NonUniformResourceIndex(dcp.samplerIndex)];
    TextureCube sourceCube = cubemaps[NonUniformResourceIndex(dcp.source)];
    if (dcp.diffuse == 0u && dcp.roughness <= 0.0f) {
        dynamicCubeStorage[dcp.destination][uint3(tid.xy, face)] =
            float4(sourceCube.SampleLevel(smp, n, 0).rgb, 1);
        return;
    }
    float3 t = normalize(cross(abs(n.z) < 0.999f ? float3(0,0,1) : float3(1,0,0), n));
    float3 b = cross(n, t);
    float3 sum = 0;
    float weights = 0;
    uint count = clamp(dcp.samples, 1u, 128u);
    float a = max(dcp.roughness * dcp.roughness, 1e-4f);
    [loop]
    for (uint i = 0; i < count; ++i) {
        float u = (float(i) + 0.5f) / float(count);
        float v = float(reversebits(i)) * 2.3283064365386963e-10f;
        float phi = 6.28318530718f * v;
        float c = dcp.diffuse != 0u ? sqrt(1.0f - u) :
                  sqrt((1.0f - u) / (1.0f + (a * a - 1.0f) * u));
        float s = sqrt(max(0.0f, 1.0f - c * c));
        float3 h = t * (s * cos(phi)) + b * (s * sin(phi)) + n * c;
        float3 l = dcp.diffuse != 0u ? h : 2.0f * dot(n, h) * h - n;
        float w = dcp.diffuse != 0u ? 1.0f : max(dot(n, l), 0.0f);
        if (w > 0.0f) {
            sum += sourceCube.SampleLevel(smp, l, 0).rgb * w;
            weights += w;
        }
    }
    float3 value = sum / max(weights, 1e-6f);
    // Cosine-weighted hemisphere sampling estimates E = pi * average L.
    if (dcp.diffuse != 0u) value *= 3.14159265359f;
    dynamicCubeStorage[dcp.destination][uint3(tid.xy, face)] =
        float4(clamp(value, 0.0f, 65504.0f), 1);
}

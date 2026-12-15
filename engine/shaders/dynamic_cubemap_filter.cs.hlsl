// SPDX-License-Identifier: MIT
#include "common.hlsli"
#include "gpu_platform.hlsli"
#include "dynamic_cubemap.hlsli"

GPU_PUSH(DynamicCubePush, pc);
[[vk::binding(2, 0)]]
RWTexture2DArray<float4> dynamicCubeStorage[];

// One dispatch per destination mip (GGX) or diffuse irradiance cube.
// Read a separate, complete mip-zero snapshot; do not sample the
// destination image while it is bound for storage writes.
[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    uint face = pc.firstFace + tid.z;
    if (tid.x >= pc.size || tid.y >= pc.size || tid.z >= pc.faceCount || face >= 6u)
        return;
    float3 n = normalize(DynamicCubeDirection(face, (float2(tid.xy) + 0.5f) / float(pc.size)));
    SamplerState smp = samplers[NonUniformResourceIndex(pc.samplerIndex)];
    TextureCube sourceCube = cubemaps[NonUniformResourceIndex(pc.source)];
    if (pc.diffuse == 0u && pc.roughness <= 0.0f) {
        dynamicCubeStorage[pc.destination][uint3(tid.xy, face)] =
            float4(sourceCube.SampleLevel(smp, n, 0).rgb, 1);
        return;
    }
    float3 t = normalize(cross(abs(n.z) < 0.999f ? float3(0,0,1) : float3(1,0,0), n));
    float3 b = cross(n, t);
    float3 sum = 0;
    float weights = 0;
    uint count = clamp(pc.samples, 1u, 128u);
    float a = max(pc.roughness * pc.roughness, 1e-4f);
    [loop]
    for (uint i = 0; i < count; ++i) {
        float u = (float(i) + 0.5f) / float(count);
        float v = float(reversebits(i)) * 2.3283064365386963e-10f;
        float phi = 6.28318530718f * v;
        float c = pc.diffuse != 0u ? sqrt(1.0f - u) :
                  sqrt((1.0f - u) / (1.0f + (a * a - 1.0f) * u));
        float s = sqrt(max(0.0f, 1.0f - c * c));
        float3 h = t * (s * cos(phi)) + b * (s * sin(phi)) + n * c;
        float3 l = pc.diffuse != 0u ? h : 2.0f * dot(n, h) * h - n;
        float w = pc.diffuse != 0u ? 1.0f : max(dot(n, l), 0.0f);
        if (w > 0.0f) {
            sum += sourceCube.SampleLevel(smp, l, 0).rgb * w;
            weights += w;
        }
    }
    float3 value = sum / max(weights, 1e-6f);
    // Cosine-weighted hemisphere sampling estimates E = pi * average L.
    if (pc.diffuse != 0u) value *= 3.14159265359f;
    dynamicCubeStorage[pc.destination][uint3(tid.xy, face)] =
        float4(clamp(value, 0.0f, 65504.0f), 1);
}

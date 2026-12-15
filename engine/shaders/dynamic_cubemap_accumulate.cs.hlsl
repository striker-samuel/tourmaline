// SPDX-License-Identifier: MIT
#include "common.hlsli"
#include "gpu_platform.hlsli"
#include "dynamic_cubemap.hlsli"

GPU_PUSH(DynamicCubePush, pc);
[[vk::binding(2, 0)]]
RWTexture2DArray<float4> dynamicCubeStorage[];

[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    uint face = pc.firstFace + tid.z;
    if (tid.x >= pc.size || tid.y >= pc.size || tid.z >= pc.faceCount || face >= 6u)
        return;
    float3 dir = DynamicCubeDirection(face, (float2(tid.xy) + 0.5f) / float(pc.size));
    SamplerState smp = samplers[NonUniformResourceIndex(pc.samplerIndex)];
    TextureCube freshCube = cubemaps[NonUniformResourceIndex(pc.source)];
    float3 fresh = max(freshCube.SampleLevel(smp, dir, 0).rgb, 0.0f);
    float3 value = fresh;
    // Never fetch uninitialized history or an invalid descriptor on reset.
    if (pc.historyValid != 0u) {
        TextureCube oldCube = cubemaps[NonUniformResourceIndex(pc.history)];
        float3 old = max(oldCube.SampleLevel(smp, dir, 0).rgb, 0.0f);
        value = lerp(fresh, old, saturate(pc.historyWeight));
    }
    dynamicCubeStorage[pc.destination][uint3(tid.xy, face)] = float4(min(value, 65504.0f), 1);
}

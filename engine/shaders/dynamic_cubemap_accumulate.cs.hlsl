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

[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    uint face = dcp.firstFace + tid.z;
    if (tid.x >= dcp.size || tid.y >= dcp.size || tid.z >= dcp.faceCount || face >= 6u)
        return;
    float3 dir = DynamicCubeDirection(face, (float2(tid.xy) + 0.5f) / float(dcp.size));
    SamplerState smp = samplers[NonUniformResourceIndex(dcp.samplerIndex)];
    TextureCube freshCube = cubemaps[NonUniformResourceIndex(dcp.source)];
    float3 fresh = max(freshCube.SampleLevel(smp, dir, 0).rgb, 0.0f);
    float3 value = fresh;
    // Never fetch uninitialized history or an invalid descriptor on reset.
    if (dcp.historyValid != 0u) {
        TextureCube oldCube = cubemaps[NonUniformResourceIndex(dcp.history)];
        float3 old = max(oldCube.SampleLevel(smp, dir, 0).rgb, 0.0f);
        value = lerp(fresh, old, saturate(dcp.historyWeight));
    }
    dynamicCubeStorage[dcp.destination][uint3(tid.xy, face)] = float4(min(value, 65504.0f), 1);
}

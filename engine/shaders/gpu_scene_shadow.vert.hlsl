// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Indexed-indirect shadow caster VS. firstInstance indexes a GPUScene work
// row; RenderView is selected by the separate per-cascade RasterViewData.
// Never reuse main-camera visibility for shadow casters.
#define GFXFILTERED_PASS
#define TM_SHADOW_CASTER_PASS 1
#include "common.hlsli"
#include "gpu_scene.hlsli"
#include "gpu_platform.hlsli"
#include "vegetation_wind.hlsli"

#define GPU_SCENE_RASTER_MAX_WORK 1048576u
struct RasterWorkRow { uint4 identity; uint4 detail; };
typedef gpu::Table<RasterWorkRow, GPU_SCENE_RASTER_MAX_WORK> RasterWorkBuffer;
struct RasterViewData { float4x4 relativeViewProjection; DoubleFloat3 origin; };
struct RasterSkinDeformedHeap { uint word[64 * 1024 * 1024]; };
struct RasterVsPush {
    float4x4 _pad0;
    float4x4 _pad1;
    float4x4 _pad2;
    GPU_PTR_READ(RasterWorkBuffer) work;
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_READ(RasterViewData) view;
    uint instanceSlots;
    uint workSlots;
    GPU_PTR_READ(RasterSkinDeformedHeap) skinDeformed;
    uint skinDeformedBase;
    uint skinValid;
};
GPU_PUSH(RasterVsPush, pcS);

struct VSIn {
    [[vk::location(0)]] float3 position : POSITION;
    [[vk::location(1)]] float4 color : COLOR0;
    [[vk::location(2)]] float2 uv : TEXCOORD0;
    uint vertexID : SV_VertexID;
    uint instanceID : SV_InstanceID;
};
struct VSOut {
    float4 pos : SV_Position;
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(8)]] nointerpolation uint ditherCloseup : TEXCOORD7;
    [[vk::location(7)]] nointerpolation uint meshMaterial : TEXCOORD5;
};
VSOut mainVS(VSIn IN) {
    VSOut OUT = (VSOut)0;
    OUT.pos = float4(2.0f, 2.0f, 2.0f, 1.0f);
    OUT.meshMaterial = 0xffffffffu;
    const uint workSlot = IN.instanceID;
    if (workSlot >= pcS.workSlots || workSlot >= GPU_SCENE_RASTER_MAX_WORK)
        return OUT;
    const RasterWorkRow work = pcS.work.Get().rows[workSlot];
    const uint slot = work.identity.x;
    const uint generation = work.identity.y;
    if (slot >= pcS.instanceSlots || slot >= GpuSceneMaxSlots ||
        generation == 0u)
        return OUT;
    const GpuSceneInstanceRow row = pcS.instances.Get().rows[slot];
    if (!gpu::Matches(row, generation))
        return OUT;
    const GpuSceneInstance inst = row.value;
    // GPUScene's cull shader already excludes non-casters. Repeat the check
    // in the VS to protect against stale or corrupted work rows.
    if ((inst.refs.w & (1u << 5)) == 0u)
        return OUT;
    float3 position = IN.position;
    // Unsigned subtraction also rejects indices below the active span.
    const uint vertex = IN.vertexID - pcS.skinDeformedBase;
    if ((inst.refs.w & GPU_SCENE_INSTANCE_SKINNED) != 0u &&
        (pcS.skinValid & 1u) != 0u && vertex < (pcS.skinValid >> 1u)) {
        const uint d = vertex * 5u;
        position = float3(asfloat(pcS.skinDeformed.Get().word[d + 0u]),
                          asfloat(pcS.skinDeformed.Get().word[d + 1u]),
                          asfloat(pcS.skinDeformed.Get().word[d + 2u]));
    }
    float3 relative =
        DoubleFloatRelative(inst.worldPosition, pcS.view.Get().origin) +
        inst.basisX.xyz * position.x +
        inst.basisY.xyz * position.y +
        inst.basisZ.xyz * position.z;
    if ((inst.refs.w & GPU_SCENE_INSTANCE_VEGETATION) != 0u)
        relative = WindVertex(relative, pcS.view.Get().origin, IN.color.rg, inst.basisY.xyz);
    float4 clip = mul(pcS.view.Get().relativeViewProjection, float4(relative, 1.0f));
    clip.z = max(clip.z, 0.0f); // Same near-plane convention as shadow.vert.
    OUT.pos = clip;
    const DoubleFloat3 origin = pcS.view.Get().origin;
    OUT.worldPos = relative + origin.high.xyz + origin.low.xyz;
    OUT.color = IN.color;
    OUT.uv = IN.uv;
    OUT.ditherCloseup =
        (inst.refs.w & GPU_SCENE_INSTANCE_DITHER_CLOSEUP) != 0u ? 1u : 0u;
    OUT.meshMaterial = inst.refs.z;
    return OUT;
}

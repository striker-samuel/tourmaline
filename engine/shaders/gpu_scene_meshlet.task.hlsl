// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// GPU Scene meshlet visibility in the task/amplification stage.
// Each input task group covers <=32 meshlets of one work record.
// The producer MUST route invalid topology to indexed fallback; the
// task shader only performs conservative visibility rejection.
// No global atomic append, no per-frame dense meshlet candidate stream.
#define GPU_SCENE_RASTER_HIZCULL_PASS // common.hlsli: declare MaterialsBuffer, skip the scene pc
#include "gpu_simd.hlsli"
#include "vegetation_bounds.hlsli"
#include "common.hlsli"
#include "gpu_scene_task_mesh.hlsli"
#include "gfxfilter.hlsli" // GfxHzbCtx / ProjectBound / BoundHzbOccluded (meshlet Hi-Z)

GPU_PUSH(GsTaskMeshPush, pc);
// The task payload is a groupshared object: DXC's SPIR-V backend maps a
// groupshared variable handed to DispatchMesh() to
// TaskPayloadWorkgroupEXT (the `in payload` parameter form only works on
// the DXIL path and rejects the DispatchMesh argument here). The mesh
// stage reads the same object through its `in payload` parameter.
groupshared GsTaskPayload gsPayload;

bool SphereVisible(float4 sphere, GpuSceneInstance inst, GsView view) {
    if (!all(isfinite(sphere)) || sphere.w <= 0.0f) return true;
    const float3 x=inst.basisX.xyz, y=inst.basisY.xyz, z=inst.basisZ.xyz;
    const float3 center=DoubleFloatRelative(inst.worldPosition,view.origin)
        + x*sphere.x + y*sphere.y + z*sphere.z;
    const float radius=sphere.w*GfxSphereScale(x, y, z);
    if (!all(isfinite(center)) || !isfinite(radius)) return true;
    [unroll] for (uint p=0u;p<6u;++p) {
        const float4 plane=view.planes[p];
        if (!all(isfinite(plane))) return true;
        const float distance=dot(plane.xyz,center)+plane.w;
        if (!isfinite(distance)) return true;
        const float slack=0.02f+2e-6f*(abs(distance)+radius+1.0f);
        if (distance<-(radius+slack)) return false;
    }
    return true;
}

// Only the frozen depth permutation needs an independent projection.
// Keep the original direct push-constant load in every live shader.
#ifdef GPU_SCENE_FROZEN_SELECTION
#define GS_SELECTION_VIEW pc.params.Get().rasterView
#else
#define GS_SELECTION_VIEW pc.rasterView
#endif

// Single-sample fill can only cover a pixel at its center. At island
// overview scale even whole meshlets often lie between samples. Project
// the same wind-expanded sphere as the frustum test, using the *raster*
// eye and matrix (including jitter) and the internal target dimensions.
// The spectral bound also covers sheared bases. Invalid or eye-crossing
// spheres stay visible. A small meshlet centered on a pixel always draws.
bool MissesPixelCenters(float4 bound, GpuSceneInstance inst, float2 extent) {
    if (!(bound.w > 0.0f) || !all(isfinite(bound)))
        return false;
    const GsRasterView rv = GS_SELECTION_VIEW.Get();
    const float3 a = inst.basisX.xyz, b = inst.basisY.xyz, c = inst.basisZ.xyz;
    const float3 origin = DoubleFloatRelative(inst.worldPosition, rv.origin);
    const float3 center = origin + a * bound.x + b * bound.y + c * bound.z;
    const float scale = GfxSphereScale(a, b, c);
    const float slack = 0.02f + 2e-6f * (length(origin) + scale * length(bound.xyz));
    const float radius = scale * bound.w + slack;
    const float4x4 vp = rv.relativeViewProjection;
    const float4 clip = mul(vp, float4(center, 1.0f));
    const float3 reach = radius * float3(length(float3(vp._11, vp._12, vp._13)),
                                         length(float3(vp._21, vp._22, vp._23)),
                                         length(float3(vp._41, vp._42, vp._43)));
    const float wMin = clip.w - reach.z;
    if (!(wMin > 1e-6f) || !all(isfinite(clip)) || !all(isfinite(reach)))
        return false;

    // |(x+dx)/(w+dw) - x/w| <= (|dx| + |x/w| |dw|) / wMin.
    // Leave 1/16 pixel on each side for rasterizer subpixel rounding.
    const float2 ndc = clip.xy / clip.w;
    const float2 pixels = (0.5f * extent) * (ndc + 1.0f);
    const float2 halfWidth = (0.5f * extent) * (reach.xy + abs(ndc) * reach.z) / wMin;
    return all(isfinite(pixels)) && all(isfinite(halfWidth)) &&
           any(abs(frac(pixels) - 0.5f) > halfWidth + 0.0625f);
}

bool ConeCulled(GsCluster c, GpuSceneInstance inst, GsView view) {
    return GfxObjectConeCulled(c.c, c.d.xyz, inst.basisX.xyz, inst.basisY.xyz, inst.basisZ.xyz,
                               DoubleFloatRelative(inst.worldPosition, view.origin));
}

// Meshlet-level reversed-Z MIN Hi-Z occlusion: project the cluster bound
// sphere (object space, xyz center / w radius) by the instance model and
// reject it when its nearest depth sits behind every covered Hi-Z texel.
// Mirrors the gfx filter's per-cluster ClusterOccluded, applied at meshlet
// granularity (the missing piece vs Niagara's task-shader occlusion).
bool MeshletOccluded(float4 bound, GpuSceneInstance inst, GsTaskMeshParams p) {
    if (!all(isfinite(bound)) || bound.w <= 0.0f || p.hizMips == 0u ||
        p.hizWidth == 0u || p.hizHeight == 0u)
        return false;
    const GsRasterView rv = GS_SELECTION_VIEW.Get();
    const float3 originRelative =
        DoubleFloatRelative(inst.worldPosition, rv.origin);
    const float3 x = inst.basisX.xyz;
    const float3 y = inst.basisY.xyz;
    const float3 z = inst.basisZ.xyz;
    const float4x4 model = float4x4(
        x.x, y.x, z.x, originRelative.x,
        x.y, y.y, z.y, originRelative.y,
        x.z, y.z, z.z, originRelative.z,
        0.0f, 0.0f, 0.0f, 1.0f);
    GfxHzbCtx ctx;
    ctx.viewProj = rv.relativeViewProjection;
    ctx.eye = float3(0.0f, 0.0f, 0.0f);
    ctx.width = p.hizWidth;
    ctx.height = p.hizHeight;
    ctx.mips = p.hizMips;
    ctx.hzb = p.hiz;
    const BoundProjection bp = ProjectBound(bound, model, ctx);
    return bp.testable && bp.onTarget && BoundHzbOccluded(bp, ctx);
}

[shader("amplification")]
[numthreads(GS_TASK_THREADS,1,1)]
void mainAS(uint3 groupId : SV_GroupID,
            uint3 threadId : SV_GroupThreadID) {
    const uint lane=threadId.x;
    const uint groupIndex=groupId.x+groupId.y*pc.taskGridX;
    const GsTaskMeshParams p=pc.params.Get();

    GsTaskGroup group=(GsTaskGroup)0;
    GsWorkRow work=(GsWorkRow)0;
    GpuSceneInstance inst=(GpuSceneInstance)0;
    // Round up only the indirect grid, never the span. Otherwise padding
    // lanes could consume groups or temporal masks belonging to the next class.
    const uint2 window = p.taskOffsets.Get().ranges[min(pc.rasterClass, 3u)];
    const uint start = pc.groupBase + window.x;
    bool valid=pc.rasterClass<4u && p.workCapacity<=GS_MAX_WORK &&
        pc.taskGridX!=0u && groupId.x<pc.taskGridX &&
        groupIndex<window.y && window.x<=pc.groupCount &&
        window.y<=pc.groupCount-window.x && pc.groupBase<=GS_MAX_TASK_GROUPS &&
        pc.groupCount<=GS_MAX_TASK_GROUPS-pc.groupBase;
    const uint maskIndex=start+groupIndex;
    const bool temporal=pc.temporalPhase>=1u && pc.temporalPhase<=3u &&
        maskIndex<p.historyCapacity && p.historyCapacity<=GS_MAX_TASK_GROUPS;
    const bool replay=temporal && pc.temporalPhase==3u;
    uint mask=0u;
    if (valid && temporal) {
        if (replay)
            mask=p.historyCurrent.Get().masks[maskIndex];
        else if (p.historyValid!=0u)
            mask=p.historyPrevious.Get().masks[maskIndex];
        if (pc.temporalPhase!=2u && mask==0u)
            valid=false;
    }
    if (valid) {
        group=p.groups.Get().rows[maskIndex];
        valid=group.workSlot<p.workCount && group.workSlot<GS_MAX_WORK &&
            group.clusterCount>0u && group.clusterCount<=GS_TASK_THREADS &&
            group.rasterClass==pc.rasterClass &&
            group.firstCluster<=p.clusterCount &&
            group.clusterCount<=p.clusterCount-group.firstCluster;
    }
    // Terrain-only depth skips the mask clear. The matching raster class
    // must write zero even when its work row subsequently fails validation.
    // Append mode shares a window across classes, so test ownership first.
    const bool writeMask=valid && temporal && pc.temporalPhase==2u;
    if (valid && !replay) {
        work=pc.work.Get().rows[group.workSlot];
        valid=work.identity.y!=0u && work.identity.x<p.instanceCount &&
            work.identity.x<GpuSceneMaxSlots &&
            work.detail.z==group.rasterClass;
        if (valid) {
            const GpuSceneInstanceRow row=pc.instances.Get().rows[work.identity.x];
            valid=gpu::Matches(row, work.identity.y);
            if (valid) inst=row.value;
        }
    }

    // A previous mask only partitions this frame's depth work. Even if a
    // different instance or LOD now occupies that group, both depth phases
    // agree on the lane, and the seed always renders the current vertices.
    const bool marked=(mask & (1u<<lane))!=0u;
    bool keep=valid && lane<group.clusterCount;
    const uint clusterId=group.firstCluster+lane;
    if (replay || (temporal && pc.temporalPhase==1u))
        keep=keep && marked;
    if (keep && !replay && (inst.refs.w & GPU_SCENE_INSTANCE_SKINNED)==0u &&
        p.viewValid!=0u) {
        const GsView view=p.cullView.Get();
        const GsCluster c=pc.clusters.Get().rows[clusterId];
        const bool vegetation = (inst.refs.w & GPU_SCENE_INSTANCE_VEGETATION) != 0u;
        float4 bound = c.b;
        if (vegetation && bound.w > 0.0f)
            bound.w += VegetationWindLimit;
        keep=SphereVisible(bound,inst,view);
        if (keep && !vegetation && p.coneEnabled!=0u && (group.rasterClass&1u)==0u)
            keep=!ConeCulled(c,inst,view);
        if (keep && p.sampleWidth!=0u && p.sampleHeight!=0u)
            keep=!MissesPixelCenters(bound,inst,float2(p.sampleWidth,p.sampleHeight));
        if (keep && temporal && pc.temporalPhase==2u && p.hizValid!=0u)
            keep=!MeshletOccluded(bound,inst,p);
    }
    // The temporal ABI stores one bit per logical cluster. Form that
    // mask before subtracting last frame's seed, even on a split wave.
    uint survivors = gpu::GroupBallot32<GS_TASK_THREADS>(lane, keep);
    if (temporal && pc.temporalPhase==2u) {
        if (writeMask && lane==0u)
            p.historyCurrent.Get().masks[maskIndex]=survivors;
        survivors &= ~mask;
        keep=keep && !marked;
    }
    const gpu::SpanSum<uint> selected = gpu::MaskSelect32(survivors, lane);
    const uint rank = selected.prefix;
    const uint survivorCount = selected.total;
    if (lane==0u) {
        gsPayload.workSlot=group.workSlot;
        gsPayload.surviving=survivorCount;
    }
    if (keep)
        gsPayload.clusterIds[rank]=clusterId;

    // Payload visibility before DispatchMesh consumes it (the groupshared
    // payload must be fully written and visible to every lane).
    GroupMemoryBarrierWithGroupSync();
    // DispatchMesh must be executed uniformly by the entire task group.
    DispatchMesh(survivorCount,1u,1u,gsPayload);
}

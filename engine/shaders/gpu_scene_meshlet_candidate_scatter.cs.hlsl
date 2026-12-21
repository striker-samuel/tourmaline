// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Meshlet expansion stage 3: write one DENSE candidate per true work/cluster,
// after the stock GPU work-prefix block/groups/add scan. No PSO x lane array.
// Invalid/cull candidates carry class INVALID; #301-style PSO count/scan/
// scatter packs only surviving records into indexed commands.
// Temporal parity with the task/mesh visibility model: seed (prior-visible)
// / remainder (new, HZB-tested) / Main (survivor) phases at CLUSTER
// granularity, keyed by (instance slot, generation, cluster id).
#define GPU_SCENE_RASTER_HIZCULL_PASS // common.hlsli: MaterialsBuffer, no scene pc
#include "common.hlsli"
#include "gfxfilter.hlsli"
#include "gpu_platform.hlsli"
#include "gpu_scene_geometry_limits.hlsli"
#include "gpu_scene.hlsli"

#define MAX_WORK 1048576u
#define MAX_CANDIDATES 1048576u
#define MAX_CLUSTERS 4194304u
#define INVALID 0xffffffffu

// Exact meshlet history key: persistent instance slot + generation + global
// cluster id (mirrors gpu_scene_task_mesh.hlsli, but self-contained so this
// compute kernel need not include the whole task/mesh ABI).
#define GS_TEMPORAL_HASH_LIMIT 1048576u
struct GsTemporalEntry { uint state; uint slot; uint generation; uint clusterId; };
struct GsTemporalHistory {
    uint overflow;
    uint reserved0;
    uint reserved1;
    uint reserved2;
    GsTemporalEntry entries[GS_TEMPORAL_HASH_LIMIT];
};
#include "gpu_scene_meshlet_temporal.hlsli"

struct WorkRow { uint4 identity; uint4 detail; };
typedef gpu::Table<WorkRow, MAX_WORK> Work;
struct Offset { uint values[MAX_WORK+1u]; };
struct SceneOffsets { uint values[MAX_WORK+1u]; };
struct Mesh { uint first; uint count; };
typedef gpu::Table<Mesh, GS_MAX_GEO> Meshes;
struct Indexed { uint count; uint first; int vertexOffset; uint flags; };
typedef gpu::Table<Indexed, GS_MAX_GEO> Geometry;
struct Aliases { uint slots[GS_MAX_GEO]; };
struct Cluster { uint4 a; float4 b; float4 c; float4 d; uint4 e; };
typedef gpu::Table<Cluster, MAX_CLUSTERS> Clusters;
struct View { DoubleFloat3 origin; float4 planes[6]; };
struct RasterView { float4x4 relativeViewProjection; DoubleFloat3 origin; };
// 32-byte candidate contract: draw = (firstIndex,indexCount,vertexOffsetBits,
// originalWorkSlot); meta = (PSO class or INVALID,clusterId,flags,reserved).
struct Candidate { uint4 draw; uint4 meta; };
typedef gpu::Table<Candidate, MAX_CANDIDATES> Candidates;

// Temporal/HZB parameters, carried in a GPU buffer rather than the (already
// 128-byte) scatter push. Mirrors the task/mesh GsTaskMeshParams tail.
struct ScatterParams {
    uint viewValid;   // 0 = skip frustum rejection (diagnostic)
    uint coneEnabled; // 0 = degenerate cones
    uint pad0;
    uint pad1;
    GPU_PTR_READ(RasterView) rasterView; // relative VP + origin (HZB projection)
    GPU_PTR_READ(HzbBuffer) hiz;         // reversed-Z MIN HZB (0 = disabled)
    uint hizWidth;
    uint hizHeight;
    uint hizMips;
    uint hizValid;                       // 1 = run the cluster occlusion test
    GPU_PTR_READ(GsTemporalHistory) historyPrevious;
    GPU_PTR(GsTemporalHistory) historyCurrent;
    uint historyCapacity;
    uint historyValid;
};

struct Push {
    GPU_PTR_READ(Work) work;
    GPU_PTR_READ(SceneOffsets) sceneWorkOffsets;
    GPU_PTR_READ(Offset) meshletOffsets;
    GPU_PTR_READ(Meshes) meshes;
    GPU_PTR_READ(Geometry) geometry;
    GPU_PTR_READ(Aliases) aliases;
    GPU_PTR_READ(Clusters) clusters;
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_READ(View) view;
    GPU_PTR_WRITE(Candidates) candidates;
    uint sceneCandidateCount;
    uint workCapacity;
    uint meshCount;
    uint geometryCount;
    uint aliasCount;
    uint clusterCount;
    uint instanceCount;
    uint candidateCapacity;
    uint indexBase;
    uint temporalPhase; // 0 normal, 1 seed, 2 remainder, 3 Main
    GPU_PTR_READ(ScatterParams) params;
};
GPU_PUSH(Push, pc);
bool SphereVisible(float4 s, GpuSceneInstance inst, View view) {
    if (!all(isfinite(s)) || s.w <= 0.0f) return true;
    const float3 x=inst.basisX.xyz, y=inst.basisY.xyz, z=inst.basisZ.xyz;
    const float3 p = DoubleFloatRelative(inst.worldPosition, view.origin) +
                     x*s.x + y*s.y + z*s.z;
    const float r = s.w * sqrt(dot(x,x)+dot(y,y)+dot(z,z));
    if (!all(isfinite(p)) || !isfinite(r)) return true;
    [unroll] for (uint i=0u; i<6u; ++i) {
        const float4 plane = view.planes[i];
        if (!all(isfinite(plane))) return true;
        const float distance=dot(plane.xyz,p)+plane.w;
        if (!isfinite(distance)) return true;
        const float slack = 0.02f + 2e-6f*(abs(distance)+r+1.0f);
        if (distance < -(r+slack)) return false;
    }
    return true;
}
bool ConeCulled(Cluster c, GpuSceneInstance inst, View view) {
    if (!all(isfinite(c.c)) || !all(isfinite(c.d)) ||
        c.c.w >= 1.0f || c.c.w < -1.0f) return false;
    float3 x=inst.basisX.xyz, y=inst.basisY.xyz, z=inst.basisZ.xyz;
    float3 a=cross(y,z), b=cross(z,x), d=cross(x,y);
    float det=dot(x,a);
    if (!isfinite(det) || abs(det)<1e-12f) return false;
    float3 axis=(a*c.d.x+b*c.d.y+d*c.d.z)/det;
    float3 apex=DoubleFloatRelative(inst.worldPosition,view.origin)+
                x*c.c.x+y*c.c.y+z*c.c.z;
    float al=dot(axis,axis), pl=dot(apex,apex);
    if (!isfinite(al)||!isfinite(pl)||al<1e-12f||pl<1e-12f) return false;
    return dot(axis*rsqrt(al),apex*rsqrt(pl))>=c.c.w;
}
// Meshlet-level reversed-Z MIN Hi-Z occlusion: project the cluster sphere and
// reject it when its nearest depth sits behind every covered Hi-Z texel.
// Mirrors the task/mesh MeshletOccluded, fed by the params buffer.
bool MeshletOccluded(float4 bound, GpuSceneInstance inst) {
    const ScatterParams p=pc.params.Get();
    if (!all(isfinite(bound)) || bound.w <= 0.0f || p.hizMips == 0u ||
        p.hizWidth == 0u || p.hizHeight == 0u || p.hizValid == 0u)
        return false;
    const RasterView rv=p.rasterView.Get();
    const float3 originRelative=DoubleFloatRelative(inst.worldPosition,rv.origin);
    const float3 x=inst.basisX.xyz, y=inst.basisY.xyz, z=inst.basisZ.xyz;
    const float4x4 model=float4x4(
        x.x, y.x, z.x, originRelative.x,
        x.y, y.y, z.y, originRelative.y,
        x.z, y.z, z.z, originRelative.z,
        0.0f, 0.0f, 0.0f, 1.0f);
    GfxHzbCtx ctx;
    ctx.viewProj=rv.relativeViewProjection;
    ctx.eye=float3(0.0f,0.0f,0.0f);
    ctx.width=p.hizWidth;
    ctx.height=p.hizHeight;
    ctx.mips=p.hizMips;
    ctx.hzb=p.hiz;
    const BoundProjection bp=ProjectBound(bound,model,ctx);
    return bp.testable && bp.onTarget && BoundHzbOccluded(bp,ctx);
}
#include "gpu_algorithms.hlsli"
struct WorkOffsets {
    uint Load(uint i) { return pc.meshletOffsets.Get().values[i]; }
};
[numthreads(128,1,1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint i=tid.x;
    if (pc.sceneCandidateCount>MAX_WORK || pc.workCapacity>MAX_WORK) return;
    const uint workCount=pc.sceneWorkOffsets.Get().values[pc.sceneCandidateCount];
    if (workCount>pc.workCapacity) return;
    const uint total=pc.meshletOffsets.Get().values[workCount];
    if (total>min(pc.candidateCapacity,MAX_CANDIDATES)||i>=total) return;
    Candidate candidate=(Candidate)0;
    candidate.meta.x=INVALID;
    candidate.meta.y=INVALID;
    pc.candidates.Get().rows[i]=candidate;
    // Monotonic prefix may contain repeated values for zero-count work.
    // upper_bound(offsets,i)-1 obtains the owning original work slot.
    WorkOffsets offsets;
    gpu::Less<uint> less;
    const uint end = gpu::UpperBound(offsets, workCount, i, less);
    if (end == 0u) return;
    const uint lo = end - 1u;
    if (lo>=workCount) return;
    const uint slot=lo, lane=i-pc.meshletOffsets.Get().values[slot];
    const WorkRow w=pc.work.Get().rows[slot];
    const uint id=w.identity.z;
    if (w.identity.y==0u || w.identity.x>=min(pc.instanceCount,GpuSceneMaxSlots) ||
        w.detail.z>=4u || id>=min(pc.meshCount,GS_MAX_GEO) ||
        id>=pc.aliasCount) return;
    const uint geo=pc.aliases.Get().slots[id];
    if (geo>=min(pc.geometryCount,GS_MAX_GEO)) return;
    const Indexed g=pc.geometry.Get().rows[geo];
    if (g.count==0u) return;
    const GpuSceneInstanceRow row=pc.instances.Get().rows[w.identity.x];
    if (!gpu::Matches(row, w.identity.y)) return;
    const ScatterParams sp=pc.params.Get();
    const Mesh m=pc.meshes.Get().rows[id];
    const bool hasMeshlets=m.count!=0u&&
                           m.first<=pc.clusterCount&&m.count<=pc.clusterCount-m.first;
    const bool fallback=!hasMeshlets;
    uint first=g.first, count=g.count,clusterId=INVALID;
    int vertexOffset=g.vertexOffset;
    if (!fallback) {
        if (lane>=m.count) return;
        clusterId=m.first+lane;
        // Cluster indices are heap-global ids in the static index monoblock:
        // they draw with vertexOffset 0 (see gfxbatchcull/gfxfilter, which
        // emit firstIndex = clusterIndexBase + c.a.x, vertexOffset = 0). The
        // native surface range (g) is a DIFFERENT index region and must never
        // be compared against the cluster region. The host validates
        // triCount/indexOffset at publication (fail-closed); only the cheap
        // overflow guards remain. An invalid cluster is dropped, never drawn
        // as a whole-submesh fallback that would duplicate valid siblings.
        const Cluster c=pc.clusters.Get().rows[clusterId];
        if (c.a.y==0u || c.a.y>0x55555555u || c.a.x>INVALID-pc.indexBase)
            return;
        bool keep=true;
        // Skinned instances: the cluster's bind-pose sphere/cone/bounds are
        // unsafe for an animated pose, so keep every meshlet (conservative —
        // the same "skip cone+HZB for skinned" rule the task/mesh shader
        // applies). The deformed-bounds cull is the documented follow-up.
        const bool skinned=(row.value.refs.w & GPU_SCENE_INSTANCE_SKINNED)!=0u;
        if (!skinned && sp.viewValid!=0u) {
            const View view=pc.view.Get();
            keep=SphereVisible(c.b,row.value,view);
            if (keep && sp.coneEnabled!=0u && (w.detail.z&1u)==0u)
                keep=!ConeCulled(c,row.value,view);
        }
        // Temporal visibility (mirrors gpu_scene_meshlet.task.hlsl): the
        // history key is (instance slot, generation, cluster id) — never the
        // indirect command ordinal. First frame / invalid history fails open.
        const bool temporal=pc.temporalPhase>=1u && pc.temporalPhase<=3u &&
            sp.historyCapacity!=0u && sp.historyCapacity<=GS_TEMPORAL_HASH_LIMIT &&
            (sp.historyCapacity&(sp.historyCapacity-1u))==0u;
        if (keep && temporal) {
            const uint slotKey=w.identity.x, gen=w.identity.y;
            bool prior=false;
            if (sp.historyValid!=0u)
                prior=MeshletHistoryContains(sp.historyPrevious,sp.historyCapacity,
                                             slotKey,gen,clusterId);
            if (pc.temporalPhase==1u) {
                // Only previously visible meshlets seed the depth target.
                keep=prior;
            } else if (pc.temporalPhase==2u) {
                // Only new/disoccluded meshlets test the seed-only HZB.
                keep=!prior;
                if (keep && sp.hizValid!=0u)
                    keep=!MeshletOccluded(c.b,row.value);
            } else {
                // Main consumes the EXACT current-frame survivor set; overflow
                // fails open. Steady-state survivors are re-tested against the
                // shared HZB (temporal disocclusion only, so a static camera
                // never re-tests occluded meshlets).
                keep=sp.historyCurrent.Get().overflow!=0u ||
                     MeshletHistoryContains(sp.historyCurrent,sp.historyCapacity,
                                            slotKey,gen,clusterId);
                if (keep && sp.hizValid!=0u)
                    keep=!MeshletOccluded(c.b,row.value);
            }
        }
        if (!keep) return;
        if (temporal && pc.temporalPhase<=2u)
            MeshletHistoryRecord(sp.historyCurrent,sp.historyCapacity,
                                 w.identity.x,w.identity.y,clusterId);
        first=c.a.x+pc.indexBase;
        count=c.a.y*3u;
        vertexOffset=0;
    }
    candidate.draw=uint4(first,count,asuint(vertexOffset),slot);
    candidate.meta=uint4(w.detail.z,clusterId,0u,0u);
    pc.candidates.Get().rows[i]=candidate;
}

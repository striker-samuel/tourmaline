// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Mesh-stage consumer for gpu_scene_meshlet.task.hlsl.
// One mesh workgroup per surviving cluster. Indexed-meshlet output: each
// unique local vertex is emitted once and referenced through local triangle
// ids (3 packed u8 per uint, one uint per triangle), so a <=64-tri meshlet
// outputs <=64 vertices instead of 3*64. The producer MUST validate all
// cluster vertex/triangle ranges beforehand (guards are defense in depth).
#define GFXMESH_PASS
#include "common.hlsli"
#include "vertex_pack.hlsli"
#include "gpu_scene_task_mesh.hlsli"
#include "vegetation_wind.hlsli"

GPU_PUSH(GsTaskMeshPush, pc);

struct GsMeshVertex {
    float4 pos : SV_Position;
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(4)]] float4 tangent : TANGENT;
    [[vk::location(5)]] float2 lightmapUv : TEXCOORD3;
    [[vk::location(6)]] nointerpolation uint lmChunk : TEXCOORD4;
    [[vk::location(7)]] nointerpolation uint meshMaterial : TEXCOORD5;
    [[vk::location(8)]] nointerpolation uint ditherCloseup : TEXCOORD7;
    [[vk::location(9)]] nointerpolation uint userData : TEXCOORD8;
    [[vk::location(10)]] nointerpolation uint lightLayerMask : TEXCOORD9;
    [[vk::location(11)]] float3 cameraRelativePos : TEXCOORD10;
};

// Per-primitive cull flag (VK_EXT_mesh_shader CullPrimitiveEXT). A member of
// the `primitives` output struct, NOT a standalone output array: DXC rejects
// `out bool cull[N] : SV_CullPrimitive` but accepts this shape.
struct GsMeshPrimitive {
    bool cull : SV_CullPrimitive;
};

// Per-INSTANCE transform frame, hoisted out of the per-vertex FetchVertex
// loop. The basis columns + their cofactors (the inverse-transpose basis) and
// the determinant are instance-uniform: recomputing 3 cross + 1 dot per vertex
// was pure waste, and the determinant is also the rigid-transform test for the
// normalize elision below.
struct GsInstanceFrame {
    float3 a, b, c;     // basis columns (inst.basisX/Y/Z)
    float3 cx, cy, cz;  // cofactor basis (cross(b,c), cross(c,a), cross(a,b))
    float det;          // dot(a, cross(b,c))
    float3 originRelative;      // DoubleFloatRelative(inst.worldPosition, view.origin)
    float4x4 viewProj;          // relativeViewProjection
    float3 originHigh;          // view.origin.high.xyz
    float3 originLow;           // view.origin.low.xyz
    uint meshMaterial;          // inst.refs.z
    uint ditherCloseup;         // inst.refs.w, subtree-inherited fade
    bool vegetation;
    float windTime;
    uint skinned;               // inst.refs.w GPU_SCENE_INSTANCE_SKINNED
};

GsInstanceFrame MakeInstanceFrame(GpuSceneInstance inst, GsRasterView view) {
    GsInstanceFrame f;
    f.a = inst.basisX.xyz;
    f.b = inst.basisY.xyz;
    f.c = inst.basisZ.xyz;
    f.cx = cross(f.b, f.c);
    f.cy = cross(f.c, f.a);
    f.cz = cross(f.a, f.b);
    f.det = dot(f.a, f.cx);
    f.originRelative = DoubleFloatRelative(inst.worldPosition, view.origin);
    f.viewProj = view.relativeViewProjection;
    f.originHigh = view.origin.high.xyz;
    f.originLow = view.origin.low.xyz;
    f.meshMaterial = inst.refs.z;
    f.vegetation = (inst.refs.w & GPU_SCENE_INSTANCE_VEGETATION) != 0u;
    f.windTime = view.origin.high.w;
    f.ditherCloseup = (inst.refs.w & GPU_SCENE_INSTANCE_DITHER_CLOSEUP) != 0u ? 1u : 0u;
    f.skinned = (inst.refs.w & GPU_SCENE_INSTANCE_SKINNED) != 0u ? 1u : 0u;
    return f;
}

GsMeshVertex FetchVertex(uint vertexId,
                         GsInstanceFrame f,
                         GsTaskMeshParams p,
                         bool fastNormal) {
    GsMeshVertex v=(GsMeshVertex)0;
    const uint pb=vertexId*3u, sb=vertexId*4u;
    float3 local=float3(
        asfloat(pc.positions.Get().word[pb]),
        asfloat(pc.positions.Get().word[pb+1u]),
        asfloat(pc.positions.Get().word[pb+2u]));
    uint nword=pc.shading.Get().word[sb+2u];
    uint tword=pc.shading.Get().word[sb+3u];
    // Skinned fetch: swap the bind-pose position/normal/tangent for the
    // frame's DEFORMED words (5/vertex at (vertexId - base) * 5). The
    // instance flag proves the mesh is skinned; skinValid proves the frame
    // actually ran the skinning pass (bind pose otherwise, never a fault).
    // The skin tail rides the PUSH CONSTANT (set at dispatch, after the
    // skinning pass) — not the params buffer, which is baked before skinning.
    if (f.skinned != 0u && pc.skinValid != 0u) {
        const uint d=(vertexId - pc.skinDeformedBase)*5u;
        local=float3(
            asfloat(pc.skinDeformed.Get().word[d+0u]),
            asfloat(pc.skinDeformed.Get().word[d+1u]),
            asfloat(pc.skinDeformed.Get().word[d+2u]));
        nword=pc.skinDeformed.Get().word[d+3u];
        tword=pc.skinDeformed.Get().word[d+4u];
    }
    const uint color=pc.shading.Get().word[sb];
    const uint uv=pc.shading.Get().word[sb+1u];

    float3 relative=f.originRelative
        +f.a*local.x+f.b*local.y+f.c*local.z;
    if (f.vegetation)
        relative = VegetationWind(relative, f.originHigh + f.originLow, f.windTime,
                                  WindWeights(color), length(f.b));
    v.pos=mul(f.viewProj,float4(relative,1.0f));
    v.worldPos=relative+f.originHigh+f.originLow;
    v.cameraRelativePos = relative;
    v.color=float4(color&255u,(color>>8u)&255u,
                   (color>>16u)&255u,(color>>24u)&255u)*(1.0f/255.0f);
    v.uv=float2(f16tof32(uv&65535u),f16tof32(uv>>16u));
    const float3 normal=OctDecodeNormal(nword);
    const float4 tangent=OctDecodeTangent(tword);
    const float3 worldN=abs(f.det)>1e-12f
        ?(f.cx*normal.x+f.cy*normal.y+f.cz*normal.z)/f.det
        :f.a*normal.x+f.b*normal.y+f.c*normal.z;
    const float3 worldT=f.a*tangent.x+f.b*tangent.y+f.c*tangent.z;
    // Rigid-transform elision (opt-in): det == 1 means the instance transform
    // is a pure rotation, so the inverse-transpose and the tangent transform
    // both preserve length and the oct-decode already returned a UNIT vector —
    // the two normalize() are dead math. det is instance-uniform, so this
    // branch is uniform across the meshlet (no divergence).
    const bool rigid = fastNormal && abs(f.det - 1.0f) < 1e-4f;
    v.normal = rigid ? worldN : normalize(worldN);
    v.tangent = float4(rigid ? worldT : normalize(worldT),
                       tangent.w*(f.det<0.0f?-1.0f:1.0f));
    v.lightmapUv=0.0f;
    v.lmChunk=0xffffffffu;
    v.meshMaterial=f.meshMaterial;
    v.ditherCloseup=f.ditherCloseup;
    v.userData=0u;
    v.lightLayerMask=0xffffffffu;
    return v;
}

// GPU-Scene-native debug color (debugMode 1 = meshlet hash hue, mirroring
// GfxRenderer::DebugClusterColor mode 0): stable golden-ratio hash of the
// GLOBAL cluster id -> HSV hue -> RGB. Authored in display space, so the
// caller pre-scales by the debug-view gain (1/kDebugViewExposure) to survive
// the HDR + ACES chain exactly like the direct meshdebug path.
float3 MeshletDebugColor(uint clusterId) {
    uint h = clusterId * 2654435761u;
    h ^= h >> 15u;
    h *= 2246822519u;
    h ^= h >> 13u;
    const float hue = float(h % 1024u) / 1024.0f;
    const float s = 0.85f;
    const float v = 0.95f;
    const float c = v * s;
    const float hh = hue * 6.0f;
    const float x = c * (1.0f - abs(fmod(hh, 2.0f) - 1.0f));
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (hh < 1.0f) { r = c; g = x; }
    else if (hh < 2.0f) { r = x; g = c; }
    else if (hh < 3.0f) { g = c; b = x; }
    else if (hh < 4.0f) { g = x; b = c; }
    else if (hh < 5.0f) { r = x; b = c; }
    else { r = c; b = x; }
    const float m = v - c;
    return float3(r + m, g + m, b + m);
}

// LOD palette (mirrors world_renderer.cpp kLodPalette): green LOD0 -> yellow
// LOD1 -> orange LOD2 -> red LOD3 -> magenta LOD4+. Authored display colors.
float3 LodPaletteColor(uint lod) {
    if (lod == 0u) return float3(0.20f, 0.90f, 0.30f);
    if (lod == 1u) return float3(0.95f, 0.85f, 0.20f);
    if (lod == 2u) return float3(1.00f, 0.55f, 0.15f);
    if (lod == 3u) return float3(1.00f, 0.20f, 0.20f);
    return float3(1.00f, 0.20f, 1.00f);
}

// Cone heat (mirrors GfxRenderer::DebugClusterColor mode 1): cutoff ~1
// (degenerate/wide, never culls) -> red; tight useful cones -> green/cyan.
// Reuses the cluster's baked cone metadata (c.c.w = coneCutoff), no extra
// GPU buffer.
float3 ConeHeatColor(float cutoff) {
    const float t = clamp((cutoff + 1.0f) * 0.5f, 0.0f, 1.0f);
    return float3(t, 1.0f - abs(t - 0.5f), 1.0f - t);
}

// PSO-bin color (debugMode 4): one hue per raster pipeline class, so
// masked alpha-tested surfaces (plants/vegetation, bit 1) are instantly
// distinguishable from opaque single-sided architecture (bit 0/1 clear).
// rasterClass mirrors World::PsoClassFor's low 3 bits: bit0 double-sided,
// bit1 masked, bit2 ProjectLit.
float3 PsoBinColor(uint cls) {
    const float3 palette[8] = {
        float3(0.55f, 0.55f, 0.55f), // 0: opaque single-sided (architecture)
        float3(0.00f, 0.80f, 0.80f), // 1: double-sided
        float3(0.90f, 0.15f, 0.10f), // 2: masked (plants/vegetation)
        float3(1.00f, 0.70f, 0.00f), // 3: double-sided + masked
        float3(0.25f, 0.35f, 0.95f), // 4: ProjectLit opaque
        float3(0.85f, 0.20f, 0.90f), // 5: ProjectLit double-sided
        float3(0.20f, 0.80f, 0.20f), // 6: ProjectLit masked
        float3(1.00f, 0.40f, 0.40f), // 7: ProjectLit double-sided + masked
    };
    return palette[cls & 7u];
}

#ifdef GPU_SCENE_TRIANGLE_BACKFACE
// Per-workgroup scratch of the transformed clip-space xyw, consumed by the
// per-primitive backface test in mainMS. File scope (groupshared is not a
// valid local modifier).
groupshared float3 s_clipXYW[GS_MESH_MAX_VERTS];
#endif

[outputtopology("triangle")]
[numthreads(32,1,1)]
void mainMS(uint3 gid : SV_GroupID,
            uint3 tid : SV_GroupThreadID,
            in payload GsTaskPayload task,
            out vertices GsMeshVertex verts[GS_MESH_MAX_VERTS],
            out indices uint3 tris[GS_MESH_MAX_TRIS],
            out primitives GsMeshPrimitive prims[GS_MESH_MAX_TRIS]) {
    const GsTaskMeshParams p=pc.params.Get();
    bool valid=gid.x<task.surviving && gid.x<GS_TASK_THREADS &&
        task.workSlot<p.workCount && task.workSlot<GS_MAX_WORK;
    GsWorkRow work=(GsWorkRow)0;
    GpuSceneInstance inst=(GpuSceneInstance)0;
    GsCluster c=(GsCluster)0;
    GsIndexedGeometry geo=(GsIndexedGeometry)0;
    // Debug-view flat color (debugMode 1 = per-meshlet hash hue). Authored in
    // display space; pre-scaled by 1/kDebugViewExposure so the HDR + ACES
    // chain reproduces it (the same convention as the direct meshdebug path).
    float4 dbgColor=float4(0.0f,0.0f,0.0f,1.0f);
    if (valid) {
        work=pc.work.Get().rows[task.workSlot];
        valid=work.identity.y!=0u && work.identity.x<p.instanceCount &&
            work.identity.x<GS_MAX_INSTANCES &&
            work.detail.z==pc.rasterClass;
    }
    if (valid) {
        const GpuSceneInstanceRow row=pc.instances.Get().rows[work.identity.x];
        valid=row.identity.y==1u && row.identity.x==work.identity.y;
        if (valid) inst=row.value;
    }
    if (valid) {
        const uint geometryId=work.identity.z;
        valid=geometryId<p.aliasCount && geometryId<GS_MAX_GEO;
        if (valid) {
            const uint geoSlot=p.aliases.Get().slots[geometryId];
            valid=geoSlot<p.geometryCount && geoSlot<GS_MAX_GEO;
            if (valid) {
                geo=p.geometry.Get().rows[geoSlot];
                // Indexed ranges now reflect World::Surface residency.
                // Do not emit meshlets from a tombstoned physical LOD.
                valid=geo.indexCount!=0u;
            }
        }
    }
    if (valid) {
        const uint clusterId=task.clusterIds[gid.x];
        valid=clusterId<p.clusterCount && clusterId<GS_MAX_CLUSTERS;
        if (valid) {
            c=pc.clusters.Get().rows[clusterId];
            if (p.debugMode==1u)
                dbgColor=float4(MeshletDebugColor(clusterId) * 1000.0f, 1.0f);
            else if (p.debugMode==2u)
                dbgColor=float4(LodPaletteColor(work.detail.x) * 1000.0f, 1.0f);
            else if (p.debugMode==3u)
                dbgColor=float4(ConeHeatColor(c.c.w) * 1000.0f, 1.0f);
            else if (p.debugMode==4u)
                dbgColor=float4(PsoBinColor(pc.rasterClass) * 1000.0f, 1.0f);
        }
    }
    // Indexed-meshlet output: unique local vertices (a.w count at a.z) +
    // local triangle ids (a.y count at e.x). Range guards are defense in
    // depth; the producer validates topology before mesh ownership.
    uint vertexCount=valid?c.a.w:0u;
    uint triCount=valid?c.a.y:0u;
    if (vertexCount>GS_MESH_MAX_VERTS || triCount>GS_MESH_MAX_TRIS ||
        c.a.z>p.vertexCapacity || vertexCount>p.vertexCapacity-c.a.z ||
        c.e.x>p.indexWordCapacity/3u || triCount>p.indexWordCapacity/3u-c.e.x) {
        vertexCount=0u;
        triCount=0u;
    }
    SetMeshOutputCounts(vertexCount,triCount);
    if (vertexCount==0u || triCount==0u) return;

    const GsRasterView view=pc.rasterView.Get();
    const GsInstanceFrame frame=MakeInstanceFrame(inst,view);
    const bool fastNormal=(pc.vertexOptFlags & 1u) != 0u;
    const uint vertexBase=c.a.z;
    const uint triBase=c.e.x;
    // The meshlet vertex stream is already heap-global (lifted at cook
    // registration). Indexed raster now uses the World::Surface baseVertex
    // in its physical descriptor; applying that offset again here would
    // corrupt optional task/mesh rendering.
    for (uint v=tid.x;v<vertexCount;v+=GS_MESH_THREADS) {
        const uint globalId=pc.meshletVertices.Get().id[vertexBase+v];
        verts[v]=FetchVertex(globalId,frame,p,fastNormal);
#ifdef GPU_SCENE_TRIANGLE_BACKFACE
        s_clipXYW[v]=verts[v].pos.xyw;
#endif
        if (p.debugMode!=0u)
            verts[v].color=dbgColor;
    }
#ifdef GPU_SCENE_TRIANGLE_BACKFACE
    // Every vertex producer must finish before any triangle reads the scratch.
    // vertexCount/triCount are group-uniform, so every lane reaches this
    // barrier (the early return above is also uniform).
    GroupMemoryBarrierWithGroupSync();
#endif
    // One local triangle per lane (3 packed u8 ids).
    for (uint t=tid.x;t<triCount;t+=GS_MESH_THREADS) {
        const uint packed=pc.meshletTriangles.Get().tri[triBase+t];
        tris[t]=uint3(packed&255u,(packed>>8u)&255u,(packed>>16u)&255u);
        prims[t].cull=false;
#ifdef GPU_SCENE_TRIANGLE_BACKFACE
        // Brute-force per-triangle backface test (opt-in; see
        // docs/gpu_scene_triangle_backface_proposal.md). Only single-sided
        // raster classes (bit 0 == 0) are eligible; two-sided classes never
        // cull. Fail OPEN for near-eye (w <= 0), nonfinite, or degenerate
        // determinants — fixed-function culling stays authoritative there.
        if ((pc.rasterClass & 1u) == 0u) {
            const float3 a=s_clipXYW[tris[t].x];
            const float3 b=s_clipXYW[tris[t].y];
            const float3 c=s_clipXYW[tris[t].z];
            const float area=dot(a, cross(b, c));
            const bool safe=all(isfinite(a)) && all(isfinite(b)) && all(isfinite(c)) &&
                a.z>1e-6f && b.z>1e-6f && c.z>1e-6f &&
                isfinite(area) && abs(area)>1e-12f;
            // Homogeneous screen-space determinant sign: area < 0 is taken as
            // back-facing. UNVERIFIED: the sign (and thus which triangles get
            // culled) depends on the Vulkan viewport Y-flip, the frontFace
            // raster state and the reversed-Z projection, and has NOT been
            // confirmed with a visual GPU A/B. Do not trust `area < 0` as the
            // correct orientation until a pixel-parity comparison (cull on vs
            // off) confirms no geometry disappears. This path stays default-OFF
            // (the base shader always sets cull=false); the .bf variant is a
            // compile-time experiment only.
            prims[t].cull=safe && area<0.0f;
        }
#endif
    }
}

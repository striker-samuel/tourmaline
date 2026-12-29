// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Placement instanced-path vertex shader. Per-tile commands index the
// visible list directly. Batched canopy commands also encode the row
// of the flight's table in the upper bits of firstInstance.
//
//   - INSTANCE FETCH: visible[SV_InstanceID] -> the SOURCE slot ->
//     the 56-byte instance. SV_InstanceID includes the indirect
//     command's firstInstance under SPIR-V, so bin p's draw walks
//     exactly its own visible range [offsets[p], offsets[p]+counts[p])
//     — no degenerate-collapse vertex waste, no per-instance VS test
//     on the hot path.
//   - model matrix is composed per instance: T(position) * RotY(yaw) *
//     S(uniform scale). Scale is always uniform (enforced at
//     generation), so normals rotate without the adjugate. Mirroring
//     never occurs (det = sc^3 > 0), so tangent handedness passes
//     through.
//   - cullFlags & PLACEMENT_CULL_DEBUG_RETEST: the LEGACY conservative
//     frustum re-test (the pre-chain degenerate collapse) kept as a
//     DEBUG compare switch while the chain is validated — the guard
//     factor form, never for production (the production bound is the
//     per-proto cooked sphere in the cull kernel).
//   - placement draws are dynamic: lmChunk none, lightmapUv zero.
//
// Push: 48B tail at byte offset 192 (the main pass' unused prevModel
// scratch — same overlay precedent as FilteredVsPush; different passes,
// no conflict). The 256B scene push stays intact for the fragment
// shader, so all existing fragment shaders work unchanged.
#define PLACEMENT_INSTANCED_PASS
#include "common.hlsli"
#include "vertex_pack.hlsli"
#include "placement_common.hlsli"
#include "placement_cull.hlsli"
#include "placement_batch.hlsli"
#include "gpu_platform.hlsli"
#include "double_float.hlsli"
#include "vegetation_wind.hlsli"
#include "terrain_snow.hlsli"

// VS debug re-test bit (PlacementVsPush.cullFlags): re-run the legacy
// guard-based frustum test and collapse failures (compare switch only).
#define PLACEMENT_CULL_DEBUG_RETEST 8

struct PlacementVsMainPush
{
    // Preserve the scene push bytes this VS does not use (model + frame
    // addresses, 192 bytes); the tail below is what the app pushes at
    // offset 192 (see kPlacementVsPushOffset).
    float4x4 _pad0;
    GPU_PTR_READ(FrameUniforms) frameUniforms;         // 64
    uint2 _pad1;                                       // 72  bLights
    float4 _padL0;                                     // 80  bMats + cascadeBuffer
    uint materialId;                                   // 96  scene-push materialId (textured)
    uint _padL1;                                       // 100 comparisonSamplerId
    uint _padL2;                                       // 104 numCascades
    uint _padL3;                                       // 108 cascadeIndex
    uint2 _padL4;                                      // 112 fpLights
    uint2 _padL5;                                      // 120 fpTileCounts
    float4x4 _pad2;                                    // 128
#ifdef PLACEMENT_MESH
    uint64_t geometry;                                 // 192 shared static meshlet streams
    uint64_t commands;                                 // 200 counted task dispatches
#else
    GPU_PTR_READ(PlacementVisibleBuffer) visible;     // 192
    GPU_PTR_READ(PlacementInstanceBuffer) instances;   // 200
#endif
    GPU_PTR_READ(RenderViewBuffer) renderViews;       // 208
    uint renderViewIndex;  // 216
    uint cullFlags;        // 220 (debug re-test switch; 0 = trust the chain)
    uint64_t ground;       // 224 per-flight tree heights
    uint64_t contacts;     // 232 local snow bed for ground attachments
};

GPU_PUSH(PlacementVsMainPush, pcPV);

struct VSIn
{
    [[vk::location(0)]] float3 position : POSITION;
    [[vk::location(1)]] float4 color : COLOR0;
    [[vk::location(2)]] float2 uv : TEXCOORD0;
    [[vk::location(3)]] uint normalPacked : NORMAL;
    [[vk::location(4)]] uint tangentPacked : TANGENT;
    // No TexCoord1/ChartId (locations 5/6): placement draws are dynamic and
    // never lightmapped (the outputs below carry the unlightmapped
    // sentinel), and StaticLayout no longer binds the second UV
    // channel anyway (lightmaps deprecated — see mesh.h).
    // NOTE: via SPIR-V, SV_InstanceID maps to InstanceIndex, which already
    // includes the indirect command's firstInstance (= the proto bin's
    // offset in the visible list). idx below IS the global visible-list
    // position — the chain's per-bin ranges make each draw walk exactly
    // its own instances (the nonzero-firstInstance contract, pinned by
    // PlacementGpuTests' bin-range identity checks).
    uint instanceID : SV_InstanceID;
};
#ifdef PLACEMENT_MESH
#include "gpu_scene_palette.hlsli"

// No lightmap on instanced placements. In F3 only, carry packed RGB
// in the flat lmChunk varying. Indexed draws keep the no-ID sentinel.
uint PlacementMeshletColor(uint clusterId, uint64_t cluster)
{
    uint mode = (pcPV.cullFlags >> 24u) & 7u;
    [branch] if (!mode)
        return 0xffffffffu;
    float3 color;
    [branch] if (mode == 3u)
        color = ConeHeatColor(vk::RawBufferLoad<float>(cluster + 44u)); // GsCluster.c.w
    else if (mode == 4u)
        color = PsoBinColor((pcPV.cullFlags & 0x80000000u) ? 3u : 1u);
    else
        color = MeshletDebugColor(clusterId);
    uint3 rgb = uint3(round(saturate(color) * 255.f));
    return rgb.x | (rgb.y << 8u) | (rgb.z << 16u);
}

VSIn PlacementMeshVertex(PlacementMeshTable table, uint index)
{
    uint v = vk::RawBufferLoad<uint>(table.vertices + 4ull * index);
    uint4 packed = vk::RawBufferLoad<uint4>(table.shading + 16ull * v);
    uint color = packed.x;
    VSIn input;
    input.position = vk::RawBufferLoad<float3>(table.positions + 12ull * v);
    input.color = float4(color & 255u, (color >> 8u) & 255u,
                         (color >> 16u) & 255u, color >> 24u) * (1.f / 255.f);
    input.uv = f16tof32(uint2(packed.y & 65535u, packed.y >> 16u));
    input.normalPacked = packed.z;
    input.tangentPacked = packed.w;
    input.instanceID = 0;
    return input;
}
#endif

struct VSOut
{
    float4 pos : SV_Position;

    // The shared debug fragment stage consumes all four COLOR0 components.
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(4)]] float4 tangent : TANGENT;
    [[vk::location(5)]] float3 cardOffset : TEXCOORD3;
    [[vk::location(6)]] nointerpolation uint lmChunk : TEXCOORD4;
    // Standard per-draw debug channels (the debug FS family's contract):
    // meshMaterial is the textured placement's scene-push materialId (0 for
    // untextured/baked placement — no material table row); ditherCloseup is
    // always 0 (placement has no closeup dissolve). Emitted here so the
    // shared debug FS modules link with this VS unchanged.
    [[vk::location(7)]] nointerpolation uint meshMaterial : TEXCOORD5;
    [[vk::location(8)]] nointerpolation uint ditherCloseup : TEXCOORD7;
    [[vk::location(9)]] float2 alternateB : TEXCOORD8;
    [[vk::location(10)]] float2 alternateC : TEXCOORD9;
    [[vk::location(11)]] nointerpolation float4 split : TEXCOORD10; // thresholds, atlas grid
    // Placement-identity readout for the placement-only debug views
    // (placement_ecotope_debug / placement_randid_debug): .x = prototype/
    // species index (the ecotope canopy palette), .y = the per-instance
    // stable random id low bits (stableLow). Flat (per-instance), never
    // interpolated. The scene's default.vert does not emit this location,
    // so those views only ever pair with this VS.
    [[vk::location(12)]] nointerpolation uint2 placementId : TEXCOORD11;
};

// Full-sphere octahedral atlas. Mirrors tools/import/raster_impostor.cpp.
// Fold around local Y so a ground observer gets the densest azimuth ring.
float2 CrownTile(float3 dir)
{
    float2 p = dir.xz / max(dot(abs(dir), 1.f.xxx), 1.e-6f);
    if (dir.y < 0.f)
        p = (1.f - abs(p.yx)) * float2(p.x < 0 ? -1 : 1, p.y < 0 ? -1 : 1);
    return saturate(p * .5f + .5f) * 12.f;
}

// Use the captured camera's roll even when the observer passes over
// the pole. Align that basis to the live ray by the shortest rotation.
float3 CrownRight(float2 tile, float3 view, out float ring)
{
    float2 p = tile / 6.f - 1.f;
    float h = 1.f - dot(abs(p), 1.f.xx);
    ring = 6.f * abs(h);
    if (h < 0.f)
        p = (1.f - abs(p.yx)) * float2(p.x < 0 ? -1 : 1, p.y < 0 ? -1 : 1);
    float3 d = normalize(float3(p.x, h, p.y));
    float3 ref = abs(d.y) > .99999f ? float3(0,0,1) : float3(0,1,0);
    float3 right = normalize(cross(ref, d));
    float3 v = cross(d, view);
    float3 t = cross(v, right);
    return right + t + cross(v, t) / (1.f + dot(d, view));
}

float2 AlternateCrown(float2 tile, float2 roll, float2 corner, float2 cell, float2 pages)
{
    float2 rotated = float2(dot(corner, roll), dot(corner, float2(-roll.y,roll.x)));
    return (cell + (tile + .5f + rotated * float2(.5f,-.5f))/13.f) / pages;
}

// Evaluate a single triangle in the local snow grid. All vertices of
// each piece of litter use the same point and plane, even across a
// cell boundary. Discard pieces outside the grid before any data fetch.
float4 SnowContactPlane(uint64_t table, float2 xz, bool footing, out float cover)
{
    cover = 0.f;
    GPU_PTR_READ(RootContacts) bed = GPU_PTR_READ(RootContacts)(table);
    float4 grid = bed.Get().grid;
    float2 pos = (xz-grid.xy)*grid.w;
    float extent = max(abs(pos.x-CONTACT_SIDE*.5f), abs(pos.y-CONTACT_SIDE*.5f));
    float fade = 1.f-smoothstep(.29f,.45f,extent/CONTACT_SIDE);
    [branch] if (fade <= 0.f)
        return 0.f;
    uint2 cell = uint2(pos);
    float2 f = pos - float2(cell);
    bool upper = f.x+f.y > 1.f;
    uint start = cell.y * CONTACT_SIDE + cell.x;
    float a = bed.Get().y[start + (upper ? CONTACT_SIDE + 1u : 0u)];
    float b = bed.Get().y[start + (upper ? CONTACT_SIDE : 1u)];
    float c = bed.Get().y[start + (upper ? 1u : CONTACT_SIDE)];
    if (min(a,min(b,c)) < -1.e19f)
        return 0.f;
    if (footing) {
        float2 sampleAt = clamp(pos / 6.f - .5f, 0.f, float(COVER_SIDE-1u));
        uint2 corner = min(uint2(sampleAt), COVER_SIDE-2u);
        float2 t = sampleAt - float2(corner);
        uint k = corner.y * COVER_SIDE + corner.x;
        cover = lerp(lerp(bed.Get().cover[k], bed.Get().cover[k+1], t.x),
                     lerp(bed.Get().cover[k+COVER_SIDE], bed.Get().cover[k+COVER_SIDE+1], t.x), t.y) * fade;
    }
    float2 dy = float2(b-a,c-a);
    float h = a + dot(upper ? 1.f-f : f,dy);
    return float4(h,dy*(upper ? -grid.w : grid.w),fade);
}

// The task shader resolves the tile and grounded transform once for
// all child meshlets. Indexed instances still use hardware firstInstance.
#ifdef PLACEMENT_MESH
VSOut PlacementVertex(VSIn IN, PlacementRenderInstance inst, uint slot)
#else
VSOut PlacementVertex(VSIn IN)
#endif
{
    VSOut OUT;
    OUT.meshMaterial = pcPV.materialId;
    OUT.ditherCloseup = 0u;
    OUT.alternateB = OUT.alternateC = 0;
    OUT.split = 0;
#ifndef PLACEMENT_MESH
    // Indirect firstInstance is pre-added to SV_InstanceID by hardware:
    // idx is the position inside the GLOBAL visible list — bin p's draw
    // walks exactly [offsets[p], offsets[p] + counts[p]).
    uint idx = IN.instanceID;
    // THE CHAIN FETCH: visible slot -> source instance. No per-instance
    // test on the hot path — the cull kernel already decided (the
    // degenerate-collapse waste of the pre-chain VS is gone).
    uint slot;
    PlacementRenderInstance inst;
    uint64_t roots = pcPV.ground;
    [branch] if (pcPV.cullFlags & PLACEMENT_BATCH_DRAW)
    {
        uint row = idx >> PLACEMENT_ROW_SHIFT;
        ShadowTile tile = GPU_PTR_READ(ShadowTile)(pcPV.ground + uint64_t(row) * PLACEMENT_TILE_BYTES).Get();
        slot = GPU_PTR_READ(BatchIndices)(tile.visible).Get().v[idx & ((1u << PLACEMENT_ROW_SHIFT) - 1)];
        inst = GPU_PTR_READ(PlacementInstanceBuffer)(tile.instances).Get().items[slot & 65535u];
        roots = tile.roots;
    }
    else {
        slot = pcPV.visible.Get().v[idx];
        inst = pcPV.instances.Get().items[slot & 65535u];
    }
    uint source = slot & 65535u;
    inst.position.y = PlacementRootY(roots, source, inst.position.y);
#endif
    float fadeCode = -1.f - float(slot >> 16u);
    OUT.placementId = uint2(inst.prototypeId, inst.stableLow);

    // DEBUG compare switch (PLACEMENT_CULL_DEBUG_RETEST): the legacy
    // guard-based conservative frustum re-test, kept while the chain is
    // validated. Production leaves this OFF (the production bound is
    // the per-proto cooked sphere in the cull kernel).
    if ((pcPV.cullFlags & PLACEMENT_CULL_DEBUG_RETEST) != 0)
    {
        bool culled = false;
        float boundR = 0.8660254f * max(inst.scale.x, max(inst.scale.y, inst.scale.z))
            * 4.0f; // the old guard factor — debug-only
        for (uint p = 0; p < 6; ++p)
        {
            float4 plane = pcPV.renderViews.Get().views[pcPV.renderViewIndex].m_viewPlanes[p];
            if (dot(plane.xyz, inst.position) + plane.w < -boundR)
            {
                culled = true;
                break;
            }
        }
        if (culled)
        {
            OUT.pos = float4(2.0f, 2.0f, 2.0f, 1.0f);
            OUT.color = float4(float3(0.0f, 0.0f, 0.0f), 1.f);
            OUT.uv = float2(0.0f, 0.0f);
            OUT.worldPos = float3(0.0f, 0.0f, 0.0f);
            OUT.normal = float3(0.0f, 1.0f, 0.0f);
            OUT.tangent = float4(1.0f, 0.0f, 0.0f, 1.0f);
            OUT.cardOffset = 0;
            OUT.lmChunk = 0xFFFFFFFFu;
            return OUT;
        }
    }

    float3x3 R = PlacementQuatMatrix(inst.rotation);
    float sx = inst.scale.x; // uniform by construction
    float3 local = mul(R, IN.position * sx);
    bool canopy = (pcPV.cullFlags & 0x80000000u) != 0u;
    // Constant across each primitive, in the exact integer range of float.
    float season = float((inst.customB & 0x1ffffu) | ((inst.prototypeId & 7u) << 17u));
    RenderView view = pcPV.renderViews.Get().views[pcPV.renderViewIndex];
    bool mainView = (view.m_renderViewFlags & RENDERVIEW_FLAG_MAIN_VIEW) != 0u;
#if !defined(PLACEMENT_MESH) || defined(PLACEMENT_CARD_MESH)
#ifndef PLACEMENT_CARD_MESH
    [branch] if ((pcPV.cullFlags & 0x40000000u) != 0u)
#endif
    {
        // UV magnitudes are radius and layout. Red gives the reference
        // width. Green packs the row and three polar insets. BA stores
        // the row's left and right extents (see FitCard in the importer).
        // Recover the pivot even for asymmetrical meshes and off-centre roots.
        float extent = IN.uv.x < 0.f ? IN.color.b : IN.color.a;
        float2 corner = sign(IN.uv) * IN.color.rg;
        if (extent < 1.f)
            corner.y = sign(IN.uv.y) * step(.5f, IN.color.g);
        float radius = abs(IN.uv.x);
        uint page = uint(abs(IN.uv.y) + .5f) - 1u;
        uint2 pages = uint2((page >> 5) & 7u, page >> 8) + 1u;
        uint2 cell = uint2((page & 31u) % pages.x, (page & 31u) / pages.x);
        float3 pivot = IN.position - float3(corner * radius, 0);
        // The signed UV radius is stored at half precision. Never base
        // view selection on a pivot reconstructed separately by each
        // vertex. Near a cell edge the vertices could disagree.
        // Look at the crown from a common point above the planted root.
        float3 centre = inst.position + float3(0, .8f * radius * sx, 0);
        float3 eye = pcPV.frameUniforms.Get().cameraOriginHigh.xyz;
        float3 residual = pcPV.frameUniforms.Get().cameraOriginLow.xyz;
        float3 ray = (eye - centre) + residual;
        if ((view.m_renderViewFlags & RENDERVIEW_FLAG_SHADOW_CASCADE) != 0)
            ray = pcPV.frameUniforms.Get().env.sunDirection.xyz;
        else if (!mainView) {
            // Perspective reflection camera centre, including an oblique near plane.
            float4 origin = mul(view.m_inverseViewProjectionMatrix, float4(0,0,1,0));
            if (abs(origin.w) > 1.e-7f)
                ray = origin.xyz / origin.w - centre;
        }
        float3 n = normalize(ray + float3(0, 0, 1.e-7f));
        float3 localView = mul(n, R);
        float2 address = CrownTile(localView);
        float2 tile = min(floor(address), 11.f);
        // Triangular interpolation. Adjacent cells share the same ordering
        // along their common edge, so no change of random phase at a seam.
        float2 f = smoothstep(.16f, .84f, address - tile);
        OUT.split = float4(min(f.x,f.y), max(f.x,f.y), 13.f * float2(pages));
        float ringA, ringB, ringC;
        float3 localRight = CrownRight(tile, localView, ringA);
        float3 localUp = cross(localView, localRight);
        float3 right = mul(R, localRight);
        float3 up = cross(n, right);
        float2 next = tile + (f.x > f.y ? float2(1,0) : float2(0,1));
        float3 rb = CrownRight(next, localView, ringB);
        float3 rc = CrownRight(tile + 1.f, localView, ringC);
        float2 rollB = float2(dot(rb, localRight), dot(rb, localUp));
        float2 rollC = float2(dot(rc, localRight), dot(rc, localUp));
        // BA = (1,1) leaves a full-width card untouched. For the other rows
        // the cooker uses the widest row of the entire strip as reference.
        // Rotating a point in the unit disk moves it by at most the chord
        // between the two bases. Edge slope <= .46, so multiplying by 1.11
        // bounds the resulting horizontal change (sqrt(1 + .46^2)).
        // Expand every row together to preserve the bound between rows.
        float2 db = rollB - float2(1.f, 0.f);
        float2 dc = rollC - float2(1.f, 0.f);
        float chord2 = max(OUT.split.y > OUT.split.x ? dot(db, db) : 0.f,
                           OUT.split.x > 0.f ? dot(dc, dc) : 0.f);
        float expand = saturate(1.11f * sqrt(chord2) / max(1.f - IN.color.r, 1.e-5f));
        // When looking down the trunk, neighbours can roll arbitrarily.
        // Bound their union by a square around the baked radial support.
        // All vertices must choose the same bound, including shared rows.
        float ring = min(OUT.split.y < 1.f ? ringA : 6.f,
                         min(OUT.split.y > OUT.split.x ? ringB : 6.f, OUT.split.x > 0.f ? ringC : 6.f));
        uint bits = uint(round(255.f * min(IN.color.g, 1.f - IN.color.g)));
        float inset = ring > 4.5f ? (bits >> 4) / 15.f :
                      ring > 3.5f ? ((bits >> 2) & 3u) / 10.f :
                      ring > 2.5f ? (bits & 3u) / 15.f : 0.f;
        float cap = 1.f - inset;
        if (extent < 1.f) {
            corner.x = sign(IN.uv.x) * lerp(extent, 1.f, expand);
            if (cap * cap < lerp(.5f, 1.f, expand))
                corner = float2(sign(IN.uv.x), corner.y) * cap;
        }
        OUT.alternateB = AlternateCrown(next, rollB, corner, cell, pages);
        OUT.alternateC = AlternateCrown(tile + 1.f, rollC, corner, cell, pages);
        float3 shift = (right * corner.x + up * corner.y) * (radius * sx);
        float3 worldOffset = mul(R, pivot * sx) + shift;
        OUT.worldPos = inst.position + worldOffset;
        float3 rel = CameraRelativePoint(inst.position, worldOffset, eye, residual);
        OUT.pos = mainView ? mul(pcPV.frameUniforms.Get().relativeViewProj, float4(rel, 1))
                           : mul(view.m_viewProjectionMatrix, float4(OUT.worldPos, 1));
        OUT.uv = (cell + (tile + .5f + corner * float2(.5f,-.5f)) / 13.f) / pages;
        // Far cards have no lightmap. Pass the local offset to reconstruct
        // the crown centre for shadow reception, independent of camera tilt.
        float reach = radius * sx;
        OUT.color = float4(float3(fadeCode, -reach, season), 1.f);
        // The raster atlas stores signed object-space normals, independent
        // of capture roll. Export the instance's local Y and X axes.
        OUT.normal = mul(R, float3(0,1,0));
        OUT.tangent = float4(mul(R, float3(1,0,0)), 1.f);
        OUT.cardOffset = shift;
        OUT.lmChunk = 0xffffffffu;
        return OUT;
    }
#endif
    // Snow is part of the near and middle prototypes. Its UV stores
    // the local attachment XZ. The wind height (R) is shared by all
    // vertices in one solid. No separate placement bin or shadow draw.
    bool snow = canopy && CrownSnowSolid(IN.color.a, IN.uv.x);
    bool litter = canopy && CrownLitter(IN.color.b,IN.color.a);
    bool footing = snow && IN.color.g == 0.f && IN.color.r == 0.f;
    float3 offset = 0.f;
    [branch] if (snow) {
        float3 pivot = float3(IN.uv.x + 16.f, 48.f * IN.color.r * IN.color.r, IN.uv.y);
        float alpine = AlpineWeight(pcPV.frameUniforms.Get().snowLine, inst.position.y + sx * pivot.y);
        float load = CrownSnowLoad(alpine, IN.color.b);
        [branch] if (load <= 0.f) {
            OUT = (VSOut)0;
            OUT.pos = float4(0.f, 0.f, -1.f, 1.f);
            return OUT;
        }
        // The drift around a trunk settles into the bank as it thaws.
        // Scale the whole solid uniformly and keep its bottom buried.
        offset = (IN.position - pivot) * (footing ? .76f+.24f*load : load);
        if (footing)
            offset.y -= .49f*(1.f-load);
        local = mul(R, (pivot + offset) * sx);
    }
    // The full trunk stays upright. Drape just the rigid root flare down
    // the bank. Compute the shear in world XZ after yaw. Use the same
    // change of basis for depth, light, shadow and reflected views.
    float2 shear = 0.f;
    float vertical = 1.f;
    [branch] if (canopy && IN.position.y < CanopyRootHeight && IN.color.g == 0.f && inst.rootGrade != 0u) {
        float2 grade = f16tof32(uint2(inst.rootGrade & 65535u, inst.rootGrade >> 16));
        float drop = dot(grade, local.xz);
        // Snow at ground level follows both sides of the hillside.
        // Shear the entire drift by the same plane, including its buried
        // rings, to preserve its volume and keep the top facing out.
        float t = saturate((IN.position.y - .18f) / 1.17f);
        float bend = 1.f - t*t*(3.f-2.f*t);
        // Keep the pivot fixed and avoid folding the uphill roots back
        // into the trunk. Cap the offset on very steep faces.
        float delta = clamp(drop, -CanopyRootDrop * sx, 0.f);
        shear = drop < 0.f && drop > -CanopyRootDrop * sx ? bend * grade : 0.f;
        vertical -= delta * (6.f*t*(1.f-t)) / (1.17f * max(sx, 1.e-5f));
        if (footing) {
            vertical = 1.f;
            shear = grade;
            local.y += drop;
        } else {
            local.y += delta * bend;
        }
    }
    float groundCover = 0.f;
    [branch] if (litter || (footing && pcPV.contacts != 0)) {
        // RG is a shared anchor in the prototype for a cone, an entire
        // twig or a small fall of needles. The drift conforms vertex by
        // vertex. Both surfaces stay fixed in wind.
        float2 pivot = IN.color.rg*8.f-4.f;
        float2 at = litter ? mul(R,float3(pivot.x,0.f,pivot.y)*sx).xz : local.xz;
        float4 bed = 0.f;
        [branch] if (pcPV.contacts != 0)
            bed = SnowContactPlane(pcPV.contacts,inst.position.xz+at,footing,groundCover);
        if (litter) {
            float alpine = AlpineWeight(pcPV.frameUniforms.Get().snowLine, inst.position.y);
            float fade = bed.w * smoothstep(.17f,.49f,alpine);
            [branch] if (fade <= 0.f) {
                OUT = (VSOut)0;
                OUT.pos = float4(0.f,0.f,-1.f,1.f);
                return OUT;
            }
            shear = bed.yz;
            local.y += bed.x-inst.position.y + dot(shear,local.xz-at) - .08f*(1.f-fade);
        } else if (bed.w > 0.f) {
            float weight = bed.w * smoothstep(.16f,.50f,AlpineWeight(pcPV.frameUniforms.Get().snowLine, inst.position.y));
            local.y = lerp(local.y,bed.x-inst.position.y+sx*offset.y,weight);
            shear = lerp(shear,bed.yz,weight);
        }
    }
    OUT.worldPos = inst.position + local;
    if (mainView || canopy) {
        float3 eye = pcPV.frameUniforms.Get().cameraOriginHigh.xyz;
        float3 residual = pcPV.frameUniforms.Get().cameraOriginLow.xyz;
        float3 relative = CameraRelativePoint(inst.position, local, eye, residual);
        if (canopy && !litter) {
            relative = VegetationWind(relative, eye + residual, pcPV.frameUniforms.Get().time,
                                      IN.color.rg, sx);
            OUT.worldPos = eye + (relative + residual);
        }
        OUT.pos = mul(pcPV.frameUniforms.Get().relativeViewProj, float4(relative, 1));
    }
    if (!mainView)
        OUT.pos = mul(view.m_viewProjectionMatrix, float4(OUT.worldPos, 1));

    // Per-vertex authored tint (grass dark-root / bright-tip gradient,
    // flowers, stones); the previous hardcoded white discarded it.
    // The green lane enables near-eye coverage only in a camera draw.
    OUT.color = float4(canopy ? float3(fadeCode, mainView ? 1.f : 0.f, season) : IN.color.rgb, 1.f);
    // Green >= 2 identifies solid snow to all three pixel paths.
    // The signed pivot coordinates must never address the foliage atlas.
    // 2/3 are hanging loads, 4/5 are ground drifts.
    OUT.color.g += footing ? 4.f : snow ? 2.f : 0.f;
    if (footing)
        OUT.color.b = groundCover;
    OUT.uv = snow ? float2(.0625f, .25f) : IN.uv;
    // Half-alpha with B=17 marks needle beds carrying solid loads.
    // The full mesh has no billboard shift. Reuse its first component.
    bool carrier = canopy && all(round(IN.color.ba * 255.f) == float2(17.f,128.f));
    OUT.cardOffset = snow ? mul(R,offset) : float3(litter ? -1.f : carrier ? 1.f : 0.f,0.f,0.f);
    OUT.lmChunk = 0xFFFFFFFFu;

    float3 normal = OctDecodeNormal(IN.normalPacked);
    float4 tangent = OctDecodeTangent(IN.tangentPacked);

    // Apply the root Jacobian to the tangent and its cofactor to the
    // normal. The determinant stays positive, preserving handedness.
    float3 N = mul(R, normal);
    float3 T = mul(R, tangent.xyz);
    N.xz = vertical * N.xz - shear * N.y;
    T.y = vertical * T.y + dot(shear, T.xz);
    OUT.normal = normalize(N);
    OUT.tangent = float4(normalize(T), tangent.w);

    return OUT;
}

#ifndef PLACEMENT_MESH
VSOut mainVS(VSIn IN)
{
    return PlacementVertex(IN);
}
#endif

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One task workgroup covers up to 32 adjacent cooked meshlets of one
// surviving instance. Both sides of an LOD transition keep their fade.
#define PLACEMENT_MESH
#include "gpu_simd.hlsli"
#include "placement_instanced.vert.hlsl"
#include "gfxfilter.hlsli"
#define PLACEMENT_BATCH
#include "placement_hiz.hlsli"

groupshared PlacementTaskPayload payloadOut;

[numthreads(32, 1, 1)]
void mainAS(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex,
            [[vk::builtin("DrawIndex")]] uint draw : SV_DrawID)
{
    PlacementTaskCommand dispatch =
        GPU_PTR_READ(PlacementTaskCommand)(pcPV.commands + 32u * draw).Get();
    const uint idx = dispatch.firstInstance + gid.y;
    uint cluster = gid.x * 32u + lane;
    uint row = idx >> PLACEMENT_ROW_SHIFT;
    ShadowTile tile = GPU_PTR_READ(ShadowTile)(pcPV.ground + uint64_t(row) * PLACEMENT_TILE_BYTES).Get();
    uint slot = GPU_PTR_READ(BatchIndices)(tile.visible).Get().v[idx & ((1u << PLACEMENT_ROW_SHIFT) - 1)];
    PlacementRenderInstance inst = GPU_PTR_READ(PlacementInstanceBuffer)(tile.instances).Get().items[slot & 65535u];
    inst.position.y = PlacementRootY(tile.roots, slot & 65535u, inst.position.y);
    bool keep = cluster < dispatch.count;
    const uint tier = dispatch.tierAndPermanent & 3u;
    // In a bare draw the mesh shader discards every attachment, even in
    // mixed meshlets. Otherwise cull only the verified permanent prefix.
    const bool canopy = (pcPV.cullFlags & 0x80000000u) != 0u;
    const bool permanent = !canopy || tier == 0u || cluster < (dispatch.tierAndPermanent >> 2u);
    cluster += dispatch.firstCluster;
    if (keep) {
        PlacementMeshTable table = GPU_PTR_READ(PlacementMeshTable)(pcPV.geometry).Get();
        uint64_t address = table.clusters;
        float4 sphere = vk::RawBufferLoad<float4>(address + 80ull * cluster + 16u);
        // The root flare bends by a bounded amount. Ground contacts and
        // snow can snap to terrain, so leave seasonal tiers untouched.
        if (permanent && sphere.w > 0.f) {
            float padding = canopy ? PermanentCanopyPadding(sphere.y, sphere.w) : 0.f;
            sphere.w += padding + .05f / max(inst.scale.x, .001f);
            PlacementProtoRow bound = (PlacementProtoRow)0;
            bound.bounds = sphere;
            sphere.xyz = mul(PlacementQuatMatrix(inst.rotation), sphere.xyz);
            keep = PlacementSphereVisible(pcPV.renderViews, pcPV.renderViewIndex,
                PLACEMENT_CULL_FRUSTUM, sphere, 0.f, 0.f.xxx, inst.position, inst.scale);
            // Only the main camera supplies a current terrain depth pyramid.
            if (keep && table.hizInfo != 0u)
                keep = !PlacementOccluded(pcPV.renderViews, pcPV.renderViewIndex, table.eye,
                    table.hizInfo, GPU_PTR_READ(HzbBuffer)(table.hiz), bound, inst);
            // Shadow cascades include off-camera casters. Clip only to
            // the same swept receiver hull as the tile pass, never to the
            // camera. The mirror occupies the slice after the cascades.
            if (keep && dispatch.slice < table.cascades) {
                uint64_t hull = table.receivers + dispatch.slice * 208u;
                uint count = min(12u, vk::RawBufferLoad<uint>(hull + 192u));
                float3 relative = (inst.position - table.eye) + sphere.xyz * inst.scale.x;
                [loop] for (uint j = 0; j < count; ++j) {
                    float4 plane = vk::RawBufferLoad<float4>(hull + j * 16u);
                    if (dot(plane.xyz, relative) + plane.w < -sphere.w * inst.scale.x) {
                        keep = false;
                        break;
                    }
                }
            }
        }
    }
    const uint survivors = gpu::GroupBallot32<32>(lane, keep);
    const gpu::SpanSum<uint> selected = gpu::MaskSelect32(survivors, lane);
    if (!lane) {
        payloadOut.inst = inst;
        payloadOut.slot = slot;
        payloadOut.tier = tier;
    }
    if (keep)
        payloadOut.clusters[selected.prefix] = cluster;
    GroupMemoryBarrierWithGroupSync();
    DispatchMesh(selected.total, 1, 1, payloadOut);
}

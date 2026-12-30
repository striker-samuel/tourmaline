// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define PLACEMENT_MESH
#define PLACEMENT_CARD_MESH
#include "placement_instanced.vert.hlsl"

// Gather 32 trees of one species from a single compacted tile bin.
// Each mesh group emits as many complete fitted cards as will fit.
groupshared PlacementCardPayload payloadOut;

[numthreads(32, 1, 1)]
void mainAS(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex,
            [[vk::builtin("DrawIndex")]] uint draw : SV_DrawID)
{
    PlacementTaskCommand dispatch =
        GPU_PTR_READ(PlacementTaskCommand)(pcPV.commands + 32u * draw).Get();
    const uint count = min(32u, dispatch.count - gid.x * 32u);
    PlacementMeshTable table = GPU_PTR_READ(PlacementMeshTable)(pcPV.geometry).Get();
    uint4 header = vk::RawBufferLoad<uint4>(table.clusters + 80ull * dispatch.firstCluster);
    // Verified nonempty and bounded by ResolvePlacementCardCluster.
    uint width = min(64u / header.w, 128u / header.y);
    if (!lane) {
        payloadOut.cluster = dispatch.firstCluster;
        payloadOut.count = count;
        payloadOut.width = width;
    }
    if (lane < count) {
        uint idx = dispatch.firstInstance + gid.x * 32u + lane;
        uint row = idx >> PLACEMENT_ROW_SHIFT;
        ShadowTile tile = GPU_PTR_READ(ShadowTile)(pcPV.ground + uint64_t(row) * PLACEMENT_TILE_BYTES).Get();
        uint slot = GPU_PTR_READ(BatchIndices)(tile.visible).Get().v[idx & ((1u << PLACEMENT_ROW_SHIFT) - 1)];
        PlacementRenderInstance inst = GPU_PTR_READ(PlacementInstanceBuffer)(tile.instances).Get().items[slot & 65535u];
        inst.position.y = PlacementRootY(tile.roots, slot & 65535u, inst.position.y);
        payloadOut.slots[lane] = slot;
        payloadOut.instances[lane] = inst;
    }
    GroupMemoryBarrierWithGroupSync();
    DispatchMesh((count + width - 1u) / width, 1u, 1u, payloadOut);
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Mirrors PlacementWorldRuntime::ShadowTile (80 bytes).
struct ShadowTile {
    uint64_t instances, count, visible, indirect, alive, roots;
    float4 canopyBounds;
    float2 heightRange;
    uint64_t resolvedRange;
};

// 20 low bits cover five slices of up to 2 * 65536 visible indices.
// The high bits address a row in the same flight's resident table.
#define PLACEMENT_TILE_BYTES 80u
#define PLACEMENT_ROW_SHIFT 20u
#define PLACEMENT_BATCH_BINS 24u
#define PLACEMENT_BATCH_ROWS 512u
#define PLACEMENT_BATCH_DRAW 0x20000000u
struct BatchIndices { uint v[10 * PLACEMENT_MAX_TILE_INSTANCES]; };
struct BatchCommands { PlacementIndirectCmd c[5 * PLACEMENT_BATCH_BINS]; };

// Addresses of existing GPU Scene geometry, followed by two solid LODs
// per species. The seasonal prefix lengths are in original index units.
struct PlacementMeshRange {
    uint first, count, permanent, sheltered;
    uint winter, bareEnd, shelteredEnd, winterEnd;
};
struct PlacementMeshTable {
    uint64_t positions, shading, clusters, vertices, triangles, receivers;
    float3 eye;
    uint cascades;
    uint64_t hiz;
    uint hizInfo, cardCount;
    PlacementMeshRange ranges[16];
    uint cardClusters[8];
};
struct PlacementTaskCommand {
    uint x, y, z; // DrawMeshTasksIndirect
    uint firstInstance, firstCluster;
    uint count, tierAndPermanent, slice; // tier in bits 0..1, bareEnd in 2..31
};
struct PlacementTaskPayload {
    PlacementRenderInstance inst;
    uint slot, tier;
    uint clusters[32];
};

#ifdef PLACEMENT_CARD_MESH
struct PlacementCardPayload {
    PlacementRenderInstance instances[32];
    uint slots[32];
    uint cluster, count, width;
};
#endif

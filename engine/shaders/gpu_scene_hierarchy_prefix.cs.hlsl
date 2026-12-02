// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Exclusive prefix scan over the per-placement visible counts (output of
// gpu_scene_hierarchy_cull). One workgroup handles up to kHierarchyMaxPlaces
// placements with a Hillis-Steele scan; the result is each placement's output
// offset into the compacted expanded-instance stream.
#include "gpu_platform.hlsli"

#define kHierarchyMaxPlaces 1024u

struct GpuScenePlacementCounts {
    uint values[kHierarchyMaxPlaces];
};
struct GpuScenePlacementOffsets {
    uint values[kHierarchyMaxPlaces];
};

struct GpuSceneHierarchyPrefixPush {
    GPU_PTR_READ(GpuScenePlacementCounts) counts;
    GPU_PTR_WRITE(GpuScenePlacementOffsets) offsets;
    uint4 info; // x placementCount, y totalVisible (out), z/w reserved
};
GPU_PUSH(GpuSceneHierarchyPrefixPush, pcS);

groupshared uint g_scan[kHierarchyMaxPlaces];

[numthreads(kHierarchyMaxPlaces, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint i = tid.x;
    const uint n = pcS.info.x;
    g_scan[i] = (i < n) ? pcS.counts.Get().values[i] : 0u;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 1u; s < kHierarchyMaxPlaces; s <<= 1u) {
        const uint v = (i >= s) ? g_scan[i - s] : 0u;
        GroupMemoryBarrierWithGroupSync();
        g_scan[i] += v;
        GroupMemoryBarrierWithGroupSync();
    }
    // Exclusive prefix: element i's output offset is the sum of counts[0..i-1].
    if (i < n)
        pcS.offsets.Get().values[i] = g_scan[i] - pcS.counts.Get().values[i];
    if (i == 0u)
        pcS.offsets.Get().values[n] = g_scan[n - 1u]; // total (stored one past the end)
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// P1 leaf work queue (#372): compact ACTIVE leaves (view mask != 0) from the
// per-leaf mask produced by gpu_scene_leaf_classify.cs.hlsl into a bounded
// work list. Each entry carries the leaf's stable instance range ONCE, so the
// fused instance pass reads the leaf table here and never re-expands millions
// of instances into per-view candidate arrays.
//
// Compaction is BLOCK-AGGREGATED, not per-draw global atomics: each workgroup
// computes a block-level exclusive prefix of its active leaves, reserves a
// contiguous output range with one InterlockedAdd, and scatters its surviving
// leaves. A global prefix over millions of instances is thereby a prefix over
// far fewer workgroups.
#include "gpu_simd.hlsli"
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define LEAF_COMPACT_BLOCK 256u

struct GpuSceneLeafMasks {
    uint masks[GpuSceneMaxSlots];
};
// One entry per ACTIVE leaf: leaf identity + its instance range + view mask.
struct GpuLeafWorkEntry {
    uint4 value; // x leafIndex, y viewMask, z firstMember, w memberCount
};
struct GpuLeafWorkQueue {
    GpuLeafWorkEntry entries[GpuSceneMaxSlots];
};
// Single device counter: the GPU-written active-leaf count (read by the next
// stage's dispatch-indirect; never read back to the CPU on a normal frame).
struct GpuLeafCounters {
    uint activeLeafCount;
    uint3 reserved;
};

struct GpuLeafCompactPush {
    GPU_PTR_READ(GpuSceneLeaves) leaves;
    GPU_PTR_READ(GpuSceneLeafMasks) masks;
    GPU_PTR_WRITE(GpuLeafWorkQueue) queue;
    GPU_PTR_WRITE(GpuLeafCounters) counters;
    uint4 counts; // x leafCount, y/w reserved, z zero counters (1 = reset)
};
GPU_PUSH(GpuLeafCompactPush, pcS);

groupshared uint s_blockBase;

[numthreads(LEAF_COMPACT_BLOCK, 1, 1)]
void mainCS(uint3 tid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    // The local index resets once per workgroup. Leaf IDs determine
    // ownership, so queue order between waves and groups is immaterial.
    // No in-shader counter reset: the classify stage (the dispatch before
    // this one) zeroes the counter, and the EmitGlobalMemoryBarrier between
    // the two dispatches orders that reset ahead of these InterlockedAdds.

    const uint leafIndex = gid.x * LEAF_COMPACT_BLOCK + tid.x;
    uint mask = 0u;
    if (leafIndex < pcS.counts.x && leafIndex < GpuSceneMaxSlots) {
        mask = pcS.masks.Get().masks[leafIndex];
    }
    // Count only rows we can emit. No lane may exit before the barriers.
    GpuSceneLeaf leaf = (GpuSceneLeaf)0;
    bool active = false;
    if (mask != 0u)
        active = gpu::TryLoadLive(pcS.leaves, pcS.counts.x, leafIndex, leaf);

    const gpu::SpanSum<uint> block = gpu::UnorderedGroupSelect(tid.x, active);
    if (tid.x == 0u) {
        uint base = 0u;
        if (block.total != 0u)
            InterlockedAdd(pcS.counters.Get().activeLeafCount, block.total, base);
        s_blockBase = base;
    }
    GroupMemoryBarrierWithGroupSync();
    if (!active)
        return;
    const uint outIndex = s_blockBase + block.prefix;
    if (outIndex >= GpuSceneMaxSlots)
        return;
    GpuLeafWorkEntry entry;
    entry.value = uint4(leafIndex, mask, leaf.range.x, leaf.range.y);
    pcS.queue.Get().entries[outIndex] = entry;
}

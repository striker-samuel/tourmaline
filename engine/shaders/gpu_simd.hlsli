// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// HLSL 2021. Every participating lane calls the collective. Supply zero or
// false for unused inputs. No shader requests a particular subgroup size.
#include "gpu_simd_mask.hlsli"

namespace gpu {
template<typename T>
SpanSum<T> WaveScan(T amount) {
    SpanSum<T> span;
    span.prefix = WavePrefixSum(amount);
    span.total = WaveActiveSum(amount);
    return span;
}

SpanSum<uint> WaveSelect(bool selected) {
    SpanSum<uint> span;
    span.prefix = WavePrefixCountBits(selected);
    span.total = WaveActiveCountBits(selected);
    return span;
}

// Workgroup operations require uniform control flow, a unique linear
// SV_GroupIndex per thread, and a group barrier before reusing scratch.
namespace detail {
groupshared uint selectedCount;
groupshared uint logicalBits;
}

// Each wave reserves one range in shared memory. Waves can arrive in any
// order. Use this only for work queues where the records carry their IDs.
SpanSum<uint> UnorderedGroupSelect(uint local, bool selected) {
    if (local == 0u)
        detail::selectedCount = 0u;
    GroupMemoryBarrierWithGroupSync();
    SpanSum<uint> span = WaveSelect(selected);
    uint base = 0u;
    if (WaveIsFirstLane() && span.total != 0u)
        InterlockedAdd(detail::selectedCount, span.total, base);
    span.prefix += WaveReadLaneFirst(base);
    GroupMemoryBarrierWithGroupSync();
    span.total = detail::selectedCount;
    return span;
}

// A fixed-size logical mask (1..32 workgroup threads). Bit i belongs to
// thread i, including when a group spans waves or uses nonconsecutive lanes.
// GroupSize must equal the actual number of threads in the workgroup.
template<uint GroupSize>
uint GroupBallot32(uint local, bool selected) {
    if (GroupSize == 0u || GroupSize > 32u)
        return 0u;
    // A wave can contain all GroupSize matching threads only if it is the
    // sole wave in this group. Otherwise every wave takes the shared path.
    if (CanUseWaveBallot32<GroupSize>(WaveActiveCountBits(local == WaveGetLaneIndex())))
        return WaveActiveBallot(selected).x;

    if (local == 0u)
        detail::logicalBits = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (selected)
        InterlockedOr(detail::logicalBits, LogicalBit32(local));
    GroupMemoryBarrierWithGroupSync();
    return detail::logicalBits;
}

} // namespace gpu

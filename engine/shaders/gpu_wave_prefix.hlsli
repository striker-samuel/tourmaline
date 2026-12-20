// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#ifdef __cplusplus
#include <cstdint>
namespace tour {
#endif
namespace gpu {
#ifdef __cplusplus
using uint = std::uint32_t;
#endif

// Largest power of two dividing this wave's active population. The
// minimum over the group divides every wave start, even for sparse waves.
inline uint WaveAlignment(uint active) {
    return active & (0u - active);
}

template<typename Scratch>
uint PrecedingWaveSum(Scratch data, uint begin, uint stride) {
    uint sum = 0u;
    for (uint i = 0u; i < begin; i += stride) sum += data.Load(i);
    return sum;
}

#ifndef __cplusplus
namespace detail {
groupshared uint assigned;
groupshared uint alignment;
}

struct WavePrefix {
    uint index;
    uint exclusive;
    uint inclusive;
};

// All workgroup lanes participate. Each active wave reserves a contiguous
// slice BEFORE loading the input. The output follows the same logical
// indices, so the order in which the waves reserve space is immaterial.
// Scratch holds one word per thread. Synchronize before reusing it.
template<typename Source, typename Scratch>
WavePrefix OrderedWaveScan(uint local, Source src, Scratch data) {
    if (local == 0u) {
        detail::assigned = 0u;
        detail::alignment = 0xffffffffu;
    }
    GroupMemoryBarrierWithGroupSync();
    uint rank = WavePrefixCountBits(true);
    uint active = WaveActiveCountBits(true);
    uint start = 0u;
    if (rank == 0u) {
        InterlockedAdd(detail::assigned, active, start);
        InterlockedMin(detail::alignment, WaveAlignment(active));
    }
    start = WaveReadLaneFirst(start);
    WavePrefix result;
    result.index = start + rank;
    uint value = src.Load(result.index);
    uint partial = WavePrefixSum(value);
    uint total = WaveActiveSum(value);
    data.Store(result.index, rank == 0u ? total : 0u);
    GroupMemoryBarrierWithGroupSync();
    result.exclusive = PrecedingWaveSum(data, start, detail::alignment) + partial;
    result.inclusive = result.exclusive + value;
    return result;
}
#endif
} // namespace gpu
#ifdef __cplusplus
} // namespace tour
#endif

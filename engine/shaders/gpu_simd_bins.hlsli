// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "gpu_simd.hlsli"

// Define GPU_SIMD_GROUP_SIZE and GPU_SIMD_BIN_COUNT before including.
// Scratch is specialized per entry point. One bit per logical thread per
// bin preserves input order without relying on subgroup numbering.
namespace gpu {
namespace detail {
static const uint wordsPerBin = (GPU_SIMD_GROUP_SIZE + 31u) / 32u;
groupshared uint binWords[GPU_SIMD_BIN_COUNT * wordsPerBin];
}

// Call uniformly once per group. Out-of-range bin IDs cast no vote.
void BuildBins(uint local, uint bin) {
    for (uint i = local; i < GPU_SIMD_BIN_COUNT * detail::wordsPerBin; i += GPU_SIMD_GROUP_SIZE)
        detail::binWords[i] = 0u;
    GroupMemoryBarrierWithGroupSync();

    const bool valid = bin < GPU_SIMD_BIN_COUNT;
    const uint first = WaveReadLaneFirst(local);
    const uint lane = WaveGetLaneIndex();
    const uint matches = WaveActiveCountBits(local == first + lane);
    const uint word = BinWord<GPU_SIMD_GROUP_SIZE>(bin, local);
    if (OwnsWholeWords(first, WaveGetLaneCount(), matches)) {
        // A complete aligned wave exclusively owns its logical words.
        // Narrow the ballot by all bits of the key, then elect one writer
        // per occupied (bin, word). No other wave can address that word.
        uint4 peers = WaveActiveBallot(valid);
        [unroll]
        for (uint bit = 1u; bit < GPU_SIMD_BIN_COUNT; bit <<= 1u) {
            const bool set = (bin & bit) != 0u;
            const uint4 mask = WaveActiveBallot(set);
            peers &= set ? mask : ~mask;
        }
        const uint bits = peers[lane >> 5u];
        if (valid && MaskSelect32(bits, local & 31u).prefix == 0u)
            detail::binWords[word] = bits;
    } else if (valid) {
        // Smaller, incomplete or permuted waves may share a word. OR makes
        // publication independent of scheduling. The rank stays deterministic.
        InterlockedOr(detail::binWords[word], LogicalBit32(local & 31u));
    }
    GroupMemoryBarrierWithGroupSync();
}

uint BinCount(uint bin) {
    uint count = 0u;
    [unroll]
    for (uint w = 0u; w < detail::wordsPerBin; ++w)
        count += countbits(detail::binWords[bin * detail::wordsPerBin + w]);
    return count;
}

// Query only selected threads after BuildBins, before reusing scratch.
uint BinRank(uint local, uint bin) {
    const uint word = BinWord<GPU_SIMD_GROUP_SIZE>(bin, local);
    uint rank = MaskSelect32(detail::binWords[word], local & 31u).prefix;
    for (uint w = bin * detail::wordsPerBin; w < word; ++w)
        rank += countbits(detail::binWords[w]);
    return rank;
}
} // namespace gpu

#undef GPU_SIMD_BIN_COUNT
#undef GPU_SIMD_GROUP_SIZE

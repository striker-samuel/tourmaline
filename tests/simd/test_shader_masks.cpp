// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Compile the actual shader's pure mask functions. The test provides only
// HLSL scalar spellings. Wave assignment and the ballot are modeled below.
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>

namespace {
using uint = uint32_t;
uint countbits(uint v) { return std::popcount(v); }
#include "../../engine/shaders/gpu_simd_mask.hlsli"

void CheckGroup(uint width, bool shuffled, uint visible, uint previous) {
    constexpr uint groupSize = 32;
    uint result = 0;
    for (uint start = 0; start < groupSize; start += width) {
        uint matching = 0, ballot = 0, shared = 0;
        for (uint lane = 0; lane < width && start + lane < groupSize; ++lane) {
            const uint local = shuffled ? ((start + lane) * 13 + 7) % groupSize : start + lane;
            matching += local == lane;
            if ((visible >> local) & 1u) {
                ballot |= 1u << lane;
                shared |= gpu::LogicalBit32(local);
            }
        }
        const bool direct = gpu::CanUseWaveBallot32<groupSize>(matching);
        if (direct != (width >= groupSize && !shuffled))
            std::abort();
        result |= direct ? ballot : shared;
    }
    if (result != visible)
        std::abort();

    // Temporal history receives every survivor. Only new survivors dispatch
    // in the remainder phase. Compare each shader rank with serial emission.
    const uint remainder = result & ~previous;
    uint emitted = 0;
    for (uint i = 0; i < groupSize; ++i) {
        const auto span = gpu::MaskSelect32(remainder, i);
        if (span.prefix != emitted || span.total != countbits(visible & ~previous))
            std::abort();
        emitted += (remainder >> i) & 1u;
    }
}

// Exercise all four 32-bit words of a wave ballot, masks sharing a word,
// padding lanes, and the high bucket bit. Compare to a serial stable rank.
template <uint Bins>
void CheckBins(uint width, bool shuffled, uint count) {
    constexpr uint group = 256;
    std::array<uint, group> keys{};
    std::array<uint, Bins * 8> words{};
    std::array<uint, Bins> next{};
    for (uint i = 0; i < group; ++i)
        keys[i] = i < count && i % 19 != 0 ? (i * 3 + i / 5) % Bins : UINT32_MAX;
    for (uint start = 0; start < group; start += width) {
        const auto logical = [&](uint lane) {
            const uint i = start + lane;
            return shuffled ? (i * 13 + 7) % group : i;
        };
        uint matching = 0;
        for (uint lane = 0; lane < width; ++lane)
            matching += logical(lane) == logical(0) + lane;
        const bool direct = gpu::OwnsWholeWords(logical(0), width, matching);
        if (direct != (!shuffled && width >= 32))
            std::abort();
        for (uint lane = 0; lane < width; ++lane) {
            const uint i = logical(lane);
            const uint bin = keys[i];
            if (bin >= Bins)
                continue;
            uint& dst = words.at(gpu::BinWord<group>(bin, i));
            if (!direct) {
                dst |= gpu::LogicalBit32(i % 32);
                continue;
            }
            uint votes = 0;
            for (uint j = 0; j < 32; ++j)
                if (keys[logical((lane / 32) * 32 + j)] == bin)
                    votes |= 1u << j;
            if (gpu::MaskSelect32(votes, i % 32).prefix == 0) {
                if (dst != 0)
                    std::abort();
                dst = votes;
            }
        }
    }
    for (uint i = 0; i < group; ++i) {
        const uint bin = keys[i];
        if (bin >= Bins)
            continue;
        const uint word = gpu::BinWord<group>(bin, i);
        uint rank = gpu::MaskSelect32(words.at(word), i % 32).prefix;
        for (uint j = 8 * bin; j < word; ++j)
            rank += countbits(words[j]);
        if (rank != next[bin]++)
            std::abort();
    }
    for (uint b = 0; b < Bins; ++b) {
        uint total = 0;
        for (uint w = 0; w < 8; ++w)
            total += countbits(words[8 * b + w]);
        if (total != next[b])
            std::abort();
    }
}

} // namespace

void CheckShaderMasks() {
    for (uint width = 4; width <= 128; width *= 2) {
        for (bool shuffled : {false, true}) {
            for (uint n : {0u, 1u, 31u, 65u, 201u, 256u}) {
                CheckBins<1>(width, shuffled, n);
                CheckBins<4>(width, shuffled, n);
                CheckBins<128>(width, shuffled, n);
            }
        }
        for (uint mask : {0u, 1u, 0x80000000u, 0x80010003u, 0xaaaaaaaau, 0xffffffffu}) {
            CheckGroup(width, false, mask, 0u);
            CheckGroup(width, true, mask, 0x80100401u);
        }
    }
}

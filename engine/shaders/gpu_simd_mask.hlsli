// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Pure mask arithmetic. Also compiled by the standalone C++ contract tests.
namespace gpu {
template<typename T> struct SpanSum {
    T prefix; // exclusive
    T total;
};

// This shortcut is legal only when all logical IDs in the entire group
// coincide with the corresponding physical lane IDs in a single wave.
template<uint GroupSize>
bool CanUseWaveBallot32(uint matchingLanes) {
    return GroupSize > 0u && GroupSize <= 32u && matchingLanes == GroupSize;
}

// 'local' is a logical thread index, independent of the physical wave size.
uint LogicalBit32(uint local) {
    return 1u << local;
}

SpanSum<uint> MaskSelect32(uint bits, uint local) {
    SpanSum<uint> span;
    span.prefix = countbits(bits & (LogicalBit32(local) - 1u));
    span.total = countbits(bits);
    return span;
}
bool OwnsWholeWords(uint first, uint width, uint matchingLanes) {
    return width >= 32u && width <= 128u && (width & 31u) == 0u &&
           (first & 31u) == 0u && matchingLanes == width;
}

template<uint GroupSize>
uint BinWord(uint bin, uint local) {
    return bin * ((GroupSize + 31u) / 32u) + (local >> 5u);
}
} // namespace gpu

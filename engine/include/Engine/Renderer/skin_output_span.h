// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>

namespace tour {
// All draw paths use one global vertex ID minus one base, including indirect
// task/mesh draws. Cover every skinned page before publishing that address.
// A sparse scene outside the shader's addressable span stays in bind pose.
struct SkinOutputSpan {
    // gfxskinning.cs.hlsl declares 64 Mi words, five words per vertex.
    static constexpr uint64_t Stride = 5 * sizeof(uint32_t);
    static constexpr uint64_t MaxWords = 64ull * 1024 * 1024;
    uint32_t first = UINT32_MAX;
    uint32_t end = 0;
    uint32_t pages = 0;

    bool Include(uint32_t base, uint64_t bytes) {
        if (bytes == 0 || bytes % Stride != 0 || bytes > MaxWords * sizeof(uint32_t))
            return false;
        const uint64_t nextEnd = std::max<uint64_t>(end, base + bytes / Stride);
        const uint32_t nextFirst = std::min(first, base);
        if (nextEnd > UINT32_MAX || (nextEnd - nextFirst) * 5 > MaxWords)
            return false;
        first = nextFirst;
        end = uint32_t(nextEnd);
        ++pages;
        return true;
    }
    uint64_t HalfBytes() const {
        return pages ? uint64_t(end - first) * Stride : 0;
    }
    bool HistoryMatches(const SkinOutputSpan& last) const {
        return pages && first == last.first && end == last.end && pages == last.pages;
    }
};
} // namespace tour

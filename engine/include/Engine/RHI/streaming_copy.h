// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>

namespace smvk {

// Budget is shared by all retargets in a frame. A queue can require
// whole mip levels or several block rows per copy. Allow one indivisible
// unit in an empty frame so even a very small budget makes progress.
struct StreamingCopyBudget {
    uint64_t limit = 0;
    uint64_t remaining = 0;

    uint32_t rows(uint64_t rowBytes, uint32_t count, uint32_t granularity) const {
        if (!remaining || !rowBytes || !count)
            return 0;
        const uint64_t fit = remaining / rowBytes;
        if (fit >= count)
            return count;
        const uint32_t unit = granularity ? std::min(granularity, count) : count;
        if (fit < unit)
            return remaining == limit ? unit : 0;
        return static_cast<uint32_t>(fit / unit) * unit;
    }

    void charge(uint64_t bytes) {
        remaining -= std::min(remaining, bytes);
    }
};

} // namespace smvk

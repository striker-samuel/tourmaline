// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace smvk::detail {

// Scratch offsets are relative to the aligned base. Independent builds
// within a single command must never overlap. Reset only after a barrier.
struct BlasBuildBatch {
    static constexpr uint32_t MaxBuilds = 128;
    uint64_t capacity, alignment;
    uint64_t used = 0;
    uint32_t count = 0;

    bool append(uint64_t bytes, uint64_t& offset) {
        if (count == MaxBuilds || !alignment || bytes > capacity - used)
            return false;
        const uint64_t pad = (alignment - used % alignment) % alignment;
        if (pad > capacity - used - bytes)
            return false;
        offset = used + pad;
        used = offset + bytes;
        ++count;
        return true;
    }

    void reset() {
        used = 0;
        count = 0;
    }
};

} // namespace smvk::detail

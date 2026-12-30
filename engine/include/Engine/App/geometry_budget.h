// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace tour {

// --geometry-budget-mb sizes three static buffers together. The environment
// stress pin instead caps a working set within the existing buffers. Never
// interpret the aggregate CLI value as the size of one vertex stream.
struct GeometryBudget {
    enum class Source { Automatic, Environment, CommandLine };
    Source source = Source::Automatic;
    uint32_t mib = 0;
    bool coarseOnly = false;
    std::optional<uint32_t> idleFrames;

    const char* SourceName() const {
        switch (source) {
        case Source::CommandLine:
            return "cli";
        case Source::Environment:
            return "environment";
        default:
            return "automatic";
        }
    }

    // Respect the actual allocated arena even when a host chooses a smaller
    // capacity. Automatic sizing retains headroom for queued page uploads.
    uint64_t PageVertices(uint64_t capacity) const {
        if (source == Source::Environment)
            return std::min(capacity, (uint64_t(mib) << 20) / 16);
        return (capacity * 85) / 100;
    }

    uint64_t PromotionBytes(uint64_t arenaBytes) const {
        const auto limit = arenaBytes / 3;
        return source == Source::Environment ? std::min(limit, uint64_t(mib) << 20) : limit;
    }
};

} // namespace tour

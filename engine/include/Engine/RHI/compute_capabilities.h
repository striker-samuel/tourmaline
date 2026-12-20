// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>

namespace smvk {

// Snapshot of the selected device. A default value means no active device.
// Widths describe hardware, not the number of active lanes at a call site.
struct ComputeCapabilities {
    std::uint32_t maxThreads{}, maxWidth{}, sharedBytes{};
    std::uint32_t subgroupWidth{}, minSubgroupWidth{}, maxSubgroupWidth{};
    bool computeSubgroups{}, basic{}, ballot{}, arithmetic{};
};

const ComputeCapabilities& GetComputeCapabilities();

} // namespace smvk

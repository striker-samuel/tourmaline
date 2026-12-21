// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/RHI/compute_capabilities.h>

namespace tour {

enum class WorkScanPath { Unavailable, Shared, Wave };
struct WorkScanProfile {
    WorkScanPath path;
    const char* reason;
    static constexpr const char* SharedBlock = "content/shaders/gpu_scene_work_prefix_block.cs.hlsl.spv";
    constexpr const char* BlockShader() const {
        switch (path) {
        case WorkScanPath::Wave: return "content/shaders/gpu_scene_work_prefix_wave.cs.hlsl.spv";
        case WorkScanPath::Shared: return SharedBlock;
        default: return nullptr;
        }
    }
};

// The 256-row block is part of the production three-dispatch contract.
// Do not change the dispatch geometry based on the physical wave width.
constexpr WorkScanProfile SelectWorkScan(const smvk::ComputeCapabilities& caps) {
    constexpr std::uint32_t threads = 256;
    constexpr std::uint32_t scratch = threads * sizeof(std::uint32_t);
    if (caps.maxThreads < threads || caps.maxWidth < threads)
        return {WorkScanPath::Unavailable, "requires a 256-thread group"};
    if (caps.sharedBytes < scratch)
        return {WorkScanPath::Unavailable, "insufficient shared memory"};
    if (!caps.computeSubgroups || !caps.basic || !caps.ballot || !caps.arithmetic)
        return {WorkScanPath::Shared, "missing compute subgroup operations"};
    if (caps.sharedBytes < scratch + 2 * sizeof(std::uint32_t))
        return {WorkScanPath::Shared, "insufficient wave scratch"};
    // Prefer the shared tree for narrow subgroups. The wave path sums one
    // partial per wave and is intended for at most eight full waves per group.
    if (caps.subgroupWidth != 32 && caps.subgroupWidth != 64 && caps.subgroupWidth != 128)
        return {WorkScanPath::Shared, "outside preferred wave widths"};
    return {WorkScanPath::Wave, "compute ballot and arithmetic available"};
}

} // namespace tour

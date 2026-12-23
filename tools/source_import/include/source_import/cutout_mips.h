// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace tour {
struct CutoutMipSample {
    uint32_t level, column, row, width, height;
    double target, before, after, scale;
};

struct CutoutMipSettings {
    // Limit per-cell histograms and CSV growth for hostile grid dimensions.
    static constexpr uint32_t MaxCells = 65536;
    float cutoff = .5f;
    uint32_t columns = 1, rows = 1;
    // Smallest side of one atlas cell in texels. Zero disables correction.
    uint32_t minCellSize = 4;
    uint32_t sampleSize = 4096;
    std::vector<CutoutMipSample>* report = nullptr;
    // KTX encoding only. Extract the corrected RGBA8 alpha tail into
    // linear R8, starting at the largest mip that fits. Zero keeps colour.
    uint32_t alphaMaskMaxSide = 0;
};

// The caller supplies an ordinary RGBA8 chain. Alpha is linear. Never
// propagate an adjusted level into its children or touch the RGB channels.
bool CorrectCutoutMips(std::vector<std::vector<uint8_t>>& mips,
                       uint32_t width,
                       uint32_t height,
                       const CutoutMipSettings& settings,
                       std::string& error);
} // namespace tour

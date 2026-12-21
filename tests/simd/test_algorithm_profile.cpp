// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Renderer/algorithm_profile.h>
#include "../../engine/shaders/gpu_wave_prefix.hlsli"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <numeric>
#include <random>
#include <string_view>
#include <vector>

namespace {
using tour::SelectWorkScan;
using tour::WorkScanPath;
using uint = std::uint32_t;
void Require(bool condition) {
    if (!condition) std::abort();
}

void CheckDevices() {
    smvk::ComputeCapabilities device{256, 256, 1032, 32, 4, 128, true, true, true, true};
    Require(SelectWorkScan({}).BlockShader() == nullptr);
    for (auto limit : {&smvk::ComputeCapabilities::maxThreads, &smvk::ComputeCapabilities::maxWidth}) {
        auto small = device;
        small.*limit = 255;
        Require(SelectWorkScan(small).path == WorkScanPath::Unavailable);
    }
    for (auto feature : {&smvk::ComputeCapabilities::computeSubgroups,
                         &smvk::ComputeCapabilities::basic, &smvk::ComputeCapabilities::ballot,
                         &smvk::ComputeCapabilities::arithmetic}) {
        auto limited = device;
        limited.*feature = false;
        Require(SelectWorkScan(limited).path == WorkScanPath::Shared);
    }
    for (uint width : {0u, 4u, 8u, 16u, 32u, 48u, 64u, 128u}) {
        device.subgroupWidth = width;
        const auto choice = SelectWorkScan(device);
        const bool wave = width == 32 || width == 64 || width == 128;
        Require(choice.path == (wave ? WorkScanPath::Wave : WorkScanPath::Shared));
        Require(std::string_view(choice.BlockShader()).ends_with(
            wave ? "prefix_wave.cs.hlsl.spv" : "prefix_block.cs.hlsl.spv"));
    }
    device.sharedBytes = 1031;
    Require(SelectWorkScan(device).path == WorkScanPath::Shared);
    device.sharedBytes = 1024;
    Require(SelectWorkScan(device).path == WorkScanPath::Shared);
    device.sharedBytes = 1023;
    Require(SelectWorkScan(device).path == WorkScanPath::Unavailable);
}

struct Scratch {
    std::array<uint, 256> slots{};
    uint Load(uint i) const { return slots.at(i); }
};

// A wave receives a slice before reading its inputs. Emulate the atomic
// allocation in arbitrary arrival order, then read the wave totals using
// the exact shared shader helper. Compare every lane with a serial sum.
void CheckWaves(const std::vector<uint>& sizes, uint count) {
    std::array<uint, 256> input{}, output{};
    for (uint i = 0; i < count; ++i)
        input[i] = i % 7 == 0 ? ~0u : (i * 13 + 19);
    Scratch data;
    uint start = 0, stride = ~0u;
    for (uint size : sizes) {
        Require(size && start + size <= input.size());
        stride = std::min(stride, tour::gpu::WaveAlignment(size));
        uint total = 0;
        for (uint rank = 0; rank < size; ++rank) {
            output[start + rank] = total;
            total += input[start + rank];
        }
        data.slots[start] = total;
        start += size;
    }
    Require(start == input.size() && stride != 0);
    start = 0;
    for (uint size : sizes) {
        Require(start % stride == 0);
        const uint base = tour::gpu::PrecedingWaveSum(data, start, stride);
        for (uint rank = 0; rank < size; ++rank)
            output[start + rank] += base;
        start += size;
    }
    std::array<uint, 256> reference{};
    std::exclusive_scan(input.begin(), input.end(), reference.begin(), 0u);
    Require(output == reference);
    Require(output.back() + input.back() == std::accumulate(input.begin(), input.end(), 0u));
}
} // namespace

void CheckAlgorithmProfile() {
    CheckDevices();
    std::mt19937 rng(228);
    for (uint count : {0u, 1u, 31u, 32u, 33u, 127u, 255u, 256u}) {
        for (uint width : {4u, 8u, 16u, 32u, 64u, 128u})
            CheckWaves(std::vector<uint>(256 / width, width), count);
        std::vector<uint> mixed{1, 31, 64, 32, 3, 29, 48, 48};
        for (uint i = 0; i < 32; ++i) {
            std::shuffle(mixed.begin(), mixed.end(), rng);
            CheckWaves(mixed, count);
        }
    }
}

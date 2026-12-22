// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Profile/gpu_trace.h>
#include <Engine/RHI/swapchain.h>

#include <algorithm>
#include <cmath>
#include <string_view>

namespace tour::profiler {
namespace {

// Keep rows stable across graph permutations. Each name belongs to at most
// one family. Fog shadow maps are dedicated to volumetric integration.
GpuTrace::Lane PassLane(std::string_view name) {
    if (name == "Main")
        return GpuTrace::Main;
    if (name.starts_with("SSR") || name.starts_with("PlanarReflection"))
        return GpuTrace::Reflections;
    if (name.starts_with("Volumetric") || name == "TerrainFogShadow" || name == "AerialPerspective")
        return GpuTrace::Volumetrics;
    if (name.starts_with("ShadowCascade") || name.starts_with("SpotShadow") ||
        name.starts_with("PointShadow") || name.starts_with("Evsm") ||
        name.starts_with("DeferredShadows") || name == "DsGenerateShadows" ||
        name == "SunContactShadows" || name == "HardwareRayTracedSunShadows" ||
        name == "PlacementShadowCull" || name == "GpuSceneHierarchyShadow" ||
        name == "GPUSceneCascadeBuild" || name == "GpuSceneCascadeBuildFused")
        return GpuTrace::Shadows;
    return GpuTrace::LaneCount;
}

constexpr GpuTrace::Sample Missing{-1.f, -1.f, -1.f, -1.f, -1.f};

} // namespace

void GpuTrace::Push(const smvk::RetiredGpuTimings& timing) {
    auto& sample = live_.frames[live_.next];
    sample = Missing;
    if (std::isfinite(timing.frameMs) && timing.frameMs >= 0)
        sample[Frame] = static_cast<float>(timing.frameMs);
    // Fold repeated names and split passes like the Stats tab. Async work
    // may overlap, so the frame lane always uses the independent query pair.
    for (const auto& pass : timing.passes) {
        if (!pass.valid || !std::isfinite(pass.milliseconds) || pass.milliseconds < 0)
            continue;
        const auto lane = PassLane(pass.name);
        if (lane != LaneCount)
            sample[lane] = std::max(0.f, sample[lane]) + static_cast<float>(pass.milliseconds);
    }
    live_.next = (live_.next + 1) % Capacity;
    live_.count = std::min(Capacity, live_.count + 1);
}

const GpuTrace::Sample& GpuTrace::At(int column) const {
    const auto& ring = History();
    if (column < Capacity - ring.count || column >= Capacity)
        return Missing;
    return ring.frames[(ring.next + column) % Capacity];
}

void GpuTrace::Select(int column) {
    if (!live_.count)
        return;
    if (!Held())
        frozen_ = live_;
    cursor_ = std::clamp(column, Capacity - frozen_.count, Capacity - 1);
}

void GpuTrace::ToggleFreeze() {
    if (Held())
        cursor_ = -1;
    else
        Select(Capacity - 1);
}

void GpuTrace::HoldPeak() {
    int peak = -1;
    for (int i = Capacity - History().count; i < Capacity; ++i) {
        const float ms = At(i)[Frame];
        if (ms >= 0 && (peak < 0 || ms >= At(peak)[Frame]))
            peak = i;
    }
    if (peak >= 0)
        Select(peak);
}

} // namespace tour::profiler

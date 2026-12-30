// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Profile/gpu_trace.h>
#include <Engine/RHI/swapchain.h>

#include <algorithm>
#include <cmath>
#include <string_view>
#include <unordered_map>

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
    if (name == "TerrainDepth")
        return GpuTrace::TerrainDepth;
    if (name == "PlacementMaskZ" || name == "PlacementDepth")
        return GpuTrace::PlacementDepth;
    if (name == "MotionCameraSeed" || name == "MotionVectors")
        return GpuTrace::Motion;
    if (name.starts_with("MainDepth") || name == "ForwardPlusDepth" || name == "OccluderDepth" ||
        name == "GpuSceneDepth" || name == "GpuSceneTaskMeshDepth" ||
        name == "GpuSceneTaskTemporalSeed" || name == "GpuSceneHizSeed" ||
        name == "GpuSceneMeshletHizSeed")
        return GpuTrace::Depth;
    if (name.starts_with("Ssgi") || name.starts_with("GiVolume") || name.starts_with("GiProbe") ||
        name.starts_with("Ddgi") || name.starts_with("DDGI") || name.starts_with("Cortao"))
        return GpuTrace::GI;
    if (name.find("Cull") != std::string_view::npos || name.starts_with("GpuSceneHierarchy") ||
        name.starts_with("GpuSceneLeaf") || name.starts_with("GpuSceneHiz") ||
        name.starts_with("GpuScenePack") || name.starts_with("TerrainHiz") ||
        name.starts_with("GfxHiz") || name.starts_with("Hzb") || name.starts_with("HiZ"))
        return GpuTrace::Culling;
    if (name.starts_with("Bloom") || name.starts_with("Tonemap") || name.starts_with("Dof") ||
        name.starts_with("MotionBlur") || name.starts_with("Smaa") || name.starts_with("Taa") ||
        name.starts_with("Dlss") || name.starts_with("DLSS") || name.starts_with("Exposure") ||
        name.starts_with("GodRays") || name.starts_with("Godrays") ||
        name.starts_with("Distortion"))
        return GpuTrace::Post;
    return GpuTrace::Other;
}

constexpr auto Missing = [] {
    GpuTrace::Sample sample;
    sample.fill(-1.f);
    return sample;
}();

} // namespace

void GpuTrace::Push(const smvk::RetiredGpuTimings& timing) {
    auto& sample = live_.frames[live_.next];
    sample = Missing;
    if (std::isfinite(timing.frameMs) && timing.frameMs >= 0)
        sample[Frame] = static_cast<float>(timing.frameMs);
    // The acquired span expires next frame. Reuse row storage on wrap and
    // retain individual occurrences even when the lane combines them.
    auto& rows = live_.passes[live_.next];
    size_t count = 0;
    for (const auto& pass : timing.passes) {
        if (!pass.valid || !std::isfinite(pass.milliseconds) || pass.milliseconds < 0)
            continue;
        const auto lane = PassLane(pass.name);
        const float ms = static_cast<float>(pass.milliseconds);
        sample[lane] = std::max(0.f, sample[lane]) + ms;
        if (count == rows.size())
            rows.emplace_back();
        auto& row = rows[count++];
        row.name = pass.name;
        row.ms = pass.milliseconds;
        row.lane = lane;
    }
    rows.resize(count);
    live_.next = (live_.next + 1) % Capacity;
    live_.count = std::min(Capacity, live_.count + 1);
}

const GpuTrace::Sample& GpuTrace::At(int column) const {
    const auto& ring = History();
    if (column < Capacity - ring.count || column >= Capacity)
        return Missing;
    return ring.frames[(ring.next + column) % Capacity];
}

std::span<const GpuTrace::Pass> GpuTrace::SelectedPasses() const {
    const auto& ring = History();
    if (!ring.count)
        return {};
    return ring.passes[(ring.next + Index()) % Capacity];
}

std::vector<GpuTrace::Pass> GpuTrace::GroupedPasses(bool slowestFirst) const {
    const auto passes = SelectedPasses();
    std::vector<Pass> rows;
    rows.reserve(passes.size());
    std::unordered_map<std::string_view, size_t> indices;
    indices.reserve(passes.size());
    for (const auto& pass : passes) {
        const auto [it, inserted] = indices.try_emplace(pass.name, rows.size());
        if (inserted)
            rows.push_back(pass);
        else
            rows[it->second].ms += pass.ms;
    }
    if (slowestFirst)
        std::stable_sort(
            rows.begin(), rows.end(), [](const Pass& a, const Pass& b) { return a.ms > b.ms; });
    return rows;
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

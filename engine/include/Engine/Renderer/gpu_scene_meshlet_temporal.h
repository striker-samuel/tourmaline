// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
namespace tour::gpu_scene {
enum class MeshletTemporalPhase : uint32_t { None = 0u, Seed = 1u, Remainder = 2u, Main = 3u };
// A successful seed alone does not guarantee complete depth. Temporal
// replay must finish, and any non-meshlet draws need their own prepass.
struct TaskDepthCoverage {
    bool temporalActive = false;
    bool depthPrimed = false;
    bool nativeSuffixReady = false;

    [[nodiscard]] constexpr bool CoversAllGpuGeometry() const noexcept {
        return temporalActive && depthPrimed && nativeSuffixReady;
    }

    // Only the single-sample G-buffer uses the same unmodified fragment
    // depth as lit shading. Depth-only cutouts can write conservative depth.
    [[nodiscard]] constexpr bool CanMatchMaskedDepth(bool gbuffer,
                                                     bool msaa,
                                                     bool lit) const noexcept {
        return temporalActive && depthPrimed && gbuffer && !msaa && lit;
    }
};
struct MeshletTemporalKey {
    uint32_t slot, generation, clusterId;
    bool operator==(const MeshletTemporalKey&) const = default;
};
// Phase 2 publishes every visible static meshlet, including surviving seeds.
[[nodiscard]] constexpr bool TaskMeshletEntersHistory(bool frustumConeVisible,
                                                      bool occludedBySeedHzb) noexcept {
    return frustumConeVisible && !occludedBySeedHzb;
}
[[nodiscard]] constexpr bool TemporalMeshletSurvives(MeshletTemporalPhase phase,
                                                     bool previousVisible,
                                                     bool currentVisible,
                                                     bool frustumConeVisible,
                                                     bool occludedBySeedHzb,
                                                     bool currentHistoryOverflow = false) noexcept {
    if (!frustumConeVisible)
        return false;
    switch (phase) {
    case MeshletTemporalPhase::Seed:
        return previousVisible;
    case MeshletTemporalPhase::Remainder:
        return !previousVisible && TaskMeshletEntersHistory(frustumConeVisible, occludedBySeedHzb);
    case MeshletTemporalPhase::Main:
        return currentVisible || currentHistoryOverflow;
    default:
        // No temporal producer was scheduled. The pyramid may be stale.
        return true;
    }
}
} // namespace tour::gpu_scene

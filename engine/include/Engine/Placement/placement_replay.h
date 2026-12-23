// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/placement_field_plan.h>
#include <Engine/Placement/placement_tile.h>
#include <optional>

namespace tour {

// In-memory snapshot of a resolved CPU LayerBinding. Capture after terrain
// harvest, before a layer edit. Independent of renderer and resource lifetime.
// This covers EvaluateTile domains, not canopy or post-generation overrides.
struct PlacementReplayResult {
    std::vector<RenderInstance> instances;
    std::vector<StableID> ids;
    std::vector<uint8_t> bytes;
};

class PlacementReplay {
  public:
    enum class Backend { Reference, Scheduled };
    static std::optional<PlacementReplay> Capture(const PlacementSystem::LayerBinding& layer,
                                                  TileID tile);
    const PlacementFieldPlan& Plan() const { return plan_; }
    PlacementReplayResult Run(Backend backend = Backend::Reference) const;

    // Ordinary scatter readbacks carry candidate index in customB. Reject
    // partial output, invalid indices, duplicate candidates and stale low IDs.
    // The caller supplies post-spacing survivors only.
    std::optional<std::vector<uint8_t>> EncodeReadback(
        const std::vector<RenderInstance>& survivors, uint32_t overflow) const;

  private:
    PlacementReplay() = default;
    TileID tile_{};
    PlacementSystem::LayerBinding layer_{}; // pointer fields cleared on capture
    PlacementFieldPlan plan_;
    GridDomain grid_;
    PlacementMeshData mesh_;
    PlacementPointCloudData points_;
    HeightfieldDomain domain_;
    HeightfieldData heights_;
    EcotopeMaskData mask_;
    std::optional<PlacementSpline> spline_;
};

} // namespace tour

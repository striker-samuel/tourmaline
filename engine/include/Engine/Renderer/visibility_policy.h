// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <cstdint>

namespace tour {

// Geometry submission and visibility are independent. Screen-space effects
// resolve their own final-depth requirements outside this policy.
enum class SceneVisibility : uint8_t { Frustum, Terrain, Temporal };

constexpr const char* SceneVisibilityName(SceneVisibility mode) {
    switch (mode) {
    case SceneVisibility::Frustum:
        return "frustum";
    case SceneVisibility::Terrain:
        return "terrain";
    default:
        return "temporal";
    }
}

struct VisibilityPlan {
    bool taskTerrain, taskTemporal, indexedTemporal;
    bool terrainPatches, placement, mirror;

    constexpr bool NeedsTerrainDepthPyramid(bool taskReady, bool placementReady) const {
        return terrainPatches || (placement && placementReady) || (taskTerrain && taskReady);
    }
};

struct VisibilityPolicy {
    SceneVisibility scene = SceneVisibility::Temporal;
    bool taskTemporal = true;
    bool indexedTemporal = true;
    bool terrain = true;
    bool placement = true;
    bool mirror = true;

    constexpr VisibilityPlan Resolve(bool enabled, bool terrainDepth) const {
        const bool shared = enabled && terrainDepth;
        const bool temporal = enabled && scene == SceneVisibility::Temporal;
        return {shared && scene == SceneVisibility::Terrain,
                temporal && taskTemporal,
                temporal && indexedTemporal,
                shared && terrain,
                shared && placement,
                enabled && mirror};
    }
};

} // namespace tour

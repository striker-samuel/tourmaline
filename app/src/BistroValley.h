// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "MapNodes.h"
#include <charconv>
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/Scene/scene.h>
#include <Engine/WorldPartition/WorldEnvTiles.h>
#include <optional>
#include <stdexcept>
#include <string>

namespace app::bistro {

struct ValleyMap {
    struct Navigation {
        uint64_t world;
        glm::dvec2 start, goal;
        bool debug;
    };
    tour::AtmosphereSettings air;
    bool basalt = false;
    std::optional<Navigation> navigation;
};

inline ValleyMap ReadValley(const tour::TransformHierarchy& scene) {
    ValleyMap result;
    bool settings = false;
    size_t zones = 0;
    for (const auto& row : scene.tables.schemaAssocs) {
        if (row.schemaId == Ecotope) {
            MapIndex(MapFields<1>(row)[0], 3);
            if (!tour::FindEnv(scene, row.node) || !tour::FindEnvVolume(scene, row.node))
                throw std::runtime_error("ecotope has no environment volume");
            ++zones;
        } else if (row.schemaId == TerrainSettings) {
            if (settings)
                throw std::runtime_error("duplicate terrain settings");
            settings = true;
            std::string id;
            const auto v = MapFields<6>(row, &id);
            result.basalt = MapIndex(v[0], 2) != 0;
            uint64_t world = 0;
            const auto end = id.data() + id.size();
            const auto parsed = std::from_chars(id.data(), end, world);
            if (parsed.ec != std::errc{} || parsed.ptr != end)
                throw std::runtime_error("invalid navigation world");
            if (world)
                result.navigation = ValleyMap::Navigation{
                    world, {v[1], v[2]}, {v[3], v[4]}, MapIndex(v[5], 2) != 0};
        }
    }
    if (!zones || zones >= tour::worldpartition::kEnvTileMaxRecords)
        throw std::runtime_error("missing or excessive cooked zones, recook the terrain tour");
    return result;
}
} // namespace app::bistro

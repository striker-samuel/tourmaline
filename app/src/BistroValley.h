// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/scene.h>
#include <Engine/WorldPartition/WorldEnvTiles.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace app::bistro {

// The same map paints the terrain masks in tools/bistro_terrain.py. The
// runtime keeps the exact 3D volumes for the per-segment fog lookup.
inline void InstallValley(tour::TransformHierarchy& scene, const std::string& path) {
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("cannot open valley map " + path);
    const auto map = nlohmann::json::parse(input);
    const auto& zones = map.at("zones");
    if (!zones.is_array() || zones.empty() ||
        zones.size() + scene.tables.envs.size() >= tour::worldpartition::kEnvTileMaxRecords)
        throw std::runtime_error("invalid valley zone count");

    auto& base = scene.defaultEnvironment;
    base.fogQuality = 2;
    base.volumetrics = 1.0f;
    base.volumetricSteps = 48;
    base.volumetricMaxDistance = 2050.0f;
    base.volumetricDensity = 0.000115f;
    base.volumetricHeightBase = 32.0f;
    base.volumetricHeightFalloff = 0.012f;
    base.volumetricAnisotropy = 0.32f;
    base.volumetricJitter = 0.7f;

    const auto vector3 = [](const nlohmann::json& v) {
        if (!v.is_array() || v.size() != 3)
            throw std::runtime_error("expected three valley coordinates");
        const auto a = v.get<std::array<float, 3>>();
        for (float value : a)
            if (!std::isfinite(value))
                throw std::runtime_error("nonfinite valley coordinate");
        return glm::vec3(a[0], a[1], a[2]);
    };
    for (const auto& z : zones) {
        const auto name = z.at("name").get<std::string>();
        const auto center = vector3(z.at("center"));
        const auto half = vector3(z.at("halfExtent"));
        const float yaw = z.at("yaw").get<float>();
        tour::EnvVolume volume{};
        volume.priority = z.at("priority").get<float>();
        volume.blendRadius = z.at("feather").get<float>();
        auto look = base;
        look.volumetricDensity = z.at("density").get<float>();
        look.zonePriority = volume.priority;
        const auto habitat = z.at("ecotope").get<std::string>();
        if (name.empty() || !std::isfinite(yaw) ||
            !glm::all(glm::greaterThan(half, glm::vec3(0))) || !std::isfinite(volume.priority) ||
            volume.priority <= 0 || !std::isfinite(volume.blendRadius) || volume.blendRadius <= 0 ||
            !std::isfinite(look.volumetricDensity) || look.volumetricDensity < 0 ||
            (habitat != "wetland" && habitat != "heath" && habitat != "meadow"))
            throw std::runtime_error("invalid valley zone " + name);

        const int node = tour::addNode(scene, -1, 0, false);
        if (node < 0 || !tour::SetEnv(scene, node, look) ||
            !tour::SetEnvVolume(scene, node, volume))
            throw std::runtime_error("cannot add valley zone " + name);
        tour::setNodeName(scene, node, name);
        const auto t = glm::translate(glm::mat4(1.0f), center);
        scene.localTransform[node] =
            glm::scale(glm::rotate(t, glm::radians(yaw), glm::vec3(0, 1, 0)), half);
        tour::markAsChanged(scene, node);
        std::fprintf(stderr,
                     "[BistroValley] %s (%s) extinction=%.6f/m\n",
                     name.c_str(),
                     habitat.c_str(),
                     look.volumetricDensity);
    }
}

} // namespace app::bistro

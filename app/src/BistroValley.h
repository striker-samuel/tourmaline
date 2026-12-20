// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/atmosphere_profile.h>
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/Scene/scene.h>
#include <Engine/WorldPartition/WorldEnvTiles.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>

namespace app::bistro {

using tour::ApplyAtmosphere;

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

inline tour::AtmosphereSettings ReadAtmosphereScale(const nlohmann::json& map) {
    tour::AtmosphereSettings airSettings;
    if (map.contains("atmosphereScale")) {
        const auto& air = map.at("atmosphereScale");
        if (!air.is_object())
            throw std::runtime_error("expected an atmosphereScale object");
        for (const auto& [key, value] : air.items()) {
            bool accepted = false;
            for (const auto& p : tour::AtmosphereParameters) {
                if (key != p.key || !value.is_number())
                    continue;
                const float f = value.get<float>();
                if (std::isfinite(f) && f >= p.low && f <= p.high) {
                    airSettings.*p.field = f;
                    accepted = true;
                }
                break;
            }
            if (!accepted)
                throw std::runtime_error("invalid atmosphereScale setting " + key);
        }
    }
    return airSettings;
}

// The same map paints the terrain masks in tools/bistro_terrain.py. The
// runtime keeps the exact 3D volumes for the per-segment fog lookup.
inline ValleyMap InstallValleySettings(tour::TransformHierarchy& scene, const nlohmann::json& map) {
    ValleyMap result;
    result.air = ReadAtmosphereScale(map);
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
    // Seed the shared light before copying the environment into each habitat.
    if (map.contains("daylight"))
        ApplyAtmosphere(base, map.at("daylight"), &scene.renderSettings);

    const auto profiles = map.value("atmospheres", nlohmann::json::object());
    if (!profiles.is_object())
        throw std::runtime_error("invalid ecotope atmospheres");
    std::map<std::string, tour::SceneEnv> atmospheres;
    for (const auto& [name, profile] : profiles.items()) {
        if (name != "wetland" && name != "meadow" && name != "heath")
            throw std::runtime_error("unknown atmosphere ecotope " + name);
        auto& look = atmospheres.emplace(name, base).first->second;
        ApplyAtmosphere(look, profile);
    }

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
        const auto habitat = z.at("ecotope").get<std::string>();
        const auto profile = atmospheres.find(habitat);
        auto look = profile == atmospheres.end() ? base : profile->second;
        if (z.contains("density"))
            ApplyAtmosphere(look, {{"density", z.at("density")}});
        else if (profile == atmospheres.end() || !profiles.at(habitat).contains("density"))
            throw std::runtime_error("missing atmosphere density for " + name);
        look.zonePriority = volume.priority;
        if (name.empty() || !std::isfinite(yaw) ||
            !glm::all(glm::greaterThan(half, glm::vec3(0))) || !std::isfinite(volume.priority) ||
            volume.priority <= 0 || !std::isfinite(volume.blendRadius) || volume.blendRadius <= 0 ||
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
    result.basalt = map.value("basalt", false);
    if (map.contains("navigation")) {
        const auto& nav = map.at("navigation");
        const auto xz = [](const nlohmann::json& p) {
            if (!p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number())
                throw std::runtime_error("expected navigation XZ coordinates");
            return glm::dvec2(p[0].get<double>(), p[1].get<double>());
        };
        if (!nav.at("world").is_number_unsigned() || !nav.at("world").get<uint64_t>())
            throw std::runtime_error("invalid navigation world id");
        result.navigation = ValleyMap::Navigation{nav.at("world").get<uint64_t>(),
                                                  xz(nav.at("start")),
                                                  xz(nav.at("goal")),
                                                  nav.value("debug", false)};
    }
    return result;
}

inline ValleyMap InstallValley(tour::TransformHierarchy& scene, const std::string& path) {
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("cannot open valley map " + path);
    return InstallValleySettings(scene, nlohmann::json::parse(input));
}

} // namespace app::bistro

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "MapEcotopes.h"
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/Scene/scene.h>
#include <Engine/WorldPartition/CloudCoverChannel.h>
#include <Engine/WorldPartition/WindChannel.h>
#include <Engine/WorldPartition/WorldEnvTiles.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>

namespace app::bistro {

// All colors are linear. A habitat shares one look across its volumes.
// Zone density can override it locally, including on density-only maps.
// Only the global daylight profile can set the sun and post effects.
inline void ApplyAtmosphere(tour::SceneEnv& look,
                            const nlohmann::json& profile,
                            tour::SceneRenderSettings* daylight = nullptr) {
    if (!profile.is_object())
        throw std::runtime_error("expected an atmosphere object");
    for (const auto& [key, value] : profile.items()) {
        auto number = [&](const nlohmann::json& v, float low, float high) {
            if (v.is_number()) {
                const float f = v.get<float>();
                if (std::isfinite(f) && f >= low && f <= high)
                    return f;
            }
            throw std::runtime_error("invalid atmosphere " + key);
        };
        auto rgb = [&]() {
            if (!value.is_array() || value.size() != 3)
                throw std::runtime_error("expected RGB atmosphere " + key);
            return glm::vec3(
                number(value[0], 0, 1), number(value[1], 0, 1), number(value[2], 0, 1));
        };
        if (daylight && key == "sunColor")
            look.sunColor = rgb();
        else if (daylight && key == "sunAzimuth")
            look.sunAzimuth = number(value, 0, 360);
        else if (daylight && key == "sunElevation")
            look.sunElevation = number(value, -90, 90);
        else if (daylight && key == "sunIntensity")
            look.sunIntensity = number(value, 0, 1e6f);
        else if (daylight && key == "sunScattering")
            look.volumetricSun = number(value, 0, 4);
        else if (daylight && key == "anisotropy")
            look.volumetricAnisotropy = number(value, -0.9f, 0.9f);
        else if (daylight && key == "bloomEnabled" && value.is_boolean())
            daylight->bloomEnabled = value.get<bool>();
        else if (daylight && key == "autoExposure" && value.is_boolean())
            daylight->autoExposure = value.get<bool>();
        else if (daylight && key == "exposureEvBias")
            daylight->exposureEvBias = number(value, -4, 4);
        else if (daylight && key == "exposureMin")
            daylight->exposureMin = number(value, .000001f, 1);
        else if (daylight && key == "exposureMax")
            daylight->exposureMax = number(value, .000001f, 1);
        else if (daylight && key == "bloomThreshold")
            daylight->bloomThreshold = number(value, 0, 1e6f);
        else if (daylight && key == "bloomIntensity")
            daylight->bloomIntensity = number(value, 0, 2);
        else if (daylight && key == "manualExposure")
            daylight->manualExposure = number(value, 0.00001f, 0.05f);
        else if (key == "skyColor")
            look.skyColor = rgb();
        else if (key == "fogColor")
            look.fogColor = rgb();
        else if (key == "skyIntensity")
            look.skyIntensity = number(value, 0, 1e6f);
        else if (key == "fogDensity")
            look.fogDensity = number(value, 0, 1);
        else if (key == "density")
            look.volumetricDensity = number(value, 0, 2);
        else if (key == "scattering")
            look.volumetrics = number(value, 0, 4);
        else if (key == "heightBase")
            look.volumetricHeightBase = number(value, -1e6f, 1e6f);
        else if (key == "heightFalloff")
            look.volumetricHeightFalloff = number(value, 0, 1e6f);
        else
            throw std::runtime_error("unknown atmosphere setting " + key);
    }
    if (daylight && daylight->exposureMin > daylight->exposureMax)
        throw std::runtime_error("inverted auto exposure range");
}

struct ValleyMap {
    struct Navigation {
        uint64_t world;
        glm::dvec2 start, goal;
        bool debug;
    };
    tour::AtmosphereSettings air;
    MapEcotopes ecotopes;
    std::optional<tour::worldchannels::CloudCover> clouds;
    std::optional<tour::worldchannels::WindMap> wind;
    bool basalt = false;
    uint8_t snowBumpsCm = 18;
    nlohmann::json descent;
    std::optional<Navigation> navigation;
};

// The same map paints the terrain masks in tools/bistro_terrain.py. The
// runtime keeps the exact 3D volumes for the per-segment fog lookup.
inline ValleyMap InstallValleySettings(tour::TransformHierarchy& scene,
                                       const nlohmann::json& map,
                                       const std::filesystem::path& directory = {}) {
    ValleyMap result;
    result.ecotopes = MapEcotopes::Read(map, directory);
    if (map.contains("wind")) {
        using tour::worldchannels::Resolution;
        const auto& config = map.at("wind");
        auto& wind = result.wind.emplace();
        if (!config.is_object() || !config.contains("grid"))
            throw std::runtime_error("expected wind.grid");
        for (const auto& [key, value] : config.items()) {
            if (key == "grid")
                continue;
            if (key == "gust" && value.is_number()) {
                wind.gust = value.get<float>();
            } else if (key == "resolution" && value.is_string()) {
                if (value == "full")
                    wind.resolution = Resolution::Full;
                else if (value == "half")
                    wind.resolution = Resolution::Half;
                else if (value == "quarter")
                    wind.resolution = Resolution::Quarter;
                else if (value != "inherit")
                    throw std::runtime_error("invalid wind resolution");
            } else {
                throw std::runtime_error("invalid wind setting " + key);
            }
        }
        const auto& grid = config.at("grid");
        if (!grid.is_array() || grid.size() < 2 || grid.size() > 256)
            throw std::runtime_error("expected a wind grid with 2 to 256 rows");
        wind.side = uint32_t(grid.size());
        for (const auto& row : grid) {
            if (!row.is_array() || row.size() != wind.side)
                throw std::runtime_error("wind grid must be square");
            for (const auto& pair : row) {
                if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number() ||
                    !pair[1].is_number() || !wind.Add(pair[0].get<float>(), pair[1].get<float>()))
                    throw std::runtime_error(
                        "expected wind [heading in degrees, speed in 0..32 m/s]");
            }
        }
        if (!wind.Valid())
            throw std::runtime_error("wind gust must be between zero and one");
    }
    if (map.contains("clouds")) {
        auto& clouds = result.clouds.emplace();
        const auto& config = map.at("clouds");
        if (!config.is_object())
            throw std::runtime_error("expected a clouds object");
        for (const auto& [key, value] : config.items()) {
            if (key == "coverage")
                continue;
            if (!value.is_number())
                throw std::runtime_error("expected numeric cloud setting " + key);
            if (key == "lowerY")
                clouds.lowerY = value.get<float>();
            else if (key == "upperY")
                clouds.upperY = value.get<float>();
            else if (key == "windX")
                clouds.windX = value.get<float>();
            else if (key == "windZ")
                clouds.windZ = value.get<float>();
            else
                throw std::runtime_error("unknown cloud setting " + key);
        }
        const auto grid = config.find("coverage");
        if (grid == config.end() || !grid->is_array() || grid->size() < 2 || grid->size() > 256)
            throw std::runtime_error("expected a square cloud coverage grid with 2 to 256 rows");
        clouds.side = uint32_t(grid->size());
        for (const auto& row : *grid) {
            if (!row.is_array() || row.size() != clouds.side)
                throw std::runtime_error("cloud coverage must be square");
            for (const auto& weight : row) {
                if (!weight.is_number_integer() || weight < 0 || weight > 255)
                    throw std::runtime_error("expected byte cloud coverage");
                clouds.coverage.push_back(weight.get<uint8_t>());
            }
        }
        if (!clouds.Valid())
            throw std::runtime_error("invalid cloud elevations or wind");
    }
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
                    result.air.*p.field = f;
                    accepted = true;
                }
                break;
            }
            if (!accepted)
                throw std::runtime_error("invalid atmosphereScale setting " + key);
        }
    }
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
        if (name.empty())
            throw std::runtime_error("empty atmosphere name");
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
        const auto it = result.ecotopes.names.find(habitat);
        if (it == result.ecotopes.names.end())
            throw std::runtime_error("unknown map ecotope " + habitat);
        const auto& atmosphere = result.ecotopes.habitats[it->second].atmosphere;
        const auto profile = atmospheres.find(atmosphere);
        auto look = profile == atmospheres.end() ? base : profile->second;
        if (z.contains("density"))
            ApplyAtmosphere(look, {{"density", z.at("density")}});
        else if (profile == atmospheres.end() || !profiles.at(atmosphere).contains("density"))
            throw std::runtime_error("missing atmosphere density for " + name);
        look.zonePriority = volume.priority;
        if (name.empty() || !std::isfinite(yaw) ||
            !glm::all(glm::greaterThan(half, glm::vec3(0))) || !std::isfinite(volume.priority) ||
            volume.priority <= 0 || !std::isfinite(volume.blendRadius) || volume.blendRadius <= 0)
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
    if (map.contains("descent"))
        result.descent = map.at("descent");
    if (map.contains("snowBumpsCm")) {
        const auto& cm = map.at("snowBumpsCm");
        const int limit = result.descent.is_null() ? 22 : 80;
        if (!cm.is_number_integer() || cm < 0 || cm > limit)
            throw std::runtime_error("snowBumpsCm must be a whole number from 0 to " +
                                     std::to_string(limit));
        result.snowBumpsCm = cm.get<uint8_t>();
    }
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
    auto result = InstallValleySettings(
        scene, nlohmann::json::parse(input), std::filesystem::path(path).parent_path());
    if (!result.descent.is_null()) {
        auto& camera = result.descent.at("camera");
        const std::filesystem::path graph(camera.at("graph").get<std::string>());
        if (graph.has_parent_path() || graph.has_root_name() ||
            graph.extension() != ".statemachine")
            throw std::runtime_error("expected a sibling camera .statemachine");
        std::ifstream file(std::filesystem::path(path).parent_path() / graph,
                           std::ios::binary | std::ios::ate);
        if (!file || file.tellg() <= 0 || file.tellg() > 1048576)
            throw std::runtime_error("missing or oversized cinematic camera graph");
        std::string source(size_t(file.tellg()), '\0');
        if (!file.seekg(0).read(source.data(), std::streamsize(source.size())))
            throw std::runtime_error("cannot read camera graph");
        camera["source"] = std::move(source);
    }
    return result;
}

} // namespace app::bistro

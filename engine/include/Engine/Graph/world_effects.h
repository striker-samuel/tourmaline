// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Graph/procedural_frame.h>
#include <Engine/Graph/procedural_map.h>
#include <Engine/Scene/atmosphere_profile.h>
#include <Engine/WorldPartition/CloudCoverChannel.h>

namespace tour {

// Versioned world definition. Only referenced graph assets travel with
// the world. No scene script, authoring directory or gameplay is required.
struct WorldEffects {
    static constexpr const char* Blob = "terrain/world.effects";
    static constexpr size_t Limit = 4 * 1024 * 1024;
    MapEcotopes ecotopes;
    std::optional<worldchannels::WindMap> wind;
    std::optional<worldchannels::CloudCover> cloud;
    std::optional<float> water;
    float bumps = 0.f;
    float startHour = 12.f, daySeconds = 0.f;
    using Body = ProceduralFrame::Body;
    std::array<Body, WindVolumes::Capacity> motion{};
    size_t bodyCount = 0;
    nlohmann::json daylight;

    void ApplyLight(TransformHierarchy& scene) const {
        if (daylight.is_null())
            return;
        auto light = daylight;
        auto& settings = scene.renderSettings;
        settings.autoExposure = light.at("autoExposure");
        settings.bloomEnabled = light.at("bloomEnabled");
        settings.bloomThreshold = light.at("bloomThreshold");
        settings.exposureEvBias = light.at("exposureEvBias");
        settings.exposureMin = light.at("exposureMin");
        settings.exposureMax = light.at("exposureMax");
        for (auto key : {"autoExposure",
                         "bloomEnabled",
                         "bloomThreshold",
                         "exposureEvBias",
                         "exposureMin",
                         "exposureMax"})
            light.erase(key);
        auto& env = scene.defaultEnvironment;
        env.fogQuality = 2;
        env.volumetricSteps = 56;
        env.volumetricMaxDistance = 1450.f;
        env.volumetricUseSun = true;
        ApplyAtmosphere(env, light, &settings);
        // Keep the authored sun through bind-time light election. The scene
        // resolver seeds volumetrics and exposure only for authored environments.
        scene.environment = env;
        scene.envAuthored = true;
    }

    static WorldEffects Read(const nlohmann::json& map,
                             const std::function<ProceduralGraph(const std::string&)>& resolve) {
        WorldEffects result;
        result.ecotopes = MapEcotopes::Read(map, resolve);
        result.wind = ReadMapWind(map);
        if (map.contains("daylight")) {
            result.daylight = map.at("daylight");
            TransformHierarchy check;
            result.ApplyLight(check);
        }
        if (map.contains("waterLevel")) {
            float y = map.at("waterLevel").get<float>();
            if (!(std::abs(y) < 1e6f))
                throw std::runtime_error("invalid ocean elevation");
            result.water = y;
        }
        result.startHour = map.value("startHour", 12.f);
        result.daySeconds = map.value("daySeconds", 0.f);
        if (!(result.startHour >= 0 && result.startHour < 24 &&
              (result.daySeconds == 0 || (result.daySeconds >= 1 && result.daySeconds <= 86400))))
            throw std::runtime_error("invalid effect clock");
        result.bumps = map.value("snowBumpsCm", 0.f) * .01f;
        if (!(result.bumps >= 0 && result.bumps <= 2.55f))
            throw std::runtime_error("invalid surface bumps");
        if (map.contains("clouds")) {
            tour::worldchannels::CloudCover clouds;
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
                throw std::runtime_error(
                    "expected a square cloud coverage grid with 2 to 256 rows");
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
            result.cloud = std::move(clouds);
        }
        return result;
    }

    static std::vector<uint8_t> Encode(
        const nlohmann::json& map,
        const std::function<ProceduralGraph(const std::string&)>& resolve) {
        nlohmann::json assets = nlohmann::json::object();
        Read(map, [&](const std::string& id) {
            auto graph = resolve(id);
            assets[id] = graph.Write();
            return graph;
        });
        auto bytes =
            nlohmann::json::to_cbor({{"version", 1}, {"definition", map}, {"assets", assets}});
        if (bytes.size() > Limit)
            throw std::runtime_error("world effects exceed the size budget");
        return bytes;
    }

    static WorldEffects Decode(std::span<const uint8_t> bytes) {
        if (bytes.empty() || bytes.size() > Limit)
            throw std::runtime_error("invalid world effects size");
        auto data = nlohmann::json::from_cbor(bytes.begin(), bytes.end());
        if (data.at("version") != 1 || !data.at("assets").is_object())
            throw std::runtime_error("invalid world effects version or asset table");
        return Read(data.at("definition"), [&](const std::string& guid) {
            return ProceduralGraph::Read(data.at("assets").at(guid));
        });
    }
};
} // namespace tour

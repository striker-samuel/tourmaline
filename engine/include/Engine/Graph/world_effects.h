// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Graph/effect_palettes.h>
#include <Engine/Graph/procedural_frame.h>
#include <Engine/Graph/procedural_map.h>
#include <Engine/Scene/atmosphere_profile.h>
#include <Engine/Scene/day_night.h>
#include <Engine/WorldPartition/CloudCoverChannel.h>
#include <Engine/WorldPartition/WeatherChannel.h>

namespace smvk::terrain {
struct TerrainMeta;
}

namespace tour {

// Versioned world definition. Only referenced graph assets travel with
// the world. No scene script, authoring directory or gameplay is required.
struct WorldEffects {
    static constexpr const char* Blob = "terrain/world.effects";
    static constexpr size_t Limit = 4 * 1024 * 1024;
    MapEcotopes ecotopes;
    EffectPalettes palettes;
    std::optional<worldchannels::WeatherProfile> weather;
    std::optional<worldchannels::WindMap> wind;
    std::optional<worldchannels::CloudCover> cloud;
    std::optional<float> water;
    // RGB565 gains (0..4), then the first and last painted stand
    // values. Each word belongs to one source species across all LODs.
    std::array<uint32_t, 8> canopyPalette{};
    float bumps = 0.f;
    float startHour = 12.f, daySeconds = 0.f;
    using Body = ProceduralFrame::Body;
    std::array<Body, WindVolumes::Capacity> motion{};
    size_t bodyCount = 0;
    // Publish a bounded batch per game update. Each render drains it once.
    std::array<ProceduralFrame::Contact, WindVolumes::Capacity> contacts{};
    size_t contactCount = 0;
    bool AddContact(const ProceduralFrame::Contact& contact) {
        if (contactCount == contacts.size())
            return false;
        contacts[contactCount++] = contact;
        return true;
    }
    nlohmann::json daylight;
    float moonIntensity = 0.f;
    // The daylight horizon lights vertical faces in the analytic fallback
    // and in the sky seen by GI rays. The visible sky uses the atmosphere.
    std::optional<glm::vec3> daylightHorizon;

    glm::vec3 SkyHorizon(glm::vec3 sky, const daynight::Lighting& clock) const {
        if (!daylightHorizon)
            return sky;
        // The resolver already includes the sunset colour and moonlight.
        // Leave those intact as the diffuse daylight disappears.
        const float weight = clock.active ? clock.daylight * (1.f - clock.twilight) : 1.f;
        return glm::mix(sky, *daylightHorizon, weight);
    }

    // Zero retains percentile-only metering. Positive values set a ceiling
    // on broad highlights in pre-tonemap, exposure-adjusted linear light.
    float exposureHighlightKey = 0.f;
    std::optional<bool> ssr, ssgi, diffuseProbes;
    AtmosphereSettings atmosphere;

    // A stylized full moon opposite the sun shares the shadowed directional
    // slot after sunset. Probe keys and weather still follow the solar clock.
    void ApplyMoon(SceneEnv& env, const daynight::Lighting& clock) const {
        if (!clock.active || moonIntensity <= 0.f || clock.sun.elevation >= 0.f)
            return;
        const float rise = daynight::Smooth(0.f, 12.f, -clock.sun.elevation);
        env.sunAzimuth = std::fmod(clock.sun.azimuth + 180.f, 360.f);
        env.sunElevation = -clock.sun.elevation;
        env.sunColor = {.46f, .66f, 1.f};
        env.sunIntensity = moonIntensity * rise;
        // A small fraction of moonlight reaches vertical and shadowed
        // surfaces from the sky. The renderer multiplies the sky colour by
        // skyIntensity, and expects Lambertian radiance in that product.
        if (env.skyIntensity > 0.f) {
            const float skyRadiance = env.sunIntensity * (.12f / daynight::kPi);
            env.skyColor += env.sunColor * (skyRadiance / env.skyIntensity);
        }
    }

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
        // Preserve the resolved skybox look while still applying map post effects.
        SceneEnv fallback;
        auto& env = scene.environment.skyboxAtmosphere ? fallback : scene.defaultEnvironment;
        env.fogQuality = 2;
        env.volumetricSteps = 56;
        env.volumetricMaxDistance = 1450.f;
        env.volumetricUseSun = true;
        ApplyAtmosphere(env, light, &settings);
        // Keep the authored sun through bind-time light election. The scene
        // resolver seeds volumetrics and exposure only for authored environments.
        if (scene.environment.skyboxAtmosphere)
            return;
        scene.environment = env;
        scene.envAuthored = true;
    }

    // Both source preview and packaged worlds transfer ownership of the
    // decoded grids here. Apply the same palette and weather resolution.
    void BindTerrain(smvk::terrain::TerrainMeta& meta, worldchannels::WorldChannels& channels);

    static WorldEffects Read(const nlohmann::json& map,
                             const std::function<ProceduralGraph(const std::string&)>& resolve) {
        WorldEffects result;
        result.ecotopes = MapEcotopes::Read(map, resolve);
        result.palettes = EffectPalettes::Read(map, result.ecotopes, resolve);
        if (map.contains("ssr"))
            result.ssr = map.at("ssr").get<bool>();
        if (map.contains("ssgi"))
            result.ssgi = map.at("ssgi").get<bool>();
        if (map.contains("diffuseProbes"))
            result.diffuseProbes = map.at("diffuseProbes").get<bool>();
        if (map.contains("weather"))
            result.weather =
                worldchannels::WeatherProfile::Read(map.at("weather"), result.ecotopes);
        if (map.contains("canopyPalette")) {
            const auto& table = map.at("canopyPalette");
            if (!table.is_array() || table.size() > result.canopyPalette.size())
                throw std::runtime_error("expected up to eight canopy accents");
            const auto byte = [](const auto& n) {
                if (!n.is_number_integer() || n < 0 || n > 255)
                    throw std::runtime_error("invalid canopy stand byte");
                return n.template get<uint32_t>();
            };
            for (const auto& entry : table) {
                const auto slot = byte(entry.at("prototype"));
                const auto lo = byte(entry.at("standMin"));
                const auto hi = byte(entry.at("standMax"));
                const auto& gain = entry.at("gain");
                if (slot >= result.canopyPalette.size() || result.canopyPalette[slot] || lo > hi ||
                    !gain.is_array() || gain.size() != 3)
                    throw std::runtime_error("invalid canopy accent");
                uint32_t word = (lo << 16u) | (hi << 24u);
                for (uint32_t i = 0; i < 3; ++i) {
                    const float v = gain[i].get<float>();
                    if (!(v >= 0.f && v <= 4.f))
                        throw std::runtime_error("invalid canopy colour gain");
                    const auto k = uint32_t(std::round(v * (i == 1 ? 63.f : 31.f) / 4.f));
                    word |= k << (i == 0 ? 0u : (i == 1 ? 5u : 11u));
                }
                if ((word & 65535u) == 0u)
                    throw std::runtime_error("empty canopy colour gain");
                result.canopyPalette[slot] = word;
            }
        }
        if (map.contains("moonIntensity")) {
            result.moonIntensity = map.at("moonIntensity").get<float>();
            if (!(result.moonIntensity >= 0 && result.moonIntensity <= 1.e6f))
                throw std::runtime_error("invalid moon intensity");
        }
        if (map.contains("daylightHorizon")) {
            const auto& rgb = map.at("daylightHorizon");
            if (!rgb.is_array() || rgb.size() != 3)
                throw std::runtime_error("expected three linear daylight horizon channels");
            glm::vec3 tint{};
            for (int i = 0; i < 3; ++i) {
                if (!rgb[i].is_number())
                    throw std::runtime_error("invalid daylight horizon channel");
                tint[i] = rgb[i].get<float>();
                if (!(tint[i] >= 0.f && tint[i] <= 1.f))
                    throw std::runtime_error("daylight horizon channel outside [0,1]");
            }
            result.daylightHorizon = tint;
        }
        result.exposureHighlightKey = map.value("exposureHighlightKey", 0.f);
        if (!(result.exposureHighlightKey >= 0.f && std::isfinite(result.exposureHighlightKey)))
            throw std::runtime_error("invalid exposure highlight key");
        result.atmosphere = ReadAtmosphereScale(map);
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
        // 2.55 m cap: keep in sync with kMaxTerrainUpDisplacement's bump ceiling
        // in engine/src/Rendergraph/terrain.cpp (the CPU cull must contain this).
        result.bumps = map.value("snowBumpsCm", 0.f) * .01f;
        if (!(result.bumps >= 0 && result.bumps <= 2.55f))
            throw std::runtime_error("invalid surface bumps");
        if (map.contains("clouds")) {
            tour::worldchannels::CloudCover clouds;
            const auto& config = map.at("clouds");
            if (!config.is_object())
                throw std::runtime_error("expected a clouds object");
            for (const auto& [key, value] : config.items()) {
                if (key == "coverage" || key == "convection")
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
            const auto readGrid = [&](const char* key, std::vector<uint8_t>& values) {
                const auto& rows = config.at(key);
                if (!rows.is_array() || rows.size() != clouds.side)
                    throw std::runtime_error(std::string("wrong cloud grid height for ") + key);
                for (const auto& row : rows) {
                    if (!row.is_array() || row.size() != clouds.side)
                        throw std::runtime_error(std::string("wrong cloud grid width for ") + key);
                    for (const auto& weight : row) {
                        if (!weight.is_number_integer() || weight < 0 || weight > 255)
                            throw std::runtime_error(std::string("expected byte cloud ") + key);
                        values.push_back(weight.get<uint8_t>());
                    }
                }
            };
            readGrid("coverage", clouds.coverage);
            if (config.contains("convection"))
                readGrid("convection", clouds.convection);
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

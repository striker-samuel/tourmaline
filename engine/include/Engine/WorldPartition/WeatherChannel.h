// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Graph/procedural_map.h>
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/WorldPartition/WeatherState.h>
#include <Engine/WorldPartition/WorldChannels.h>
#include <cmath>
#include <optional>
#include <vector>

namespace tour::worldchannels {

// Derived surface channel. The existing ecotope masks supply the spatial
// samples. Climate controls stay in the palette, with no second terrain grid.
struct WeatherProfile {
    static WeatherState State(const std::string& name) {
        for (size_t i = 0; i < WeatherNames.size(); ++i)
            if (name == WeatherNames[i])
                return WeatherState(i);
        throw std::runtime_error("unknown weather profile " + name);
    }
    std::optional<WeatherState> active;
    float stormStrength = .55f;
    struct Climate {
        WeatherState state = WeatherState::Clear;
        float temperatureC = 20.f;
        float fogDensityScale = 1.f;
        float sunScatterScale = 1.f;
        // Optional endpoint at zero canopy coverage. The usual value
        // remains in effect throughout the habitat when omitted.
        std::optional<float> openSunScatterScale;
        // Scale the sky lighting on surfaces, independent of the visible dome.
        float daylightIblScale = 1.f;
        std::optional<float> openFogDensityScale;
    };
    std::array<Climate, MapEcotopes::Count> climate{};
    float stormExtinction = .0016f;
    float windGain = 1.15f;
    float heatPixels = 3.f;
    float lapseRate = 6.5f; // degrees Celsius per atmospheric kilometre
    float nightCooling = 8.f;

    // Ellipsoids in world metres. Attenuate only the clear-weather haze,
    // leaving the physical distance and temperature scales untouched.
    struct ClearAirZone {
        glm::vec3 center{};
        glm::vec3 inverseRadii{1.f};
        float fogScale = 1.f;
        float aerialScale = 1.f;
    };
    std::vector<ClearAirZone> clearAirZones;

    static WeatherProfile Read(const nlohmann::json& j, const MapEcotopes& map) {
        WeatherProfile p;
        auto number = [](const nlohmann::json& v, float high, float low = 0.f) {
            if (v.is_number()) {
                float f = v.get<float>();
                if (f >= low && f <= high)
                    return f;
            }
            throw std::runtime_error("invalid weather value");
        };
        if (!j.is_object() || !j.at("ecotopes").is_object())
            throw std::runtime_error("expected weather profiles by ecotope");
        for (const auto& [key, value] : j.items()) {
            if (key == "active")
                p.active = State(value.get<std::string>());
            else if (key == "stormStrength")
                p.stormStrength = number(value, .99f, .01f);
            else if (key == "stormExtinction")
                p.stormExtinction = number(value, .1f);
            else if (key == "windGain")
                p.windGain = number(value, 4.f);
            else if (key == "heatPixels")
                p.heatPixels = number(value, 12.f);
            else if (key == "lapseRate")
                p.lapseRate = number(value, 40.f);
            else if (key == "nightCooling")
                p.nightCooling = number(value, 60.f);
            else if (key == "clearAirZones") {
                if (!value.is_array())
                    throw std::runtime_error("expected a list of clear air zones");
                for (const auto& zone : value) {
                    if (!zone.is_object() || zone.size() != 4 || !zone.contains("center") ||
                        !zone.contains("radii") || !zone.contains("fogScale") ||
                        !zone.contains("aerialScale"))
                        throw std::runtime_error("invalid clear air zone");
                    const auto& center = zone.at("center");
                    const auto& radii = zone.at("radii");
                    if (!center.is_array() || center.size() != 3 || !radii.is_array() ||
                        radii.size() != 3)
                        throw std::runtime_error("expected three clear air coordinates and radii");
                    ClearAirZone z;
                    for (int i = 0; i < 3; ++i) {
                        z.center[i] = number(center[i], 1.e8f, -1.e8f);
                        z.inverseRadii[i] = 1.f / number(radii[i], 1.e8f, .01f);
                    }
                    z.fogScale = number(zone.at("fogScale"), 1.f);
                    z.aerialScale = number(zone.at("aerialScale"), 1.f);
                    p.clearAirZones.push_back(z);
                }
            } else if (key != "ecotopes")
                throw std::runtime_error("unknown weather property " + key);
        }
        std::array<const nlohmann::json*, MapEcotopes::Count> assigned{};
        for (const auto& [name, profile] : j.at("ecotopes").items()) {
            if (!map.names.contains(name) || !profile.is_object())
                throw std::runtime_error("invalid weather ecotope " + name);
            const auto slot = map.names.at(name);
            if (assigned[slot] && *assigned[slot] != profile)
                throw std::runtime_error("conflicting weather profiles on shared mask");
            assigned[slot] = &profile;
            auto& row = p.climate[slot];
            for (const auto& [field, value] : profile.items()) {
                if (field == "profile")
                    row.state = State(value.get<std::string>());
                else if (field == "temperatureC")
                    row.temperatureC = number(value, 80.f, -100.f);
                else if (field == "fogDensityScale")
                    row.fogDensityScale = number(value, 4.f);
                else if (field == "openFogDensityScale")
                    row.openFogDensityScale = number(value, 4.f);
                else if (field == "sunScatterScale")
                    row.sunScatterScale = number(value, 4.f);
                else if (field == "openSunScatterScale")
                    row.openSunScatterScale = number(value, 4.f);
                else if (field == "daylightIblScale")
                    row.daylightIblScale = number(value, 4.f);
                else
                    throw std::runtime_error("unknown weather control " + field);
            }
        }
        return p;
    }
};

struct WeatherSample {
    WeatherState state = WeatherState::Clear;
    float storm = 0.f, heat = 0.f, temperatureC = 0.f;
    float Rain() const {
        // Complement the snow graph's freezing band. Squaring the storm
        // response keeps a clear separation between showers and downpours.
        return storm * storm * glm::smoothstep(0.f, 4.f, temperatureC);
    }
    float windScale = 1.f, extinction = 0.f, heatPixels = 0.f;
    float fogDensityScale = 1.f, sunScatterScale = 1.f;
    float iblScale = 1.f;
    float aerialScale = 1.f;
};

class WeatherChannel final : public IWorldChannel {
  public:
    static constexpr ChannelId Id = 0x5745415448455201ull;
    WeatherChannel(WorldId world, double size, uint32_t samples, WeatherProfile profile)
        : desc_{Id,
                world,
                "weather",
                Domain::Surface2D,
                ValueKind::Vector2,
                worldpartition::StreamLayer::Environment,
                size,
                samples,
                false},
          profile_(std::move(profile)) {}
    const ChannelDesc& Descriptor() const noexcept override {
        return desc_;
    }

    WeatherSample Sample(const std::array<float, MapEcotopes::Count>& weights,
                         float daylight,
                         float groundY,
                         const AtmosphereSettings& air,
                         float previous = -1.f,
                         float dt = 0.f,
                         std::optional<WeatherState> overrideState = {},
                         float canopy = 1.f,
                         std::optional<glm::vec3> position = {}) const {
        float temperature = 20.f, severity = 0.f;
        float fog = 1.f, scatter = 1.f, ibl = 1.f;
        // The green channel encodes the placement probability, which
        // reaches a closed stand well before every site holds a tree.
        const float cover = glm::smoothstep(.025f, .32f, canopy);
        for (size_t i = 0; i < weights.size(); ++i) {
            const auto& row = profile_.climate[i];
            temperature += (row.temperatureC - 20.f) * weights[i];
            severity += float(row.state) * weights[i];
            const float density =
                row.openFogDensityScale
                    ? glm::mix(*row.openFogDensityScale, row.fogDensityScale, cover)
                    : row.fogDensityScale;
            fog += (density - 1.f) * weights[i];
            const float light = row.openSunScatterScale
                                    ? glm::mix(*row.openSunScatterScale, row.sunScatterScale, cover)
                                    : row.sunScatterScale;
            scatter += (light - 1.f) * weights[i];
            ibl += (row.daylightIblScale - 1.f) * weights[i];
        }
        // Profiles are daytime temperatures at the atmospheric datum. Use
        // physical height here, never the camera's optional sky altitude bias.
        const float altitudeKm = (groundY - air.referenceY) * air.heightScale * .001f;
        temperature -= profile_.lapseRate * altitudeKm + profile_.nightCooling * (1.f - daylight);
        // Quantize the weighted class, not the temperature. A capture has
        // no previous view and always resolves the exact authored profile.
        const WeatherState state = (overrideState ? overrideState : profile_.active)
                                       .value_or(severity >= 1.5f  ? WeatherState::HeavyStorm
                                                 : severity >= .5f ? WeatherState::Storm
                                                                   : WeatherState::Clear);
        const float target = state == WeatherState::HeavyStorm ? 1.f
                             : state == WeatherState::Storm    ? profile_.stormStrength
                                                               : 0.f;
        const float storm = previous < 0.f || std::abs(previous - target) < 1.e-4f
                                ? target
                                : glm::mix(target, previous, std::exp(-std::max(0.f, dt) * 2.5f));
        const float heat = glm::smoothstep(27.f, 36.f, temperature) * daylight * (1.f - storm);
        // The strongest opening wins per component. Overlapping shore
        // volumes cannot multiply away the remaining fog. The outer 32%
        // feathers out before the next valley or a flight above the lake.
        glm::vec2 visibility(1.f);
        if (position && storm < 1.f) {
            for (const auto& zone : profile_.clearAirZones) {
                const glm::vec3 q = (*position - zone.center) * zone.inverseRadii;
                const float d2 = glm::dot(q, q);
                if (d2 >= 1.f)
                    continue;
                const float edge = glm::smoothstep(.68f, 1.f, std::sqrt(d2));
                const glm::vec2 scales(zone.fogScale, zone.aerialScale);
                visibility = glm::min(visibility, glm::mix(scales, glm::vec2(1.f), edge));
            }
            visibility = glm::mix(visibility, glm::vec2(1.f), storm);
        }
        return {state,
                storm,
                heat,
                temperature,
                1.f + storm * profile_.windGain,
                storm * profile_.stormExtinction,
                heat * profile_.heatPixels,
                std::clamp(fog, 0.f, 4.f) * visibility.x,
                std::clamp(scatter, 0.f, 4.f),
                glm::mix(1.f, std::clamp(ibl, 0.f, 4.f), daylight),
                visibility.y};
    }

  private:
    ChannelDesc desc_;
    WeatherProfile profile_;
};
} // namespace tour::worldchannels

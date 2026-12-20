// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Graph/procedural_map.h>
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/WorldPartition/WorldChannels.h>
#include <optional>

namespace tour::worldchannels {

// Derived surface channel. The existing ecotope masks supply the spatial
// samples. Climate controls stay in the palette, with no second terrain grid.
enum class WeatherState : uint8_t { Clear, Storm, HeavyStorm };
inline constexpr std::array<const char*, 3> WeatherNames{"clear", "storm", "heavyStorm"};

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
    };
    std::array<Climate, MapEcotopes::Count> climate{};
    float stormExtinction = .0016f;
    float windGain = 1.15f;
    float heatPixels = 3.f;
    float lapseRate = 6.5f; // degrees Celsius per atmospheric kilometre
    float nightCooling = 8.f;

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
            else if (key != "ecotopes")
                throw std::runtime_error("unknown weather property " + key);
        }
        for (const auto& [name, profile] : j.at("ecotopes").items()) {
            if (!map.names.contains(name) || !profile.is_object())
                throw std::runtime_error("invalid weather ecotope " + name);
            auto& row = p.climate[map.names.at(name)];
            for (const auto& [field, value] : profile.items()) {
                if (field == "profile")
                    row.state = State(value.get<std::string>());
                else if (field == "temperatureC")
                    row.temperatureC = number(value, 80.f, -100.f);
                else if (field == "fogDensityScale")
                    row.fogDensityScale = number(value, 4.f);
                else if (field == "sunScatterScale")
                    row.sunScatterScale = number(value, 4.f);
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
    float windScale = 1.f, extinction = 0.f, heatPixels = 0.f;
    float fogDensityScale = 1.f, sunScatterScale = 1.f;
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
                         float dt = 0.f) const {
        float temperature = 20.f, severity = 0.f;
        float fog = 1.f, scatter = 1.f;
        for (size_t i = 0; i < weights.size(); ++i) {
            const auto& row = profile_.climate[i];
            temperature += (row.temperatureC - 20.f) * weights[i];
            severity += float(row.state) * weights[i];
            fog += (row.fogDensityScale - 1.f) * weights[i];
            scatter += (row.sunScatterScale - 1.f) * weights[i];
        }
        // Profiles are daytime temperatures at the atmospheric datum. Use
        // physical height here, never the camera's optional sky altitude bias.
        const float altitudeKm = (groundY - air.referenceY) * air.heightScale * .001f;
        temperature -= profile_.lapseRate * altitudeKm + profile_.nightCooling * (1.f - daylight);
        // Quantize the weighted class, not the temperature. A capture has
        // no previous view and always resolves the exact authored profile.
        const WeatherState state =
            profile_.active.value_or(severity >= 1.5f  ? WeatherState::HeavyStorm
                                     : severity >= .5f ? WeatherState::Storm
                                                       : WeatherState::Clear);
        const float target = state == WeatherState::HeavyStorm ? 1.f
                             : state == WeatherState::Storm    ? profile_.stormStrength
                                                               : 0.f;
        const float storm = previous < 0.f || std::abs(previous - target) < 1.e-4f
                                ? target
                                : glm::mix(target, previous, std::exp(-std::max(0.f, dt) * 2.5f));
        const float heat = glm::smoothstep(27.f, 36.f, temperature) * daylight * (1.f - storm);
        return {state,
                storm,
                heat,
                temperature,
                1.f + storm * profile_.windGain,
                storm * profile_.stormExtinction,
                heat * profile_.heatPixels,
                std::clamp(fog, 0.f, 4.f),
                std::clamp(scatter, 0.f, 4.f)};
    }

  private:
    ChannelDesc desc_;
    WeatherProfile profile_;
};
} // namespace tour::worldchannels

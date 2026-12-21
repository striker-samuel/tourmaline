// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/Scene/scene.h>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace tour {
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
}

} // namespace tour

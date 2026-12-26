// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Scene/atmosphere_profile.h>  // ApplyAtmosphere, ReadAtmosphereScale
#include <Engine/Scene/atmosphere_settings.h> // AtmosphereSettings
#include <Engine/Scene/scene_payloads.h>      // SceneEnv
#include <cmath>
#include <nlohmann/json.hpp>
#include <string>

namespace tour {

// A reusable procedural sky definition (the "skybox asset"). Unlike a
// scene's SceneEnv — authored inline per scene — a SkyboxAsset is a named,
// identity-bearing asset a scene or world references by URI
// (SceneEnv::skyboxUri). It owns the full sky/sun/fog/volumetric look
// (SceneEnv) and the physical single-scattering profile (AtmosphereSettings).
// Image backdrops are unsupported by the procedural pass.
struct SkyboxAsset {
    // Sky / sun / fog / volumetric look (reused wholesale — this is the
    // same block scenes author inline, made reusable). The nested
    // SceneEnv::skyboxUri is ignored and must stay empty: the scene owns
    // the reference, the asset owns the definition.
    SceneEnv environment{};
    // Physical single-scattering profile (rayleigh/mie/g/height scales/
    // aerial perspective). Sanitize() clamps to the authored ranges.
    AtmosphereSettings atmosphere{};
};

// Parse a .skybox JSON object into a SkyboxAsset. Recognised keys:
//   { any atmosphere setting ... }        -> environment (via ApplyAtmosphere)
//   { "atmosphereScale": { ... } }        -> atmosphere (via ReadAtmosphereScale)
// Throws std::runtime_error on unknown/invalid keys (same contract as the
// atmosphere profile reader).
inline SkyboxAsset ReadSkyboxAsset(const nlohmann::json& asset) {
    if (!asset.is_object())
        throw std::runtime_error("expected a skybox object");
    SkyboxAsset out;
    nlohmann::json profile = nlohmann::json::object();
    for (const auto& [key, value] : asset.items()) {
        if (key == "atmosphereScale") {
            out.atmosphere = ReadAtmosphereScale(asset);
        } else if (key == "panorama" || key == "panoramaBlend") {
            // Accept only the inert defaults emitted by older writers.
            if (key == "panorama" ? value != "" : value != 0)
                throw std::runtime_error(
                    "skybox panoramas are unsupported by the procedural sky pass");
        } else if (key == "bloomIntensity" || key == "manualExposure") {
            throw std::runtime_error(key + " belongs to scene render settings, not a skybox");
        } else {
            profile[key] = value; // atmosphere setting (validated by ApplyAtmosphere)
        }
    }
    if (!profile.empty()) {
        // The sun fields ride the `daylight` gate of ApplyAtmosphere (a
        // global look may set the sun; a local zone may not). A skybox IS
        // a global sky definition, so pass a scratch render-settings to
        // enable sunColor/sunAzimuth/sunElevation/sunIntensity; the postfx
        // fields it would also write are simply discarded.
        SceneRenderSettings scratch;
        ApplyAtmosphere(out.environment, profile, &scratch);
        auto& env = out.environment;
        env.fogQuality = env.volumetrics > 0 ? 2 : (env.fogDensity > 0 ? 1 : 0);
    }
    return out;
}

// Serialize a SkyboxAsset back to a .skybox JSON object (editor save +
// cook round-trip). Emits the atmosphere profile in the compact
// ApplyAtmosphere key space and the scattering profile via the
// AtmosphereParameters key table.
inline nlohmann::json WriteSkyboxAsset(const SkyboxAsset& asset) {
    nlohmann::json out = nlohmann::json::object();
    const SceneEnv& e = asset.environment;
    auto rgb = [](const glm::vec3& v) { return nlohmann::json::array({v.x, v.y, v.z}); };
    out["skyColor"] = rgb(e.skyColor);
    out["skyIntensity"] = e.skyIntensity;
    out["sunColor"] = rgb(e.sunColor);
    out["sunAzimuth"] = e.sunAzimuth;
    out["sunElevation"] = e.sunElevation;
    out["sunIntensity"] = e.sunIntensity;
    out["fogColor"] = rgb(e.fogColor);
    out["fogDensity"] = e.fogDensity;
    out["density"] = e.volumetricDensity;
    out["scattering"] = e.volumetrics;
    out["heightBase"] = e.volumetricHeightBase;
    out["heightFalloff"] = e.volumetricHeightFalloff;
    out["anisotropy"] = e.volumetricAnisotropy;
    out["sunScattering"] = e.volumetricSun;
    nlohmann::json air = nlohmann::json::object();
    for (const auto& p : AtmosphereParameters)
        air[p.key] = asset.atmosphere.*p.field;
    out["atmosphereScale"] = std::move(air);
    return out;
}

} // namespace tour

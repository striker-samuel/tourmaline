// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace tour {
// Optical units never move geometry, local volumes, lights or shadow rays.
// Store scales separately so a compressed map can keep tall mountains.
struct AtmosphereSettings {
    float distanceScale = 1.f;
    float heightScale = 1.f;
    float rayleigh = 1.f;
    float mie = 1.f;
    float anisotropy = .76f;
    float rayleighHeightKm = 8.f;
    float mieHeightKm = 1.2f;
    float referenceY = 0.f;
    float cameraAltitude = 0.f;
    float aerialPerspective = 0.f; // optical depth multiplier for distant geometry

    // The original sky observes from two metres above the surface.
    float ObserverKm(float eyeY) const {
        if (!std::isfinite(eyeY) || cameraAltitude == 0)
            return .002f;
        const float altitude = std::clamp((eyeY - referenceY) * heightScale * .001f, .002f, 90.f);
        return .002f + cameraAltitude * (altitude - .002f);
    }
    AtmosphereSettings Sanitized() const;
};

struct AtmosphereParameter {
    const char* key;
    const char* pin;
    float AtmosphereSettings::* field;
    float low, high;
};
inline constexpr AtmosphereParameter AtmosphereParameters[] = {
    {"distanceScale",
     "TOURMALINE_ATMOSPHERE_DISTANCE",
     &AtmosphereSettings::distanceScale,
     .01f,
     100.f},
    {"heightScale", "TOURMALINE_ATMOSPHERE_HEIGHT", &AtmosphereSettings::heightScale, .01f, 100.f},
    {"aerialPerspective",
     "TOURMALINE_ATMOSPHERE_AERIAL",
     &AtmosphereSettings::aerialPerspective,
     0.f,
     4.f},
    {"rayleigh", "TOURMALINE_ATMOSPHERE_RAYLEIGH", &AtmosphereSettings::rayleigh, 0.f, 8.f},
    {"mie", "TOURMALINE_ATMOSPHERE_MIE", &AtmosphereSettings::mie, 0.f, 20.f},
    {"anisotropy", "TOURMALINE_ATMOSPHERE_G", &AtmosphereSettings::anisotropy, -.9f, .95f},
    {"rayleighHeightKm",
     "TOURMALINE_ATMOSPHERE_RAYLEIGH_KM",
     &AtmosphereSettings::rayleighHeightKm,
     .5f,
     20.f},
    {"mieHeightKm", "TOURMALINE_ATMOSPHERE_MIE_KM", &AtmosphereSettings::mieHeightKm, .05f, 10.f},
    {"referenceY",
     "TOURMALINE_ATMOSPHERE_REFERENCE_Y",
     &AtmosphereSettings::referenceY,
     -1e6f,
     1e6f},
    {"cameraAltitude",
     "TOURMALINE_ATMOSPHERE_CAMERA_ALTITUDE",
     &AtmosphereSettings::cameraAltitude,
     0.f,
     1.f}};
inline AtmosphereSettings AtmosphereSettings::Sanitized() const {
    AtmosphereSettings safe;
    for (const auto& p : AtmosphereParameters) {
        const auto v = this->*p.field;
        if (std::isfinite(v))
            safe.*p.field = std::clamp(v, p.low, p.high);
    }
    return safe;
}
struct AtmosphereOverrides {
    std::array<std::optional<float>, std::size(AtmosphereParameters)> values{};
    void Apply(AtmosphereSettings& target) const {
        for (size_t i = 0; i < values.size(); ++i)
            if (values[i])
                target.*AtmosphereParameters[i].field = *values[i];
    }
};
} // namespace tour

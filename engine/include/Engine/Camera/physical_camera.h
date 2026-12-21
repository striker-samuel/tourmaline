// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <string_view>

namespace tour {

// Vertical film fit. The viewport aspect determines the horizontal crop.
// Lens dimensions are in mm, while the scene and focus plane use metres.
struct PhysicalCamera {
    bool enabled = false;
    float focalLengthMm = 50;
    float sensorHeightMm = 24;
    float aperture = 4; // f-number
    float focusDistance = 8;
    float shutterSpeed = 60; // reciprocal seconds
    float iso = 100;
    float exposureCompensation = 0; // stops

    float verticalFovDeg() const {
        return 114.591559f * std::atan(sensorHeightMm / (2 * focalLengthMm));
    }
    float ev100() const {
        return std::log2(aperture * aperture * shutterSpeed * 100.f / iso);
    }
    float exposure() const {
        // Saturation-based exposure. Positive compensation brightens the shot.
        return std::exp2(exposureCompensation - ev100()) / 1.2f;
    }
    float focusMeters() const {
        // A real image requires focus beyond the focal length. Retain the
        // requested distance when switching lenses, clamp only for rendering.
        return std::max(focusDistance, (focalLengthMm + 1.f) * .001f);
    }
    float cocRadiusAtInfinity(float heightPx) const {
        // Thin-lens blur radius at depth z is this coefficient times
        // abs(1 - focus/z). Convert the sensor diameter to a pixel radius.
        return .5f * heightPx * focalLengthMm * focalLengthMm /
               (sensorHeightMm * aperture * (1000.f * focusMeters() - focalLengthMm));
    }
    float shutterFraction(float frameSeconds) const {
        // Motion vectors span one frame, so longer exposures saturate there.
        return 1.f / std::max(1.f, shutterSpeed * frameSeconds);
    }
    bool valid() const;
};

struct LensProperty {
    const char* name;
    float PhysicalCamera::* member;
    float low, high;
};

// Shared by editor commands, .tour replay and the physical camera payload.
// The order here is also the wire order following the camera name.
inline constexpr LensProperty kLensProperties[] = {
    {"focalLengthMm", &PhysicalCamera::focalLengthMm, 4, 600},
    {"sensorHeightMm", &PhysicalCamera::sensorHeightMm, 12, 70},
    {"aperture", &PhysicalCamera::aperture, .7f, 64},
    {"focusDistance", &PhysicalCamera::focusDistance, .05f, 100000},
    {"shutterSpeed", &PhysicalCamera::shutterSpeed, 1, 8000},
    {"iso", &PhysicalCamera::iso, 25, 102400},
    {"exposureCompensation", &PhysicalCamera::exposureCompensation, -10, 10},
};
inline constexpr const LensProperty* FindLensProperty(std::string_view name) {
    for (const auto& p : kLensProperties)
        if (p.name == name)
            return &p;
    return nullptr;
}

inline bool PhysicalCamera::valid() const {
    for (const auto& p : kLensProperties)
        if (!(this->*p.member >= p.low && this->*p.member <= p.high))
            return false;
    return true;
}
} // namespace tour

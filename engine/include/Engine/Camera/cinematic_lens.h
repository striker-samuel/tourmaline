// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cmath>
#include <glm/glm.hpp>
#include <optional>
#include <span>

namespace tour {

// Distances are along the optical axis in metres, radii in render pixels.
// Zero radius or shutter scale switches the corresponding effect off.
struct CinematicLens {
    float focusDistance = 8;
    float focusRange = 2;
    float blurRadius = 0;
    float exposureStops = 0;
    float motionBlur = 0;

    bool Valid() const {
        return focusDistance >= .001f && focusDistance <= 100000.f && focusRange >= 0 &&
               focusRange <= 100000.f && blurRadius >= 0 && blurRadius <= 64 &&
               exposureStops >= -16 && exposureStops <= 16 && motionBlur >= 0 && motionBlur <= 2;
    }
};

struct CinematicLensKey {
    float seconds = 0;
    float fovY = 45;
    CinematicLens lens;
};

inline bool ValidLensTrack(std::span<const CinematicLensKey> keys) {
    float last = -1;
    for (const auto& k : keys) {
        if (!(k.seconds >= 0 && k.seconds > last && std::isfinite(k.seconds) && k.fovY >= 10 &&
              k.fovY <= 120 && k.lens.Valid()))
            return false;
        last = k.seconds;
    }
    return true;
}

// Shot-local time. Hold each end, ease in/out at each key, never cross a cut.
inline std::optional<CinematicLensKey> SampleLensTrack(std::span<const CinematicLensKey> keys,
                                                       float seconds) {
    if (keys.empty() || !std::isfinite(seconds))
        return std::nullopt;
    if (seconds <= keys.front().seconds)
        return keys.front();
    if (seconds >= keys.back().seconds)
        return keys.back();
    const auto it = std::upper_bound(
        keys.begin(), keys.end(), seconds, [](float t, const auto& k) { return t < k.seconds; });
    const auto& a = *(it - 1);
    const auto& b = *it;
    const float t = glm::smoothstep(a.seconds, b.seconds, seconds);
    return CinematicLensKey{seconds,
                            std::lerp(a.fovY, b.fovY, t),
                            {std::lerp(a.lens.focusDistance, b.lens.focusDistance, t),
                             std::lerp(a.lens.focusRange, b.lens.focusRange, t),
                             std::lerp(a.lens.blurRadius, b.lens.blurRadius, t),
                             std::lerp(a.lens.exposureStops, b.lens.exposureStops, t),
                             std::lerp(a.lens.motionBlur, b.lens.motionBlur, t)}};
}

// Mirrors DofLensDistance. A click near an edge must focus the same plane
// as one in the centre. Reversed-Z clear (sky) has no pickable surface.
inline std::optional<float> FocusPlaneDistance(const glm::mat4& invProj,
                                               glm::vec2 uv,
                                               float depth) {
    if (!(depth > 0 && depth <= 1))
        return std::nullopt;
    const auto v = invProj * glm::vec4(uv * 2.f - 1.f, depth, 1.f);
    if (!(v.w > 0))
        return std::nullopt;
    const float distance = -v.z / v.w;
    if (!(distance > 0 && distance <= 100000.f))
        return std::nullopt;
    return std::max(distance, .001f);
}

inline float FocusDragRadius(float initial, float dxInViewportWidths) {
    return std::clamp(initial + 64.f * dxInViewportWidths, 0.f, 64.f);
}

} // namespace tour

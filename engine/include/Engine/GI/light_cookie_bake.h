// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <glm/glm.hpp>
#include <span>
#include <string>
#include <vector>

namespace tour {
struct World;
struct LightCookieBake;

// Position-only indexed draw in the runtime SpotConeUV basis. Positive Z
// points down the cone. The vertex shader writes reversed depth near / Z.
struct SpotCookieCapture {
    std::vector<glm::vec3> vertices;
    std::vector<uint32_t> indices;
    float nearPlane = 0;
    float tanOuter = 0;
};

bool PrepareSpotCookieCapture(World& world,
                              const LightCookieBake& recipe,
                              SpotCookieCapture& out,
                              std::string& err);

// D32 (clear = 0) -> filtered exponential moments -> flat linear RGBA8.
// The receiver is a plane perpendicular to the spot axis.
bool ResolveSpotCookie(std::span<const float> depth,
                       uint32_t resolution,
                       float nearPlane,
                       float distance,
                       float softnessPixels,
                       std::vector<uint8_t>& rgba,
                       std::string& err);
} // namespace tour

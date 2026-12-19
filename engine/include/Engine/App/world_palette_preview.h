// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/WorldPartition/WorldPalette.h>
#include <glm/gtc/color_space.hpp>

namespace tour::ui {
// Unlit overhead preview. Use the same bed extinction as the water shader
// at normal incidence. Reflections, ripples and sun glints are view dependent.
inline glm::vec3 MapWaterColor(const worldchannels::WorldPalette& p,
                               glm::vec2 paint,
                               float depth,
                               glm::vec3 fallback) {
    using namespace worldchannels;
    if (!p.Enabled(PaletteBank::Water) && !p.Enabled(PaletteBank::Shallows))
        return fallback;
    const auto w = p.Weights(paint.x, paint.y);
    const auto deep = p.Enabled(PaletteBank::Water) ? p.Blend(PaletteBank::Water, w)
                                                    : glm::vec4(.013f, .093f, .115f, 1);
    const auto bed = p.Enabled(PaletteBank::Shallows) ? p.Blend(PaletteBank::Shallows, w)
                                                      : glm::vec4(.23f, .22f, .14f, 1);
    const auto t = glm::exp(-depth * deep.a * glm::vec3(.95f, .49f, .32f));
    return glm::convertLinearToSRGB(glm::mix(glm::vec3(deep), glm::vec3(bed), t)) * 255.f;
}
} // namespace tour::ui

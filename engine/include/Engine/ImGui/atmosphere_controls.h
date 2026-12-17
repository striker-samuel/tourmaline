// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Scene/atmosphere_settings.h>
#include <charconv>
#include <imgui.h>
#include <string>

namespace tour::ui {
inline void DrawAtmosphereControls(AtmosphereSettings& air, float cameraY) {
    if (!ImGui::TreeNode("World scale and sky scattering"))
        return;
    auto slider =
        [&](const char* label, float AtmosphereSettings::* field, bool logarithmic = false) {
            for (const auto& p : AtmosphereParameters)
                if (p.field == field) {
                    ImGui::SliderFloat(label,
                                       &(air.*field),
                                       p.low,
                                       p.high,
                                       "%.3f",
                                       ImGuiSliderFlags_AlwaysClamp |
                                           (logarithmic ? ImGuiSliderFlags_Logarithmic : 0));
                    break;
                }
        };
    using A = AtmosphereSettings;
    ImGui::TextWrapped("Set how much air a view ray crosses. These values leave world geometry, "
                       "lights and shadows in place.");
    slider("Air metres per unit", &A::distanceScale, true);
    slider("Vertical metres per unit", &A::heightScale, true);
    ImGui::TextDisabled("100 units = %.1f m of fog. 100 units up = %.1f m.",
                        100 * air.distanceScale,
                        100 * air.heightScale);
    if (ImGui::Button("Match vertical to distance"))
        air.heightScale = air.distanceScale;
    slider("Aerial perspective", &A::aerialPerspective);
    ImGui::TextWrapped("Set to 1 for physical distance haze on surfaces. Works beyond local fog "
                       "and with the fog tier off.");
    ImGui::SeparatorText("Physical sky");
    slider("Rayleigh strength", &A::rayleigh);
    slider("Mie haze", &A::mie);
    slider("Mie direction (g)", &A::anisotropy);
    slider("Rayleigh height (km)", &A::rayleighHeightKm, true);
    slider("Mie height (km)", &A::mieHeightKm, true);
    slider("Follow camera altitude", &A::cameraAltitude);
    ImGui::DragFloat("Sea level (world Y)",
                     &air.referenceY,
                     .5f,
                     -1e6f,
                     1e6f,
                     "%.2f",
                     ImGuiSliderFlags_AlwaysClamp);
    ImGui::TextDisabled("Sky observer %.1f m above sea level", air.ObserverKm(cameraY) * 1000.f);
    ImGui::TextWrapped(
        "Rayleigh controls blue scattering. Mie controls aerosol haze. Higher g concentrates the "
        "glow around the sun. Smaller heights keep air near the ground.");
    if (ImGui::Button("Copy atmosphereScale JSON")) {
        std::string text = "\"atmosphereScale\": {";
        const auto safe = air.Sanitized();
        for (const auto& p : AtmosphereParameters) {
            char number[48];
            const auto result = std::to_chars(number, number + sizeof(number), safe.*p.field);
            if (text.back() != '{')
                text += ',';
            text += "\n  \"";
            text += p.key;
            text += "\": ";
            text.append(number, result.ptr);
        }
        text += "\n}";
        ImGui::SetClipboardText(text.c_str());
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Paste this property into the top level of the terrain zone map.");
    if (ImGui::Button("Reset atmospheric scale and scattering"))
        air = {};
    ImGui::TreePop();
}
} // namespace tour::ui

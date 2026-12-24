// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/WorldPartition/EcotopeTable.h>
#include <Engine/WorldPartition/WorldPalette.h>
#include <glm/gtc/color_space.hpp>
#include <imgui.h>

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
inline void DrawWorldPalette(worldchannels::WorldPalette& palette,
                             const worldchannels::EcotopeTable& ecotopes,
                             bool preview) {
    using namespace worldchannels;
    if (!ImGui::TreeNode("World palette"))
        return;
    constexpr const char* channels[] = {"Base", "Red", "Blue"};
    constexpr const char* names[] = {"Deep water", "Shallows", "Soil", "Grass", "Simulation"};
    constexpr const char* scalar[] = {
        "Absorption", "Ripple strength", "Dry roughness", "Blade height (m)"};
    constexpr const char* sim[] = {"Moisture", "Fertility", "Traction", "Warmth"};
    ImGui::SeparatorText("Biomes");
    ImGui::TextWrapped("Expand a biome to see its blend at full coverage. "
                       "Enable groups below to preview their values.");
    for (unsigned i = 0; i < ecotopes.rows.size(); ++i) {
        const auto& row = ecotopes.rows[i];
        const auto weights = WorldPalette::Weights(row.heath / 255.f, row.wetland / 255.f);
        ImGui::PushID(int(i));
        if (ImGui::TreeNode("biome", "%s", row.Name())) {
            ImGui::Text("Base %.1f%%   Red %.1f%%   Blue %.1f%%",
                        weights.x * 100.f, weights.y * 100.f, weights.z * 100.f);
            for (unsigned b = 0; b < palette.banks.size(); ++b) {
                const auto bank = PaletteBank(b);
                if (!palette.Enabled(bank))
                    continue;
                const auto v = palette.Blend(bank, weights);
                if (bank == PaletteBank::Simulation) {
                    ImGui::TextUnformatted(names[b]);
                    for (int j = 0; j < 4; ++j)
                        ImGui::Text("  %s %.3f", sim[j], v[j]);
                } else {
                    const auto rgb = glm::convertLinearToSRGB(glm::vec3(v));
                    ImGui::ColorButton(names[b], ImVec4(rgb.r, rgb.g, rgb.b, 1.f),
                                       ImGuiColorEditFlags_NoDragDrop);
                    ImGui::SameLine();
                    ImGui::Text("%s  %s %.3f", names[b], scalar[b], v.w);
                }
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    ImGui::SeparatorText("Shared paint channels");
    ImGui::TextWrapped("Edits affect every biome using that channel. Colors use sRGB.");
    for (unsigned b = 0; b < palette.banks.size(); ++b) {
        auto bank = PaletteBank(b);
        ImGui::PushID(int(b));
        bool on = palette.Enabled(bank);
        if (ImGui::Checkbox(names[b], &on)) {
            if (on)
                palette.Enable(bank);
            else
                palette.Reset(bank);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Clear to restore the built-in values for this group.");
        if (on) {
            ImGui::Indent();
            for (unsigned k = 0; k < palette.keys.size(); ++k) {
                const auto key = PaletteKey(k);
                auto v = palette.Get(bank, key);
                ImGui::PushID(int(k));
                ImGui::TextUnformatted(channels[k]);
                ImGui::SameLine();
                if (ImGui::SmallButton("Apply to all")) {
                    for (unsigned i = 0; i < palette.keys.size(); ++i)
                        palette.Set(bank, PaletteKey(i), v);
                }
                bool changed = false;
                if (bank == PaletteBank::Simulation) {
                    for (int i = 0; i < 4; ++i)
                        changed |= ImGui::SliderFloat(
                            sim[i], &v[i], 0.f, 1.f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
                } else {
                    changed = ImGui::ColorEdit3("Color", &v.x);
                    changed |= ImGui::SliderFloat(scalar[b],
                                                  &v.w,
                                                  0.f,
                                                  palette.range[b],
                                                  "%.3f",
                                                  ImGuiSliderFlags_AlwaysClamp);
                }
                if (changed)
                    palette.Set(bank, key, v);
                ImGui::PopID();
            }
            ImGui::Unindent();
        }
        ImGui::PopID();
    }
    if (preview)
        ImGui::TextWrapped("Preview changes last until the world reloads. Copy these rows into "
                           "terrain.meta and recook to keep them.");
    if (ImGui::Button("Copy palette rows"))
        ImGui::SetClipboardText(PaletteText(palette).c_str());
    ImGui::TreePop();
}
} // namespace tour::ui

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
    ImGui::TextWrapped("Enable a group to see each biome at full coverage. "
                       "Expand a biome to edit its shared inputs. Colors use sRGB.");
    // Use byte counts for membership so rounding cannot introduce a phantom input.
    const auto contribution = [](const EcotopeRow& row, unsigned k) {
        const int counts[] = {255 - row.heath - row.wetland, row.heath, row.wetland};
        return counts[k];
    };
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
            auto editInput = [&](unsigned k) {
                const auto key = PaletteKey(k);
                auto v = palette.Get(bank, key);
                ImGui::PushID(int(k));
                if (ImGui::SmallButton("Apply to all biomes")) {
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
            };
            std::array<bool, WorldPalette::keys.size()> used{};
            for (unsigned i = 0; i < ecotopes.rows.size(); ++i) {
                const auto& row = ecotopes.rows[i];
                const auto weights = WorldPalette::Weights(row.heath / 255.f, row.wetland / 255.f);
                const auto value = palette.Blend(bank, weights);
                ImGui::PushID(int(i));
                if (bank != PaletteBank::Simulation) {
                    const auto rgb = glm::convertLinearToSRGB(glm::vec3(value));
                    ImGui::ColorButton("##blend", ImVec4(rgb.r, rgb.g, rgb.b, 1.f),
                                       ImGuiColorEditFlags_NoDragDrop);
                    ImGui::SameLine();
                }
                const bool open = ImGui::TreeNode("biome", "%s", row.Name());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", row.Name());
                if (bank == PaletteBank::Simulation) {
                    if (open)
                        for (int j = 0; j < 4; ++j)
                            ImGui::Text("%s %.3f", sim[j], value[j]);
                } else {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s %.3f", scalar[b], value.w);
                }
                for (unsigned k = 0; k < used.size(); ++k) {
                    const int amount = contribution(row, k);
                    if (!amount)
                        continue;
                    used[k] = true;
                    if (!open)
                        continue;
                    ImGui::Text("%s input (%.1f%%)", channels[k], amount * (100.f / 255.f));
                    std::string others;
                    for (unsigned j = 0; j < ecotopes.rows.size(); ++j) {
                        if (j == i || !contribution(ecotopes.rows[j], k))
                            continue;
                        if (!others.empty())
                            others += ", ";
                        others += ecotopes.rows[j].Name();
                    }
                    if (!others.empty())
                        ImGui::TextWrapped("Also affects %s", others.c_str());
                    editInput(k);
                }
                if (open)
                    ImGui::TreePop();
                ImGui::PopID();
            }
            // Unpainted source masks can still use inputs absent from all named rows.
            for (unsigned k = 0; k < used.size(); ++k) {
                if (!used[k] &&
                    ImGui::TreeNode(channels[k], "Source mask only (%s)", channels[k])) {
                    editInput(k);
                    ImGui::TreePop();
                }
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

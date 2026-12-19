#pragma once
#include <Engine/App/world_palette_preview.h>
#include <imgui.h>
namespace tour::ui {
inline void DrawWorldPalette(worldchannels::WorldPalette& palette, bool preview) {
    using namespace worldchannels;
    if (!ImGui::TreeNode("World palette"))
        return;
    ImGui::TextWrapped(
        "Ecotope weights blend these values across the world. Color controls use sRGB.");
    ImGui::TextDisabled("64 bytes per world when enabled. No extra mask texture.");
    constexpr const char* names[] = {"Deep water", "Shallows", "Soil", "Grass", "Simulation"};
    constexpr const char* scalar[] = {
        "Absorption", "Ripple strength", "Dry roughness", "Blade height (m)"};
    constexpr const char* sim[] = {"Moisture", "Fertility", "Traction", "Warmth"};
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
                ImGui::TextUnformatted(palette.keys[k].data());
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

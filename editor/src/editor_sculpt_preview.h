// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_sculpt.h"
#include <imgui.h>

namespace editor::brush {
inline void GridControls(const smvk::terrain::TerrainMeta& meta,
                         float requested,
                         float strength,
                         const tour::brush::Tip& tip,
                         int operation,
                         bool& fit) {
    ImGui::Checkbox("Fit tip to grid", &fit);
    ImGui::SetItemTooltip("Expand the tip so samples reach its core even at grid corners. "
                          "The preset and strength stay unchanged. Turn off to keep only "
                          "the minimum footprint of 0.8 sample spacings.");
    const SculptGrid grid(meta, requested, tip, operation, fit);
    ImGui::SameLine();
    ImGui::TextDisabled("Radius %.2f m", grid.radius);
    ImGui::SetItemTooltip("Effective radius at full pressure");
    if ((operation < 2 || operation == 4) && strength < .5f * grid.quantum)
        ImGui::TextColored(
            {1, .74f, .28f, 1}, "Below %.2f cm rounding threshold", 50 * grid.quantum);
    else if (grid.limited)
        ImGui::TextColored({1, .74f, .28f, 1}, "Fit capped. Widen the tip.");
    else
        ImGui::TextDisabled("%.2f m/sample   %.2f cm height step", grid.pitch, 100 * grid.quantum);
}

inline void SampleToggle(bool& enabled) {
    ImGui::Checkbox("Show affected samples", &enabled);
    ImGui::SetItemTooltip("Gold raises, cyan lowers. Dots show changes after height rounding "
                          "for one dab. Zoom in to separate samples.");
}

// Keep an overview legible. Never iterate a large terrain area for an
// overlay. Project returns no position behind the camera or outside clip.
template <class Project>
void DrawSamples(ImDrawList& dl,
                 const smvk::terrain::TerrainHField& field,
                 SculptDab dab,
                 glm::vec2 last,
                 Project project) {
    const auto& m = field.meta;
    const float pitch = m.hTileSize / m.hRes;
    if (dab.radius > 16.f * pitch)
        return;
    const auto center = project(dab.hit);
    if (!center)
        return;
    auto span = [&](glm::vec3 direction) {
        auto adjacent = project(dab.hit + pitch * direction);
        if (!adjacent)
            return 0.f;
        const float dx = center->x - adjacent->x, dy = center->y - adjacent->y;
        return dx * dx + dy * dy;
    };
    if (std::max(span({1, 0, 0}), span({0, 0, 1})) < 64.f)
        return;
    if (last.x < -1e8f)
        dab.flatten = dab.hit.y;
    else
        dab.tip = dab.tip.oriented(dab.hit.x - last.x, dab.hit.z - last.y);
    dab.visit(field, [&](const SculptDab::Change& sample) {
        const auto p = project(sample.position);
        if (!p)
            return;
        const int steps = int(sample.after) - int(sample.before);
        const auto color = steps > 0 ? IM_COL32(255, 195, 54, 234) : IM_COL32(52, 220, 255, 234);
        float size = 1.65f + std::min(1.35f, .12f * std::abs(steps));
        dl.AddCircleFilled(*p, size + 1.f, IM_COL32(0, 0, 0, 165), 8);
        dl.AddCircleFilled(*p, size, color, 8);
    });
}
} // namespace editor::brush

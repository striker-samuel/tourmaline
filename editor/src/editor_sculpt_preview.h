// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_sculpt.h"
#include <imgui.h>

namespace editor::brush {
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

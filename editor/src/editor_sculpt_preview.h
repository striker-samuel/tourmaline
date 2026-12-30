// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_sculpt.h"
#include "scene_terrain.h"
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

inline void SampleToggle(bool& enabled, bool& changes) {
    ImGui::Checkbox("Live height changes", &changes);
    ImGui::SetItemTooltip(
        "While sculpting, green shows raised ground and yellow shows lowered ground. "
        "Stems connect the old and new heights. Release or cancel to clear.");
    ImGui::Checkbox("Show affected samples", &enabled);
    ImGui::SetItemTooltip("Gold raises, cyan lowers. Dots show changes after height rounding "
                          "for one dab. Zoom in to separate samples.");
}

// Draw the actual R16 delta since press. The translucent footprint
// follows the current surface. Tethers connect it to the old surface when
// the two points separate on screen. The 2D projection ignores elevation.
template <class Project>
void DrawStrokeChanges(ImDrawList& dl,
                       const smvk::terrain::TerrainHField& field,
                       const SceneTerrain& terrain,
                       Project project) {
    if (terrain.before.empty())
        return;
    const auto& meta = field.meta;
    const float half = .5f * meta.hTileSize / meta.hRes;
    const auto clipMin = dl.GetClipRectMin();
    const auto clipMax = dl.GetClipRectMax();
    const auto white = ImGui::GetFontTexUvWhitePixel();
    size_t tethers = 0;
    terrain.visitStrokeChanges(field, [&](glm::vec3 now, float oldY, int steps) {
        const auto center = project(now);
        if (!center || center->x < clipMin.x - 64 || center->x > clipMax.x + 64 ||
            center->y < clipMin.y - 64 || center->y > clipMax.y + 64)
            return;
        const auto tint = steps > 0 ? IM_COL32(75, 235, 113, 0) : IM_COL32(255, 201, 49, 0);
        const int fade = 52 + std::min(66, std::abs(steps) * 5);
        const auto wash = tint | IM_COL32(0, 0, 0, fade);
        const auto ink = tint | IM_COL32(0, 0, 0, 211);
        const auto corner = [&](float dx, float dz) {
            const float x = now.x + dx, z = now.z + dz;
            return project(glm::vec3(x, smvk::terrain::SampleHeight(field, x, z), z));
        };
        auto a = corner(-half, -half), b = corner(half, -half);
        auto c = corner(half, half), d = corner(-half, half);
        if (a && b && c && d) {
            // No anti-aliased seams between adjacent cells.
            dl.PrimReserve(6, 4);
            dl.PrimQuadUV(*a, *b, *c, *d, white, white, white, white, wash);
        }
        const auto start = project(glm::vec3(now.x, oldY, now.z));
        if (start && tethers < 384) {
            const float dx = center->x - start->x, dy = center->y - start->y;
            if (dx * dx + dy * dy > 16.f) {
                dl.AddLine(*start, *center, ink, 1.5f);
                dl.AddCircle(*start, 2.4f, IM_COL32(248, 248, 248, 175), 6);
                ++tethers;
            }
        }
        dl.AddRectFilled(
            {center->x - 1.5f, center->y - 1.5f}, {center->x + 1.5f, center->y + 1.5f}, ink);
    });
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

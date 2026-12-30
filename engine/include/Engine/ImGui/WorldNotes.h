// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <glm/glm.hpp>
#include <imgui.h>
#include <algorithm>
#include <cmath>
#include <Engine/Asset/world_notes.h>
#include <optional>
#include <string>
#include <vector>

namespace tour::notes {
inline constexpr const char* labels[] = {"Lore", "Hint", "Danger", "Task"};
inline constexpr ImU32 colors[] = {IM_COL32(133, 201, 255, 255), IM_COL32(95, 235, 174, 255),
                                   IM_COL32(255, 116, 95, 255), IM_COL32(255, 202, 97, 255)};

// Both hosts supply post-Y-flip, zero-to-one depth matrices. Origin includes
// the ImGui platform window offset, including on detached editor stages.
struct View {
    glm::mat4 matrix;
    ImVec2 origin, size;

    std::optional<ImVec2> project(glm::vec3 point) const {
        const auto c = matrix * glm::vec4(point, 1.f);
        if (!(c.w > 0 && std::isfinite(c.w) && c.z >= 0 && c.z <= c.w &&
              std::abs(c.x) <= c.w && std::abs(c.y) <= c.w))
            return {};
        return ImVec2(origin.x + (.5f + .5f * c.x / c.w) * size.x,
                      origin.y + (.5f + .5f * c.y / c.w) * size.y);
    }
};

struct Reading {
    size_t index = limit;
    double start = 0;
};

inline void draw(ImDrawList& dl, const View& view, const List& notes, ImVec2 focus,
                 Reading& reading) {
    if (notes.empty() || view.size.x < 80 || view.size.y < 80)
        return;
    const float unit = ImGui::GetFontSize();
    const Note* active = nullptr;
    float best = 2.25f * unit * unit;
    for (const auto& n : notes) {
        const auto p = view.project(n.point);
        if (!p)
            continue;
        const auto ink = colors[n.kind];
        const float x = p->x, y = p->y - unit;
        const float dx = focus.x - x, dy = focus.y - y;
        const float distance = dx * dx + dy * dy;
        if (distance < best) {
            active = &n;
            best = distance;
        }
        dl.AddLine(*p, {x, y}, ink, 2);
        dl.AddCircleFilled(*p, 3, ink);
        dl.AddCircleFilled({x, y}, .69f * unit, IM_COL32(9, 10, 14, 245));
        dl.AddCircle({x, y}, .65f * unit, ink, 24, 2);
        const char* glyph = n.kind == 2 ? "!" : n.kind == 1 ? "?" : n.kind == 3 ? "+" : "i";
        dl.AddText({x - ImGui::CalcTextSize(glyph).x * .5f, y - unit * .5f}, ink, glyph);
    }
    const size_t index = active ? size_t(active - notes.data()) : limit;
    if (reading.index != index)
        reading = {index, ImGui::GetTime()};
    if (!active)
        return;
    const float width = std::min(view.size.x * .88f, 42 * unit);
    const float wrap = width - 2 * unit;
    if (wrap < 2 * unit)
        return;
    const char* text = active->text.c_str();
    const float height = ImGui::CalcTextSize(text, nullptr, false, wrap).y + 3 * unit;
    const float x = view.origin.x + (view.size.x - width) * .5f;
    const float bottom = view.origin.y + view.size.y - std::min(3.f * unit, view.size.y * .12f);
    // Leave the marker visible on smaller views. Overflow scrolls on a
    // loop with a pause at either end, without stealing the camera wheel.
    const float shown = std::min(height, view.size.y * .42f);
    if (shown < 3.5f * unit)
        return;
    const float y = bottom - shown;
    const float overflow = height - shown;
    const float speed = unit * 1.3f;
    const float elapsed = float(ImGui::GetTime() - reading.start);
    const float scroll = std::clamp(
        (std::fmod(elapsed, 4.f + overflow / speed) - 2.f) * speed, 0.f, overflow);
    const auto ink = colors[active->kind];
    dl.AddRectFilled({x, y}, {x + width, bottom}, IM_COL32(0, 0, 0, 244), 4);
    dl.AddRect({x, y}, {x + width, bottom}, IM_COL32(179, 147, 91, 255), 4);
    dl.AddRect({x + 4, y + 4}, {x + width - 4, bottom - 4}, IM_COL32(97, 80, 53, 255), 2);
    for (float edge : {x, x + width})
        dl.AddCircleFilled({edge, y}, 5, ink, 4);
    dl.PushClipRect({x + 5, y + 5}, {x + width - 5, bottom - 5}, true);
    dl.AddText({x + unit, y + .6f * unit}, ink, labels[active->kind]);
    dl.PushClipRect({x + 5, y + 2 * unit}, {x + width - 5, bottom - unit}, true);
    dl.AddText(nullptr, unit, {x + unit, y + 2 * unit - scroll}, IM_COL32(250, 239, 211, 255),
               text, nullptr, wrap);
    dl.PopClipRect();
    dl.PopClipRect();
}
} // namespace tour::notes

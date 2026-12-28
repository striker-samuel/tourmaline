// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <Engine/App/world_map_view.h>
#include <imgui.h>

namespace editor::ui {
// Tool glyphs use the same 22 px box as the editor SVGs. No platform font
// dependencies, including in an editor with no project open.
inline void DrawSideIcon(ImDrawList& dl, float x, float y, ImU32 color, bool right) {
    dl.AddRect({x - 10, y - 8}, {x + 10, y + 8}, color, 2, 0, 1.6f);
    const float d = right ? 1.f : -1.f;
    dl.AddLine({x + d * 6, y - 6}, {x + d * 6, y + 6}, color, 3);
}

inline void DrawMapIcon(ImDrawList& dl,
                        float x,
                        float y,
                        ImU32 color,
                        tour::worldmap::Command command) {
    using C = tour::worldmap::Command;
    auto line = [&](float ax, float ay, float bx, float by) {
        dl.AddLine({x + ax, y + ay}, {x + bx, y + by}, color, 1.7f);
    };
    switch (command) {
    case C::Fit:
        for (float dx : {-1.f, 1.f})
            for (float dy : {-1.f, 1.f}) {
                line(dx * 9, dy * 4, dx * 9, dy * 9);
                line(dx * 9, dy * 9, dx * 4, dy * 9);
            }
        break;
    case C::Local:
        dl.AddCircle({x - 2, y - 2}, 6.5f, color, 24, 1.7f);
        line(3, 3, 9, 9);
        line(-5, -2, 1, -2);
        line(-2, -5, -2, 1);
        break;
    case C::Follow:
        dl.AddCircle({x, y}, 8, color, 24, 1.7f);
        dl.AddCircleFilled({x, y}, 3, color);
        for (float d : {-1.f, 1.f}) {
            line(0, 6 * d, 0, 11 * d);
            line(6 * d, 0, 11 * d, 0);
        }
        break;
    case C::Layers:
        dl.AddQuad({x, y - 9}, {x + 10, y - 4}, {x, y + 1}, {x - 10, y - 4}, color, 1.6f);
        for (float offset : {0.f, 4.f}) {
            line(-10, offset, 0, 5 + offset);
            line(0, 5 + offset, 10, offset);
        }
        break;
    case C::Location:
        line(-10, 0, 9, -9);
        line(9, -9, 0, 10);
        line(0, 10, -2, 2);
        line(-2, 2, -10, 0);
        break;
    case C::Navigate:
        for (float d : {-1.f, 1.f}) {
            line(0, 0, d * 10, 0);
            line(0, 0, 0, d * 10);
            for (float w : {-3.f, 3.f}) {
                line(d * 7, w, d * 10, 0);
                line(w, d * 7, 0, d * 10);
            }
        }
        break;
    case C::Pin:
        dl.AddCircle({x, y - 3}, 6, color, 24, 1.6f);
        dl.AddCircleFilled({x, y - 3}, 2, color);
        line(-5, 0, 0, 10);
        line(5, 0, 0, 10);
        break;
    case C::Ruler:
        dl.AddQuad({x - 10, y + 5}, {x + 5, y - 10}, {x + 10, y - 5}, {x - 5, y + 10}, color, 1.6f);
        for (float f : {-6.f, -2.f, 2.f})
            line(f, -5 - f, f + 2, -3 - f);
        break;
    case C::Clear:
        dl.AddCircle({x, y}, 9, color, 24, 1.6f);
        line(-4, -4, 4, 4);
        line(-4, 4, 4, -4);
        break;
    default:
        break; // Paint uses the brush SVG.
    }
}
} // namespace editor::ui

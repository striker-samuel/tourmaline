// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_brush_outline.h"
#include <Engine/ImGui/pen_sample.h>
#include <Engine/ImGui/world_map_canvas.h>
#include <imgui_internal.h>

namespace editor {

inline void MapTipOutline(const tour::worldmap::Canvas& canvas,
                          glm::vec2 center,
                          const tour::brush::Tip& tip,
                          float radius,
                          bool rake,
                          ImU32 color) {
    if (radius * canvas.state.view.scale < 6.f)
        return;
    brush::AlphaOutline(tip, rake, [&](glm::vec2 a, glm::vec2 b) {
        const auto start = canvas.project(center + a * radius);
        const auto end = canvas.project(center + b * radius);
        canvas.dl->AddLine(start, end, tour::worldmap::ink, 3.f);
        canvas.dl->AddLine(start, end, color, 1.5f);
    });
}

// A drag may end outside the canvas after crossing valid terrain in the
// same frame. Only recover that motion while the canvas owns the button.
inline bool MapDragCaptured(const tour::worldmap::Canvas& canvas, bool released) {
    return canvas.state.tool == tour::worldmap::Tool::Sculpt &&
           (released || (ImGui::IsItemActive() && ImGui::IsMouseDown(0) && !ImGui::IsMouseDown(1) &&
                         !ImGui::IsMouseDown(2)));
}

struct MapSample : tour::ui::PenSample {
    bool shift{}, ctrl{}, alt{};
};

// ImGui exposes the last position in IO. For a drag already owned by
// this canvas, replay the intervening mouse positions consumed this
// frame, in screen coordinates (also correct for detached map windows).
// Replay only the current pointer source and never replay hover before a press.
template <class Stamp, class Gap>
void MapStroke(const tour::worldmap::Canvas& canvas,
               tour::worldmap::Bounds bounds,
               bool continuing,
               tour::ui::PenSample fallback,
               Stamp stamp,
               Gap gap) {
    const auto source = ImGui::GetIO().MouseSource;
    const bool pen = source == ImGuiMouseSource_Pen;
    const bool replay = continuing && !ImGui::IsMouseClicked(0);
    const auto input = [&](const ImGuiInputEvent* event) {
        return pen && event ? tour::ui::PenAtEvent(event->EventId).value_or(fallback) : fallback;
    };
    auto& io = ImGui::GetIO();
    MapSample last{fallback, io.KeyShift, io.KeyCtrl, io.KeyAlt};
    const ImGuiInputEvent* previous = nullptr;
    if (pen || source == ImGuiMouseSource_Mouse) {
        // Start from the prior frame. The final IO modifiers can include
        // key transitions that arrived after a motion or a release.
        bool alt = ImGui::GetKeyData(ImGuiMod_Alt)->DownDurationPrev >= 0.f;
        bool ctrl = ImGui::GetKeyData(ImGuiMod_Ctrl)->DownDurationPrev >= 0.f;
        bool shift = ImGui::GetKeyData(ImGuiMod_Shift)->DownDurationPrev >= 0.f;
        const auto& events = ImGui::GetCurrentContext()->InputEventsTrail;
        const auto boundary = [](const ImGuiInputEvent& e) {
            return e.Type == ImGuiInputEventType_MouseButton && e.MouseButton.Button == 0;
        };
        const auto motion = [source](const ImGuiInputEvent& e) {
            return e.Type == ImGuiInputEventType_MousePos && e.MousePos.MouseSource == source;
        };
        // Count only this pointer's intermediate positions. Viewport
        // notifications or keys must never change the shape of the stroke.
        // On ordinary frames the whole trail fits without a counting pass.
        constexpr int budget = 64;
        int period = budget;
        if (replay && events.Size > budget + 1) {
            int moves = 0;
            for (const auto& event : events) {
                if (boundary(event))
                    break;
                if (motion(event))
                    ++moves;
            }
            if (moves > budget + 1)
                period = moves - 1; // The cursor supplies the final position.
        }
        // Spread the available samples over long trails. A single extra
        // point should cost one sample instead of halving the resolution.
        int phase = budget / 2;
        for (const auto& event : events) {
            if (event.Type == ImGuiInputEventType_Key) {
                if (event.Key.Key == ImGuiMod_Alt)
                    alt = event.Key.Down;
                if (event.Key.Key == ImGuiMod_Ctrl)
                    ctrl = event.Key.Down;
                if (event.Key.Key == ImGuiMod_Shift)
                    shift = event.Key.Down;
            }
            if (boundary(event)) {
                if (event.MouseButton.MouseSource == source)
                    last = {input(&event), shift, ctrl, alt};
                break;
            }
            if (!motion(event))
                continue;
            // Keep the last event for the normal cursor path below.
            const auto* sample = previous;
            const auto prior = last;
            previous = &event;
            last = {input(&event), shift, ctrl, alt};
            if (!replay || !sample)
                continue;
            const glm::vec2 at{sample->MousePos.PosX, sample->MousePos.PosY};
            const auto p = canvas.world(at);
            if (at.x < canvas.pos.x || at.y < canvas.pos.y ||
                at.x >= canvas.pos.x + canvas.size.x || at.y >= canvas.pos.y + canvas.size.y ||
                !bounds.contains(p)) {
                gap();
                continue;
            }
            phase -= budget;
            if (phase <= 0) {
                phase += period;
                stamp(p, prior);
            }
        }
    }
    if (canvas.hovered && bounds.contains(canvas.cursor))
        stamp(canvas.cursor, last);
    else
        gap();
}
} // namespace editor

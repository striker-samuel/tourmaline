// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/ImGui/pen_sample.h>
#include <Engine/ImGui/world_map_canvas.h>
#include <imgui_internal.h>

namespace editor {
// A drag may end outside the canvas after crossing valid terrain in the
// same frame. Only recover that motion while the canvas owns the button.
inline bool MapDragCaptured(const tour::worldmap::Canvas& canvas, bool released) {
    return canvas.state.tool == tour::worldmap::Tool::Sculpt &&
           (released || (ImGui::IsItemActive() && ImGui::IsMouseDown(0) && !ImGui::IsMouseDown(1) &&
                         !ImGui::IsMouseDown(2)));
}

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
    const ImGuiInputEvent* previous = nullptr;
    if (pen || (replay && source == ImGuiMouseSource_Mouse)) {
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
            if (boundary(event)) {
                if (event.MouseButton.MouseSource == source)
                    previous = &event;
                break;
            }
            if (!motion(event))
                continue;
            // Keep the last event for the normal cursor path below.
            const auto* sample = previous;
            previous = &event;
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
                stamp(p, input(sample));
            }
        }
    }
    if (canvas.hovered && bounds.contains(canvas.cursor))
        stamp(canvas.cursor, input(previous));
    else
        gap();
}
} // namespace editor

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
        // Bound extra dabs on high-polling devices. Inspect all positions
        // for exits even when thinning a very long trail.
        constexpr int budget = 64;
        const int stride = 1 + (events.Size - 1) / budget;
        int skip = 0;
        for (const auto& event : events) {
            if (event.Type == ImGuiInputEventType_MouseButton && event.MouseButton.Button == 0) {
                if (event.MouseButton.MouseSource == source)
                    previous = &event;
                break;
            }
            if (event.Type != ImGuiInputEventType_MousePos || event.MousePos.MouseSource != source)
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
            } else if (skip > 0) {
                --skip;
            } else {
                stamp(p, input(sample));
                skip = stride - 1;
            }
        }
    }
    if (canvas.hovered && bounds.contains(canvas.cursor))
        stamp(canvas.cursor, input(previous));
    else
        gap();
}
} // namespace editor

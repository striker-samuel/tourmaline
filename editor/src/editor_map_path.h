// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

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
// Do not replay hover before a press or reinterpret a pen as a mouse.
template <class Stamp, class Gap>
void MapStroke(const tour::worldmap::Canvas& canvas,
               tour::worldmap::Bounds bounds,
               bool continuing,
               Stamp stamp,
               Gap gap) {
    if (continuing && ImGui::GetIO().MouseSource == ImGuiMouseSource_Mouse &&
        !ImGui::IsMouseClicked(0)) {
        const auto& events = ImGui::GetCurrentContext()->InputEventsTrail;
        // Bound extra dabs on high-polling devices. Inspect all positions
        // for exits even when thinning a very long trail.
        constexpr int budget = 64;
        const int stride = 1 + (events.Size - 1) / budget;
        int skip = 0;
        const ImGuiInputEventMousePos* previous = nullptr;
        for (const auto& event : events) {
            if (event.Type == ImGuiInputEventType_MouseButton && event.MouseButton.Button == 0)
                break;
            if (event.Type != ImGuiInputEventType_MousePos ||
                event.MousePos.MouseSource != ImGuiMouseSource_Mouse)
                continue;
            // Keep the last event for the normal cursor path below.
            const auto* sample = previous;
            previous = &event.MousePos;
            if (!sample)
                continue;
            const glm::vec2 at{sample->PosX, sample->PosY};
            const auto p = canvas.world(at);
            if (at.x < canvas.pos.x || at.y < canvas.pos.y ||
                at.x >= canvas.pos.x + canvas.size.x || at.y >= canvas.pos.y + canvas.size.y ||
                !bounds.contains(p)) {
                gap();
            } else if (skip > 0) {
                --skip;
            } else {
                stamp(p);
                skip = stride - 1;
            }
        }
    }
    if (canvas.hovered && bounds.contains(canvas.cursor))
        stamp(canvas.cursor);
    else
        gap();
}
} // namespace editor

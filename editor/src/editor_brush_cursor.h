// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_mouse.h>
#include <imgui.h>

namespace editor {
// Keep the next dab under the original tip even after a B drag. Absolute
// pen input and pointer capture outside the editor must never be warped.
inline void RestoreBrushCursor(float x, float y) {
    auto* window = SDL_GetMouseFocus();
    if (window && window == SDL_GetKeyboardFocus() &&
        ImGui::GetIO().MouseSource == ImGuiMouseSource_Mouse &&
        !SDL_GetWindowRelativeMouseMode(window))
        SDL_WarpMouseInWindow(window, x, y);
}
// Map canvases report desktop coordinates in multi-viewport mode. The
// native 3D input path already reports client pixels.
inline void RestoreMapBrushCursor(float x, float y) {
    const auto offset = ImGui::GetWindowViewport()->Pos;
    RestoreBrushCursor(x - offset.x, y - offset.y);
}
} // namespace editor

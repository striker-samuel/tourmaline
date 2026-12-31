// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <imgui.h>
#include <unordered_map>

namespace editor::ui {

// Panel identities are the same ones saved by ImGui. Remember the leaf
// before undocking so returning one tab does not reset other splitters.
class PanelWindows {
    struct Placement {
        ImGuiID previousDock{};
        bool separate{}, apply{};
    };
    std::unordered_map<ImGuiID, Placement> placements;
    ImGuiID space{};

  public:
    static bool available();
    void workspace(ImGuiID dock);
    void reset();
    bool separate(const char* title) const;
    bool pending(const char* title) const;
    bool explicitlyPlaced(const char* title) const;
    void request(const char* title, bool separateWindow);
    void prepare(const char* title, bool dockable = true);
};
} // namespace editor::ui

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <imgui.h>
#include <string>
#include <string_view>

namespace editor::ui {
// Assigned with the same framebuffer colour conversion as the ImGui theme.
struct ChangeColors {
    ImVec4 pending{1, .68f, .33f, 1}, inherited{.75f, .66f, 1, 1}, conflict{1, .53f, .50f, 1};
};
inline ChangeColors changeColors;
struct FeedbackColors {
    ImVec4 warning{1, .84f, .4f, 1}, success{.57f, .9f, .71f, 1};
};
inline FeedbackColors feedbackColors;

// Stable IDs keep tabs, keyboard focus and popups when a draft becomes dirty.
// The same asterisk remains visible without relying on colour alone.
struct PendingChange {
    explicit PendingChange(bool pending) : active(pending) {
        if (active)
            ImGui::PushStyleColor(ImGuiCol_Text, changeColors.pending);
    }
    PendingChange(const PendingChange&) = delete;
    ~PendingChange() {
        if (active)
            ImGui::PopStyleColor();
    }
    std::string label(std::string_view text) const {
        return std::string(text) + (active ? " *" : "");
    }
    bool active;
};
// Decorate the last submitted item without moving it or intercepting input.
inline void PendingBar(bool pending) {
    if (!pending || !ImGui::IsItemVisible())
        return;
    const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImGui::GetWindowDrawList()->AddRectFilled(
        a, {a.x + ImGui::GetFontSize() * .18f, b.y}, ImGui::GetColorU32(changeColors.pending));
}
inline bool SaveChanges(bool dirty,
                        const char* text = "Save changes to asset",
                        bool enableClean = false) {
    PendingChange highlight(dirty);
    ImGui::BeginDisabled(!dirty && !enableClean);
    const bool clicked = ImGui::Button((highlight.label(text) + "###saveChanges").c_str());
    ImGui::EndDisabled();
    return clicked;
}
} // namespace editor::ui

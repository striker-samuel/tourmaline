// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"

namespace editor {
void EditorApp::DrawWorldChannels() {
    if (!m_world || !m_landscape.loaded()) {
        ImGui::TextWrapped(
            "Open a scene with terrain, or double-click a .terrain asset in Assets to attach it.");
        if (!m_landscape.guid.empty())
            ImGui::TextWrapped("Unresolved terrain %s", m_landscape.guid.c_str());
        return;
    }
    ImGui::TextUnformatted(m_landscape.name.c_str());
    ImGui::SameLine();
    if (!m_ecotopes.bindScene(m_landscape.directory)) {
        ImGui::TextWrapped("%s", m_ecotopes.message.c_str());
        return;
    }
    auto& d = *m_ecotopes.bound(m_landscape.directory);
    ImGui::TextDisabled("%.2f m/px   %zu modified tiles", d.pitch(), d.dirtyCount());
    const bool painting = m_tool == Tool::Channels;
    if (ImGui::Button(painting ? "Done" : "Paint in viewport"))
        ActivateTool(painting ? Tool::Select : Tool::Channels);
    ImGui::SameLine();
    ImGui::BeginDisabled(d.drawing() || !d.canUndo());
    if (ImGui::Button("Undo"))
        d.undo();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(d.drawing() || !d.canRedo());
    if (ImGui::Button("Redo"))
        d.redo();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(d.drawing() || !m_ecotopes.dirty());
    if (ImGui::Button("Save source"))
        m_ecotopes.save();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Ctrl+S saves the terrain source for every scene using this asset.");
    if (!m_ecotopes.message.empty())
        ImGui::TextWrapped("%s", m_ecotopes.message.c_str());
    m_ecotopes.channelControls(m_landscape.samplePoint);
    ImGui::TextDisabled("Ctrl+S saves the shared terrain source.");
}
} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"

namespace editor {
void EditorApp::DrawWorldChannels() {
    const bool map = MapChannels();
    if (!map && (!m_world || !m_landscape.loaded())) {
        ImGui::TextWrapped("Open a terrain scene or attach a terrain asset in Assets.");
        return;
    }
    if (!map && !m_ecotopes.bindScene(m_landscape.directory)) {
        ImGui::TextWrapped("%s", m_ecotopes.message.c_str());
        return;
    }
    auto* source = m_ecotopes.document();
    if (!source) {
        ImGui::TextWrapped("Choose a terrain source in the map.");
        return;
    }
    const bool scene = m_world && m_landscape.loaded() && m_ecotopes.bound(m_landscape.directory);
    ImGui::TextWrapped("%s",
                       scene ? m_landscape.name.c_str() : source->root.filename().string().c_str());
    ImGui::TextDisabled("%.2f m/px   %zu modified tiles", source->pitch(), source->dirtyCount());
    if (!m_ecotopes.message.empty())
        ImGui::TextWrapped("%s", m_ecotopes.message.c_str());
    m_ecotopes.channelControls(m_landscape.samplePoint, map);
    ImGui::SeparatorText("Source");
    auto& copy = m_terrainCopy;
    if (m_ecotopes.resolutions(scene, copy.worker.valid()) && scene)
        StartTerrainCopy();
    if (scene && copy.project == m_projectGeneration && copy.source == m_landscape.guid) {
        if (copy.worker.valid())
            ImGui::TextDisabled("Resampling and verifying terrain...");
        else if (!copy.error.empty())
            ImGui::TextWrapped("%s", copy.error.c_str());
        else if (!copy.scene.empty()) {
            ImGui::TextWrapped("Saved %s", copy.scene.filename().string().c_str());
            ImGui::BeginDisabled(m_tourDirty || m_ecotopes.dirty());
            if (ImGui::Button("Open scene copy"))
                OpenAnySceneFile(copy.scene.generic_string());
            ImGui::EndDisabled();
            if (m_tourDirty || m_ecotopes.dirty())
                ImGui::TextWrapped("Save current edits before switching scenes.");
        }
    }
    m_ecotopes.sourceControls();
}
} // namespace editor

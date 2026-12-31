// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"

namespace editor {
#ifdef _WIN32
bool OpenPhotoshopHeight(const std::filesystem::path& path, std::string& err);
#endif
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
    if (scene && ImGui::Button("Resize World..."))
        m_ecotopes.requestResize = true;
    if (scene) {
        m_ecotopes.canopy.draw(m_world->terrainSource,
                               source->previewRevision(),
                               map ? m_ecotopes.lastMapPoint() : m_landscape.samplePoint,
                               "At cursor",
                               [this] { PublishLandscapeMasks(); });
    }
    m_ecotopes.resolutions();
    m_ecotopes.sourceControls();
    if (scene)
        DrawTerrainCopyStatus();
}

void EditorApp::DrawTerrainExchange() {
    if (!m_landscape.loaded())
        return;
    if (!m_ecotopes.bindScene(m_landscape.directory)) {
        ImGui::TextWrapped("%s", m_ecotopes.message.c_str());
        return;
    }
    const auto& doc = *m_ecotopes.bound(m_landscape.directory);
    auto& ex = m_terrainExchange;
    const bool busy = ex.worker.valid() || m_terrainCopy.worker.valid();
    const bool grid = doc.resizing();
    const bool dirty = m_ecotopes.dirty() || doc.drawing() || !m_landscape.before.empty();
    ImGui::SeparatorText("Export");
    ImGui::TextWrapped("Edit a separate height map, review changes and create a scene copy.");
    if (!m_landscape.edited.empty())
        ImGui::TextWrapped("The copy keeps %zu sculpt overrides above the new heights.",
                           m_landscape.edited.size());
    if (dirty)
        ImGui::TextWrapped("Save channel changes and finish the active stroke first.");
    if (grid)
        ImGui::TextWrapped("Reset the source grid or open a resized copy first.");
    ImGui::BeginDisabled(busy || dirty || grid);
    ImGui::Checkbox("Float TIFF in metres", &m_exchangeMetres);
    ImGui::Checkbox("Include four masks", &m_exchangeMasks);
    ImGui::Checkbox("Flip Z", &m_exchangeFlip);
    if (ImGui::Button(m_exchangeMetres ? "Export TIFF" : "Export PNG"))
        StartExchange(true, m_exchangeMetres, m_exchangeMasks, m_exchangeFlip);
    if (ImGui::GetContentRegionAvail().x > 260)
        ImGui::SameLine();
    if (ImGui::Button("Choose folder...")) {
        std::string picked;
        if (NativePickFolder(picked) && !picked.empty()) {
            ex = {};
            ex.project = m_projectGeneration;
            ex.source = m_landscape.guid;
            ex.request.folder = std::filesystem::u8path(picked);
            if (m_terrainCopy.exchange)
                m_terrainCopy = {};
        }
    }
    ImGui::EndDisabled();
    if (!ex.current(m_projectGeneration, m_landscape.guid)) {
        if (busy)
            ImGui::TextWrapped("Another terrain job is running.");
        return;
    }
    if (!ex.request.folder.empty()) {
        const auto text = ex.request.folder.generic_u8string();
        const auto* path = reinterpret_cast<const char*>(text.c_str());
        ImGui::TextWrapped("%s", path);
        if (ImGui::SmallButton("Copy path"))
            ImGui::SetClipboardText(path);
        if (ex.report.heightWidth) {
            ImGui::TextWrapped("Height %u x %u", ex.report.heightWidth, ex.report.heightWidth);
            if (ex.report.maskWidth)
                ImGui::TextWrapped("Masks %u x %u", ex.report.maskWidth, ex.report.maskWidth);
        }
    }
    if (ex.worker.valid()) {
        ImGui::TextWrapped("%s",
                           ex.exporting ? "Exporting source tiles..." : "Checking edited maps...");
        return;
    }
#ifdef _WIN32
    if (!ex.folderId.empty() && ex.error.empty()) {
        if (ImGui::Button("Open in Photoshop CS6")) {
            std::string reason;
            if (!OpenPhotoshopHeight(ex.request.folder /
                                         (ex.request.metres ? "height.tif" : "height.png"),
                                     reason)) {
                Log(reason);
            } else {
                ex.request.photoshop = !ex.request.metres;
                ex.report.review.clear();
            }
        }
        ImGui::TextWrapped("Save to the exported file at its original dimensions and bit depth.");
    }
#endif
    if (!ex.error.empty())
        ImGui::TextWrapped("%s", ex.error.c_str());
    if (ex.request.folder.empty())
        return;
    ImGui::BeginDisabled(busy || dirty || grid);
    ImGui::SeparatorText("Import");
    if (!ex.request.metres &&
        ImGui::Checkbox("Correct Photoshop CS6 rounding", &ex.request.photoshop))
        ex.report.review.clear();
    if (ImGui::Button("Review changes"))
        StartExchange(false, false, false, false);
    if (!ex.report.review.empty()) {
        ImGui::TextWrapped("%zu modified tile%s", ex.report.tiles, ex.report.tiles == 1 ? "" : "s");
        constexpr const char* names[] = {
            "Height", "Blend", "Attribute G", "Attribute B", "Coverage"};
        for (size_t i = 0; i < ex.report.samples.size(); ++i)
            if (ex.report.samples[i])
                ImGui::TextWrapped("%s   %llu sample%s",
                                   names[i],
                                   static_cast<unsigned long long>(ex.report.samples[i]),
                                   ex.report.samples[i] == 1 ? "" : "s");
        if (ex.report.tiles && ImGui::Button("Create scene copy"))
            StartTerrainCopy(true);
    }
    ImGui::EndDisabled();
}

void EditorApp::DrawTerrainCopyStatus() {
    auto& copy = m_terrainCopy;
    if (copy.project == m_projectGeneration && copy.source == m_landscape.guid) {
        if (copy.worker.valid())
            ImGui::TextWrapped("%s",
                               copy.exchange ? "Verifying and applying edited tiles..."
                                             : "Resampling and verifying terrain...");
        else if (!copy.error.empty())
            ImGui::TextWrapped("%s", copy.error.c_str());
        else if (!copy.scene.empty()) {
            ImGui::TextWrapped("Saved %s", copy.scene.filename().string().c_str());
            ImGui::BeginDisabled(TourDirty() || m_ecotopes.dirty() ||
                                 m_terrainExchange.worker.valid());
            if (ImGui::Button("Open scene copy"))
                OpenAnySceneFile(copy.scene.generic_string());
            ImGui::EndDisabled();
            if (TourDirty() || m_ecotopes.dirty())
                ImGui::TextWrapped("Save current edits before switching scenes.");
        }
    }
}
} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_change_ui.h"

namespace editor {

void EditorApp::SetRayInspection(const RayInspection* next) {
    if (next && !next->valid())
        return;
    if (next) {
#if defined(DS_DEBUG_VIZ)
        SetLightingMode(lighting::Mode::Off);
#endif
        ActiveViewMode() = ViewMode::Lit;
        m_litView = 0;
    }
    m_hullIssue = nullptr;
    m_rayPanel = next != nullptr;
    m_raySettings = next ? *next : RayInspection{};
}

tcp::RayInspectionInfo EditorApp::RayInspectionStatus() const {
    tcp::RayInspectionInfo result{m_raySettings, m_rayPanel};
    result.unsaved = !m_pendingHullFile.empty();
    if (!m_rayPanel || !m_wysiwyg || m_previewUnlit)
        return result;
    const auto state = m_wysiwyg->RayInspectionStatus();
    result.active = state.view == m_raySettings.view - 1 && state.active;
    result.failed = state.failed;
    result.fallback = state.fallback;
    result.generation = state.generation;
    result.groundGeneration = state.groundGeneration;
    result.groundTriangles = state.groundTriangles;
    result.groundStale = state.groundStale;
    result.groundFailed = state.groundFailed;
    result.pending = m_raySettings.cell &&
                     (!state.loaded || state.plan.lod + 1 != m_raySettings.cell ||
                      state.plan.openings != m_raySettings.openings ||
                      state.plan.radius != m_raySettings.radius || m_placement.rayInputsChanged());
    if (state.loaded) {
        result.cell = state.plan.lod + 1;
        result.openings = state.plan.openings;
        result.radius = state.plan.radius;
        result.x = state.plan.x;
        result.z = state.plan.z;
        const auto& s = state.stats;
        result.stamps = s.stamps;
        result.tiles = s.tiles;
        result.split = s.splitTiles;
        result.lower = s.lower;
        result.upper = s.upper;
        result.holes = s.holes;
        result.triangles = s.triangles;
    }
    return result;
}

void EditorApp::DrawRayInspection() {
    ImGui::SetNextWindowPos({60, 110}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints({348, 0},
                                        {480, ImGui::GetMainViewport()->WorkSize.y * .84f});
    m_panelWindows.prepare("Ray scene", false);
    if (ImGui::Begin("Ray scene", &m_rayPanel, ImGuiWindowFlags_AlwaysAutoResize)) {
        const bool available = m_context && m_context->SupportsRayQueries();
        if (!available)
            ImGui::TextWrapped("This device does not support ray queries.");
        ImGui::BeginDisabled(!available);
        auto opt = m_raySettings;
        constexpr const char* names[] = {"Lit",
                                         "Hull layers and edges",
                                         "Base color",
                                         "Probe lighting",
                                         "Diffuse reflectance",
                                         "Metallic",
                                         "Roughness factor",
                                         "Emissive radiance"};
        constexpr const char* cells[] = {"Off", "Auto", "2 m", "4 m", "8 m"};
        static_assert(std::size(names) == RayInspection::views.size());
        static_assert(std::size(cells) == RayInspection::cells.size());
        ImGui::PushItemWidth(-112.f);
        ImGui::Combo("Hit view", &opt.view, names, IM_ARRAYSIZE(names));
        ImGui::Combo("Hull cells", &opt.cell, cells, IM_ARRAYSIZE(cells));
        if (opt.cell) {
            ImGui::SliderInt(
                "Openings", &opt.openings, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderInt("Tile radius", &opt.radius, 0, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
        }
        ImGui::PopItemWidth();
        if (opt != m_raySettings)
            SetRayInspection(&opt);
        const auto info = RayInspectionStatus();
        if (ActiveViewMode() != ViewMode::Lit) {
            if (ImGui::Button("Return to live view"))
                SetRayInspection(&opt);
        } else if (available && !info.active) {
            ImGui::TextWrapped(
                opt.view
                    ? "Waiting for a live ray scene. Check the contact pass and visible geometry."
                    : "Lit uses the scene's existing ray shadows and GI settings.");
        } else if (info.fallback) {
            ImGui::TextWrapped("Hit buffers unavailable. Showing hull layers.");
        }
        using Op = tcp::Action::RayOp;
        if (opt.cell) {
            const int side = 32 * (2 * opt.radius + 1);
            ImGui::Text("Bake %d m square at the viewport pivot", side);
            ImGui::BeginDisabled(!m_wysiwyg || m_wysiwyg->BakeBusy() || m_bakeRunning ||
                                 m_cookRunning || m_gameSession.Active() || m_previewUnlit);
            const auto [graphId, nodeId] = m_placement.firstRayOutput();
            if (ImGui::Button(graphId ? "Edit RT graph" : "New canopy graph"))
                m_hullIssue = HullAction(Op::Graph);
            if (graphId) {
                ImGui::SameLine();
                ImGui::TextDisabled(
                    "Graph %llu / #%u", static_cast<unsigned long long>(graphId), nodeId);
            }
            ImGui::BeginDisabled(!graphId);
            if (ImGui::Button("Rebuild hulls"))
                m_hullIssue = HullAction(Op::Rebuild);
            ImGui::SetItemTooltip("Bake all active RT world outputs in this scene.");
            ImGui::EndDisabled();
            ui::PendingBar(info.pending);
            ImGui::SameLine();
            if (ui::SaveChanges(info.unsaved, "Save bake"))
                m_hullIssue = HullAction(Op::Save);
            ImGui::SameLine();
            ImGui::BeginDisabled(info.unsaved);
            if (ImGui::Button("Load bake"))
                m_hullIssue = HullAction(Op::Load);
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            if (info.pending)
                ImGui::TextColored(ui::changeColors.pending,
                                   "%s",
                                   !info.generation ? "Rebuild or load an existing bake."
                                   : graphId && !m_placement.rayInputsKnown()
                                       ? "Loaded bake. Rebuild to verify graph settings."
                                       : "Inputs changed. Showing previous bake.");
        }
        if (m_world && m_world->terrainSource.hasTerrain) {
            ImGui::SeparatorText("Terrain");
            ImGui::BeginDisabled(!m_wysiwyg || m_wysiwyg->BakeBusy() || m_bakeRunning ||
                                 m_cookRunning || m_gameSession.Active() || m_previewUnlit);
            if (ImGui::Button("Rebuild ground"))
                m_hullIssue = HullAction(Op::RebuildGround);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Preview the whole heightfield. Export bakes the saved terrain.");
            if (info.groundFailed)
                ImGui::TextColored(ui::changeColors.conflict, "Upload failed.");
            else if (info.groundStale)
                ImGui::TextColored(ui::changeColors.pending,
                                   "Terrain changed. Rebuild to preview.");
            else if (info.groundGeneration)
                ImGui::Text("%u ground triangles", info.groundTriangles);
            else
                ImGui::TextDisabled("No ground preview");
        }
        if (m_hullIssue) {
            std::string_view code(m_hullIssue);
            const char* message =
                code == "invalid_ground_tiles" ? "Check the terrain height and mask tiles."
                : code == "ground_upload_failed"
                    ? "Ground upload failed. Check the geometry budget."
                : code == "missing_crown_library" ? "Export the graph's sample bundle under bakes/."
                : code == "invalid_crown_library" ? "Crown library is damaged. Export it again."
                : code == "invalid_rt_graph" ? "Fix the placement graph. See Console for details."
                : code == "no_active_rt_outputs" ? "Connect and enable an RT world output."
                : code == "invalid_rt_canopy" ? "Check canopy species, prototype rows and samples."
                : code == "invalid_rt_cloud"  ? "Check imported instance clouds and sample keys."
                : code == "invalid_rt_prototype"       ? "Check the layer's prototype mesh URIs."
                : code == "rt_layer_evaluation_failed" ? "Layer failed. See Console for details."
                : code == "check_hull_extent_or_budget"
                    ? "Check the 32 m placement reach or reduce density and bake area."
                : code == "no_placements_in_area" ? "No retained placements near the pivot."
                : code == "reduce_hull_area"      ? "Reduce the bake radius or use coarser cells."
                                                  : m_hullIssue;
            ImGui::PushStyleColor(ImGuiCol_Text, ui::changeColors.conflict);
            ImGui::TextWrapped("%s", message);
            ImGui::PopStyleColor();
        }
        if (opt.view == 1 || info.fallback) {
            ImGui::TextColored({.77f, .84f, .94f, 1}, "Scene");
            ImGui::SameLine();
            ImGui::TextColored({1.f, .63f, .28f, 1}, "Lower");
            ImGui::SameLine();
            ImGui::TextColored({.43f, .94f, .57f, 1}, "Upper");
        }
        if (opt.cell && info.generation) {
            ImGui::SeparatorText("Published hulls");
            ImGui::Text(
                "%s   %d%% open   Tile %d, %d", cells[info.cell], info.openings, info.x, info.z);
            ImGui::Text("%u stamps   %u tiles   %u split", info.stamps, info.tiles, info.split);
            ImGui::Text("%u lower   %u upper   %u holes", info.lower, info.upper, info.holes);
            ImGui::Text("%u triangles", info.triangles);
        }
        ImGui::EndDisabled();
        if (ImGui::Button("Close and restore Lit"))
            m_rayPanel = false;
    }
    ImGui::End();
    if (!m_rayPanel)
        SetRayInspection(nullptr);
}
} // namespace editor

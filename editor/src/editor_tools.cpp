// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"

namespace editor {
void EditorApp::CancelGesture() {
    if (m_tool == Tool::Channels && m_brushPressed)
        m_ecotopes.finishViewport(true);
    if (m_world) {
        if (m_gizmoDragging) {
            WriteLocalTRS(m_selected, m_dragBaseT, m_dragBaseR, m_dragBaseS);
            for (const auto& snap : m_dragMulti)
                WriteLocalTRS(snap.node, snap.t, snap.r, snap.s);
        }
        if (m_transposeDrag == 2 && m_transposeOwner == m_selected)
            WriteLocalTRS(m_selected, m_transposeBaseT, m_transposeBaseR, m_transposeBaseS);
        for (auto [index, old] : m_landscape.before)
            SceneTerrain::set(m_world->terrainSource.hfield, index, old);
        m_landscape.before.clear();
    }
    if (m_transposeDrag) {
        m_transposeA = m_transposeStartA;
        m_transposeB = m_transposeStartB;
    }
    if (m_scatterStrokeDirty && m_placement.undo())
        MarkPlacementDirty();
    m_scatterStrokeDirty = false;
    m_gizmoDragging = m_vpBoxDragging = m_volumeBrushDragging = m_brushPressed = false;
    m_volumeBrushStage = m_transposeDrag = 0;
    m_gizmoAxis = m_transposeHandle = m_dragVp = -1;
    m_dragMulti.clear();
}

void EditorApp::ActivateTool(Tool tool) {
    if (m_tool != tool)
        CancelGesture();
    m_tool = tool;
    m_selMode = SelMode::Mesh;
    if (BrushActive() || tool == Tool::Transpose) {
        m_showToolSettingsPanel = true;
        m_requestedPanel = "Tool Settings";
    }
    if (BrushActive())
        m_lastBrush = tool;
    if (tool == Tool::Channels) {
        m_showWorldChannels = true;
        m_requestedPanel = "World Channels";
    }
    if (tool == Tool::Scatter) {
        if (!m_placement.current()) {
            m_placement.pushUndo();
            m_placement.addGraph("");
            if (m_landscape.loaded() || TerrainGroupOf(m_selected) != UINT32_MAX) {
                auto& graph = *m_placement.current();
                auto id = graph.addNode(placement::NodeKind::Terrain, 20, 120);
                auto& node = graph.nodes.at(id);
                node.i.resize(2);
                node.i[1] = TerrainGroupOf(m_selected) == UINT32_MAX
                                ? placement::kSceneTerrain
                                : int(TerrainGroupOf(m_selected));
                for (auto& [key, link] : graph.links)
                    if (link.toPin == "domain")
                        link.from = id;
                std::erase_if(graph.nodes, [](const auto& row) {
                    return row.second.kind == placement::NodeKind::Grid;
                });
            }
            MarkPlacementDirty();
        }
        EnsureScatterMaskGraph();
        m_placement.showOverlay = true;
        m_placement.showRejected = false;
        RefreshPlacementPreview();
    }
}

void EditorApp::ChooseTransform(GizmoMode mode) {
    if (m_gizmoDragging || m_transposeDrag)
        return;
    if (m_tool != Tool::Transpose)
        ActivateTool(Tool::Select);
    m_gizmoMode = mode;
}

bool EditorApp::BrushHit(int index, float x, float y, glm::vec3& point) const {
    if (!m_world)
        return false;
    if (m_tool == Tool::Channels &&
        (!m_landscape.loaded() || !m_ecotopes.bound(m_landscape.directory)))
        return false;
    const auto& vp = m_viewports[index];
    const smvk::Extent2D extent{uint32_t(vp.rect.w), uint32_t(vp.rect.h)};
    glm::vec3 origin;
    const glm::vec3 ray = MouseRay(x, y, extent, vp.viewProj, origin);
    const auto& pv = m_placement.preview;
    if (m_tool == Tool::Scatter && pv.domainKind == tour::DomainKind::MeshSurface) {
        const auto hit = PickNode(index, x, y, extent);
        if (!hit || hit->node != pv.compiled.meshNode)
            return false;
        point = origin + ray * hit->t;
        return true;
    }
    if (m_tool == Tool::Scatter && pv.domainKind == tour::DomainKind::Grid) {
        if (std::abs(ray.y) < 1e-6f)
            return false;
        const float t = (pv.grid.origin.y - origin.y) / ray.y;
        point = origin + ray * t;
        return t > 0;
    }
    const auto group = m_terrainGroups.find(TerrainGroupOf(m_selected));
    if (m_landscape.loaded() &&
        (m_tool == Tool::Scatter ? pv.compiled.terrainBind == placement::kSceneTerrain
                                 : m_tool == Tool::Channels || group == m_terrainGroups.end()))
        return SceneTerrain::intersect(m_world->terrainSource.hfield, origin, ray, FLT_MAX, point);
    const auto* field = m_tool == Tool::Scatter          ? &pv.terrainField
                        : group != m_terrainGroups.end() ? &group->second.data.heights
                                                         : nullptr;
    float t;
    if (!field || field->width < 2 || !tour::TerrainRaycast(*field, origin, ray, 5000.f, t))
        return false;
    point = origin + ray * t;
    return true;
}

void EditorApp::DrawBrushSettings() {
    int op = m_tool == Tool::Channels  ? 7
             : m_tool == Tool::Scatter ? (m_eraseScatter ? 6 : 5)
                                       : m_paintOp;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::Combo(
            "##operation",
            &op,
            "Raise\0Lower\0Flatten\0Smooth\0Rake\0Scatter\0Erase scatter\0World channels\0")) {
        if (op < 5)
            m_paintOp = op;
        else if (op < 7)
            m_eraseScatter = op == 6;
        ActivateTool(op == 7 ? Tool::Channels : op < 5 ? Tool::Sculpt : Tool::Scatter);
    }
    if (m_tool == Tool::Channels) {
        ImGui::TextWrapped("Drag on the landscape. Shift smooths, Ctrl restores. Esc cancels the "
                           "stroke or exits the brush.");
        if (ImGui::Button("Show channels"))
            ActivateTool(Tool::Channels);
        ImGui::SameLine();
        if (ImGui::Button("Done"))
            ActivateTool(Tool::Select);
        return;
    }
    const bool scatter = m_tool == Tool::Scatter;
    if (!scatter && TerrainGroupOf(m_selected) == UINT32_MAX)
        ImGui::TextWrapped("%s",
                           m_landscape.loaded()
                               ? m_landscape.name.c_str()
                               : "Attach a terrain asset or select a terrain group.");
    if (scatter && m_placement.current()) {
        ImGui::TextWrapped("%s", m_placement.current()->name.c_str());
        if (!m_placement.preview.ok)
            ImGui::TextWrapped("%s", m_placement.preview.error.c_str());
        else
            ImGui::TextDisabled("%zu preview instances", m_placement.preview.accepted.size());
    }
    auto control =
        [](const char* label, float& v, float speed, float lo, float hi, const char* fmt) {
            ImGui::SetNextItemWidth(-80);
            ImGui::DragFloat(label, &v, speed, lo, hi, fmt, ImGuiSliderFlags_AlwaysClamp);
        };
    control("Radius", scatter ? m_scatterBrushRadius : m_paintRadius, .25f, .5f, 256.f, "%.1f m");
    control("Strength",
            scatter ? m_scatterBrushStrength : m_paintStrength,
            .01f,
            .01f,
            scatter ? 1.f : 64.f,
            "%.2f");
    control("Spacing",
            scatter ? m_scatterBrushSpacing : m_paintStrokeSpacing,
            .01f,
            .05f,
            2.f,
            "%.2f radius");
    if (ImGui::CollapsingHeader("Brush tip, presets and pen pressure")) {
        ImGui::Checkbox("Pressure affects strength", &m_penPressureToStrength);
        ImGui::Checkbox("Pressure affects radius", &m_penPressureToRadius);
        DrawBrushPresetControls(scatter);
    }
    if (ImGui::Button("Done (Esc)"))
        ActivateTool(Tool::Select);
}
} // namespace editor

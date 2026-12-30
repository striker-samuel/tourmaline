// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_brush_tip_ui.h"
#include "editor_brush_trace.h"
#include "editor_sculpt_preview.h"
#include <Engine/Profile/profile.h>
#include <utility>

namespace editor {
// These operations bind to the document that owns each transaction. The
// viewport and map only provide contacts, pressure and path discontinuities.
const EditorApp::SurfaceTargets& EditorApp::BrushTargets() {
    using tour::brush::StrokeEnd;
    static SurfaceTargets targets;
    static const bool registered = [] {
        const bool sculpt = targets.Register(
            "terrain.height",
            "Sculpt",
            {[](EditorApp& a, const BrushContact& c) {
                 a.StampTerrainHit(a.m_strokeGroup,
                                   {c.hit.x, c.hit.z},
                                   a.m_paintLast,
                                   c.strength,
                                   c.radius,
                                   c.eraser || c.reverse,
                                   c.hit.y,
                                   c.smooth);
             },
             [](EditorApp& a) { a.m_paintLast = glm::vec2(-1e9f); },
             [](EditorApp& a, StrokeEnd end) { a.FinishTerrainStroke(end == StrokeEnd::Cancel); }});
        const bool scatter = targets.Register(
            "placement.scatter",
            "Scatter",
            {[](EditorApp& a, const BrushContact& c) {
                 a.StampScatterHit(
                     c.hit, c.strength, c.radius, c.eraser || (a.m_eraseScatter != c.reverse));
             },
             [](EditorApp& a) { a.m_scatterPaintLast = glm::vec2(-1e9f); },
             [](EditorApp& a, StrokeEnd end) {
                 const auto& target = a.ActiveCam().pivot();
                 if (a.m_placement.finishPaint(end == StrokeEnd::Cancel,
                                               glm::vec2(target.x, target.z)) &&
                     end == StrokeEnd::Commit)
                     a.AutosaveTour();
             }});
        const bool channels =
            targets.Register("surface.masks",
                             "World channels",
                             {[](EditorApp& a, const BrushContact& c) {
                                  SMVK_PROFILE_SCOPE("Editor_PaintWorldChannels");
                                  a.m_landscape.samplePoint = {c.hit.x, c.hit.z};
                                  a.m_ecotopes.paint(a.m_landscape.samplePoint,
                                                     c.radius,
                                                     c.strength,
                                                     c.eraser,
                                                     &a.m_world->terrainSource.hfield,
                                                     c.smooth);
                              },
                              [](EditorApp& a) {
                                  if (auto* doc = a.m_ecotopes.bound(a.m_landscape.directory))
                                      doc->breakSegment();
                              },
                              [](EditorApp& a, StrokeEnd end) {
                                  a.m_ecotopes.finishViewport(end == StrokeEnd::Cancel);
                              }});
        return sculpt && scatter && channels;
    }();
    assert(registered);
    return targets;
}

void EditorApp::BeginBrush(Tool tool, uint32_t group) {
    const char* key = tool == Tool::Channels  ? "surface.masks"
                      : tool == Tool::Scatter ? "placement.scatter"
                                              : "terrain.height";
    m_interaction = &BrushTargets().Find(key)->impl;
    m_strokeGroup = group;
    m_gesture.mode = tool == Tool::Scatter  ? m_scatterStroke
                     : tool == Tool::Sculpt ? m_sculptStroke
                                            : brush::Stroke::Freehand;
    m_gestureRadius = tool == Tool::Scatter ? m_scatterBrushRadius : m_paintRadius;
    BrushGap();
}

void EditorApp::BrushGap() {
    m_gesture.gap();
    m_interaction->gap(*this);
}

void EditorApp::SampleBrush(const BrushContact& contact) {
    m_gesture.sample(contact, [&](const BrushContact& c) { m_interaction->apply(*this, c); });
}

void EditorApp::ReleaseBrush() {
    m_gesture.release(m_gestureRadius,
                      [&](const BrushContact& c) { m_interaction->apply(*this, c); });
}

void EditorApp::EndBrush(tour::brush::StrokeEnd reason) {
    m_gesture.gap();
    if (m_interaction) {
        const auto* active = std::exchange(m_interaction, nullptr);
        active->finish(*this, reason);
    }
    m_mapPainting = m_brushPressed = false;
}

void EditorApp::CancelGesture() {
    m_viewRadiusDrag = m_mapRadiusDrag = {};
    m_brushPath.count = 0;
    EndBrush(tour::brush::StrokeEnd::Cancel);
    if (m_world) {
        if (m_gizmoDragging)
            CancelTransformSelection();
        if (m_transposeDrag == 2 && m_transposeOwner == m_selected) {
            auto& scene = m_world->m_hierarchy;
            scene.localTransform[m_selected] = m_transposeBaseMat;
            tour::markAsChanged(scene, int(m_selected));
            tour::recalculateGlobalTransforms(scene);
        }
    }
    if (m_transposeDrag) {
        m_transposeA = m_transposeStartA;
        m_transposeB = m_transposeStartB;
    }
    m_gizmoDragging = m_vpBoxDragging = m_volumeBrushDragging = m_brushPressed = false;
    m_volumeBrushStage = m_transposeDrag = 0;
    m_gizmoAxis = m_transposeHandle = m_dragVp = -1;
    m_dragRoots.clear();
}

void EditorApp::ShowBrushInspector() {
    m_showRightSide = m_showInspectorPanel = true;
    m_requestedPanel = "Inspector";
}

void EditorApp::SelectMapSource(bool channels) {
    if (m_ecotopes.mapActive() != channels) {
        FinishMapStroke();
        m_ecotopes.selectMap(channels);
    }
    if (channels || SceneMapBrush())
        ShowBrushInspector();
}

void EditorApp::ActivateTool(Tool tool) {
    if (m_tool != tool)
        CancelGesture();
    m_tool = tool;
    m_probeContact.reset();
    m_probeStatus = nullptr;
    if (tool == Tool::Probe) {
        m_showGiVizWindow = m_showCubemapGizmos = true;
        m_requestedPanel = "GI probe viz";
    }
    m_selMode = SelMode::Mesh;
    if (tool == Tool::Transpose) {
        m_showRightSide = m_showToolSettingsPanel = true;
        m_requestedPanel = "Tool Settings";
    }
    if (BrushActive()) {
        m_lastBrush = tool;
        ShowBrushInspector();
        if (m_worldMapVisible && m_showWorldMapPanel) {
            SelectMapSource(tool == Tool::Channels);
            if (tool != Tool::Channels)
                m_map.tool = tour::worldmap::Tool::Sculpt;
        }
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

void EditorApp::ChooseGizmoSpace(GizmoSpace space) {
    if (m_gizmoDragging || m_transposeDrag)
        return;
    m_gizmoSpace = space;
    Log(std::string("Gizmo space: ") + GizmoSpaceName(space) +
        (space == GizmoSpace::Local ? " (node axes, scale stays local)" : ""));
}

void EditorApp::ChooseGizmoPivot(GizmoPivot pivot) {
    if (m_gizmoDragging || m_transposeDrag)
        return;
    m_gizmoPivot = pivot;
    Log(std::string("Gizmo pivot: ") + GizmoPivotName(pivot));
}

bool EditorApp::BrushOnLandscape() const {
    if (!m_landscape.loaded())
        return false;
    if (m_tool == Tool::Scatter) {
        const auto& preview = m_placement.preview;
        return preview.domainKind == tour::DomainKind::Heightfield &&
               preview.compiled.terrainBind == placement::kSceneTerrain;
    }
    return m_tool == Tool::Channels || !m_terrainGroups.contains(TerrainGroupOf(m_selected));
}

float EditorApp::LandscapeRadius(float requested) const {
    return brush::SculptGrid(m_world->terrainSource.hfield.meta,
                             requested,
                             m_terrainTip,
                             m_paintOp,
                             m_fitSculptGrid)
        .radius;
}

float EditorApp::BrushRadius(float radiusScale) const {
    if (m_tool == Tool::Channels) {
        const auto* doc = m_ecotopes.bound(m_landscape.directory);
        return std::max(doc ? doc->pitch() : 0.f, m_ecotopes.radius() * radiusScale);
    }
    if (m_tool == Tool::Scatter)
        return std::clamp(m_scatterBrushRadius * radiusScale, .5f, 256.f);
    const float requested = m_paintRadius * radiusScale;
    return BrushOnLandscape() ? LandscapeRadius(requested) : requested;
}

bool EditorApp::BrushHit(int index, float x, float y, glm::vec3& point) const {
    brush_trace::Span trace(&brush_trace::Sample::hit);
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
    if (BrushOnLandscape())
        return SceneTerrain::intersect(m_world->terrainSource.hfield,
                                       origin,
                                       ray,
                                       FLT_MAX,
                                       point,
                                       m_tool == Tool::Sculpt && m_brushPressed ? &m_landscape
                                                                                : nullptr);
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
    if (MapChannels()) {
        DrawWorldChannels();
        return;
    }
    const bool map = SceneMapBrush();
    const bool group = map && m_worldMapGroup != UINT32_MAX;
    int op = !map && m_tool == Tool::Channels    ? 7
             : !group && m_tool == Tool::Scatter ? (m_eraseScatter ? 6 : 5)
                                                 : m_paintOp;
    ImGui::SetNextItemWidth(-1);
    const char* names[] = {"Raise",
                           "Lower",
                           "Flatten",
                           "Smooth",
                           "Rake",
                           "Scatter",
                           "Erase scatter",
                           "World channels"};
    if (ImGui::Combo("##operation", &op, names, group ? 5 : 8)) {
        FinishMapStroke();
        if (op < 5)
            m_paintOp = op;
        else if (op < 7)
            m_eraseScatter = op == 6;
        ActivateTool(op == 7 ? Tool::Channels : op < 5 ? Tool::Sculpt : Tool::Scatter);
        if (map && op == 7)
            m_mapCommand = tour::worldmap::Command::Paint;
    }
    if (op == 7) {
        DrawWorldChannels();
        return;
    }
    const bool scatter = op >= 5;
    DrawBrushPresetControls(scatter);
    if (!scatter && TerrainGroupOf(m_selected) == UINT32_MAX)
        ImGui::TextWrapped("%s",
                           m_landscape.loaded()
                               ? m_landscape.name.c_str()
                               : "Attach a terrain asset or select a terrain group.");
    if (scatter && m_placement.current()) {
        ImGui::TextWrapped("%s", m_placement.current()->name.c_str());
        if (!m_placement.preview.ok)
            ImGui::TextWrapped("%s", m_placement.preview.error.c_str());
        else {
            auto& preview = m_placement.preview;
            ImGui::TextDisabled("%zu placements  /  Shift-click to trace", preview.accepted.size());
            if (preview.traceId) {
                if (const auto* point = preview.traced())
                    ImGui::Text("Trace #%d  /  Prototype %u", preview.picked, point->proto);
                else
                    ImGui::TextDisabled("Pinned placement unavailable");
                if (ImGui::SmallButton("Graph trace"))
                    m_placement.showGraph = true;
                ImGui::SameLine();
                if (ImGui::SmallButton("Clear trace"))
                    preview.clearTrace();
            }
        }
    }
    const bool terrain = !group && !scatter && m_landscape.loaded() &&
                         (map || TerrainGroupOf(m_selected) == UINT32_MAX);
    if (terrain && ImGui::CollapsingHeader("Sculpt detail")) {
        const auto& meta = m_world->terrainSource.hfield.meta;
        if (ImGui::Button("Terrain shading"))
            ImGui::OpenPopup("Shading");
        if (ImGui::BeginPopup("Shading")) {
            DrawPreviewSettings();
            ImGui::EndPopup();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", ViewModeName(m_viewports[0].viewMode));
        brush::SampleToggle(m_showSculptSamples, m_showSculptChanges);
        brush::GridControls(
            meta, m_paintRadius, m_paintStrength, m_terrainTip, m_paintOp, m_fitSculptGrid);
    }
    brush::Value(
        "Radius", scatter ? m_scatterBrushRadius : m_paintRadius, .5f, 256.f, "%.2f m", true);
    brush::Value("Strength",
                 scatter ? m_scatterBrushStrength : m_paintStrength,
                 .01f,
                 scatter ? 1.f : 64.f,
                 terrain && (m_paintOp < 2 || m_paintOp == 4) ? "%.2f m" : "%.2f",
                 !scatter);
    const auto stroke = scatter ? m_scatterStroke : m_sculptStroke;
    if (stroke == brush::Stroke::Freehand || stroke == brush::Stroke::Line)
        brush::Value("Spacing", scatter ? m_scatterBrushSpacing : m_paintStrokeSpacing, .05f, 2.f);
    brush::DrawTipControls(scatter ? m_scatterTip : m_terrainTip,
                           !scatter && m_paintOp == 4,
                           scatter ? m_scatterBrushRadius : m_paintRadius,
                           !scatter,
                           !scatter && m_paintOp < 2);
    if (terrain)
        DrawTerrainCopyStatus();
}
} // namespace editor

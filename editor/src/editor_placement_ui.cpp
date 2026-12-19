// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// PlacementGraph editor UI: node canvas, inspector panels, viewport overlay.
// Model/compiler/persistence live in editor_placement.cpp; this file is
// presentation only (ImGui). All functions are EditorApp methods.

#include "editor_app.h"
#include "editor_attr_ui.h" // the attribute-widget stubs (attr::Float/...)
#include "editor_placement.h"
#include "editor_scene_graph_layout.h"

#include <cmath>
#include <cstdio>

#include <imgui.h>

namespace editor {
namespace {

using namespace editor::placement;
using namespace tour;

// Render a copy so activation can capture the previous document even
// when ImGui changes the value on the very first frame of a drag.
bool DrawKnob(const dg::KnobDef& knob, KnobValue& value) {
    const char* label = knob.label;
    const char* hint = knob.hint;
    switch (knob.type) {
    case dg::KnobType::Float: {
        float* v = &std::get<float>(value);
        if (knob.widget == dg::KnobWidget::Slider)
            return attr::Slider(label, v, knob.min, knob.max, knob.format, hint);
        return attr::Float(label, v, knob.step, knob.min, knob.max, knob.format, hint);
    }
    case dg::KnobType::Vec2:
        return attr::Vec2(label,
                          std::get<placement::Float2>(value).data(),
                          knob.step,
                          knob.min,
                          knob.max,
                          knob.format,
                          hint);
    case dg::KnobType::Vec3:
        return attr::Vec3Compact(label, std::get<placement::Float3>(value).data(), knob.step, hint);
    case dg::KnobType::IVec2: {
        attr::LabelCell(label, hint);
        ImGui::SetNextItemWidth(-1.0f);
        const bool changed = ImGui::DragInt2(attr::Id(label).c_str(),
                                             std::get<placement::Int2>(value).data(),
                                             knob.step,
                                             int(knob.min),
                                             int(knob.max),
                                             knob.format);
        if (hint && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", hint);
        return changed;
    }
    }
    return false;
}

} // namespace

// ---- selected-node params -------------------------------------------------------
void EditorApp::PushPlacementUndo() {
    m_placement.pushUndo();
    AutosaveTour(); // graphs ride the tour doc (img.*/place.* settings)
}
void EditorApp::DirtyPlacementOnEdit() {
    if (ImGui::IsItemEdited() || ImGui::IsItemDeactivatedAfterEdit()) {
        MarkPlacementDirty();
        if (ImGui::IsItemDeactivatedAfterEdit())
            AutosaveTour(); // once per finished edit, not per tick
    }
}

void EditorApp::DrawPlacementParams(GraphDoc& doc, PNode& n) {
    // A graph node's parameters keep their own state regardless of selection.
    const attr::ScopedID graphNodeId{int(n.id)};
    ImGui::Text("%s  (#%u)", NodeKindName(n.kind), n.id);
    ImGui::Separator();
    const auto* type = PlacementType(n.kind);
    if (type && !type->knobs.empty()) {
        for (const auto& knob : type->knobs) {
            const attr::ScopedID knobId{knob.name};
            auto value = ReadKnob(n, knob.name);
            if (!value) {
                attr::Readonly(knob.label, "Invalid value");
                continue;
            }
            const bool edited = DrawKnob(knob, *value);
            const bool finished = ImGui::IsItemDeactivatedAfterEdit();
            if (ImGui::IsItemActivated())
                PushPlacementUndo();
            if (edited && WriteKnob(n, knob.name, *value))
                MarkPlacementDirty();
            if (finished)
                AutosaveTour();
        }
        return;
    }

    // Specialized and unmigrated nodes retain their custom controls.
    auto& F = n.f;
    switch (n.kind) {
    case NodeKind::Mesh: {
        if (n.i.empty())
            n.i = {-1};
        int node = n.i[0];
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        if (attr::IntBox("Scene node",
                         &node,
                         "The scene node whose glTF primitive is extracted at "
                         "compile"))
            n.i[0] = node;
        DirtyPlacementOnEdit();
        if (ImGui::Button("Use selected")) {
            m_placement.pushUndo();
            n.i[0] = (m_selected == UINT32_MAX) ? -1 : (int)m_selected;
            MarkPlacementDirty();
        }
        {
            char selb[32];
            std::snprintf(selb,
                          sizeof(selb),
                          "%s",
                          m_selected == UINT32_MAX ? "-" : std::to_string(m_selected).c_str());
            attr::Readonly("Selected", selb);
        }
        if (n.i[0] < 0)
            ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "No scene node bound.");
        break;
    }
    case NodeKind::PointCloud: {
        if (n.i.empty())
            n.i = {-1};
        int source = n.i[0];
        if (attr::IntBox("Stroke index",
                         &source,
                         "-1 uses all legacy painted samples; 0+ chooses one stroke")) {
            m_placement.pushUndo();
            n.i[0] = std::max(-1, source);
            MarkPlacementDirty();
        }
        ImGui::TextDisabled("Sources: %zu painted strokes. -1 = all.", m_surfaceStrokes.size());
        ImGui::TextWrapped("Each painted point becomes one instancing candidate. "
                           "Connect this domain to Layer; density, prototype and "
                           "spacing controls remain active. GPU scatter uses the same source.");
        break;
    }
    case NodeKind::Terrain: {
        if (F.size() < 6)
            F = {0, 0, 64, 64, 8, 0.02f};
        if (n.i.empty())
            n.i = {1};
        float o[2] = {F[0], F[1]};
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        if (attr::Vec2(
                "Origin XZ", o, 0.5f, 0.0f, 0.0f, "%.1f", "The terrain's world X/Z origin (m)")) {
            F[0] = o[0];
            F[1] = o[1];
        }
        DirtyPlacementOnEdit();
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float("Size", &F[2], 0.5f, 1.0f, 1024.0f, "%.1f", "The terrain extent (m)");
        DirtyPlacementOnEdit();
        float res = F[3];
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        if (attr::Float("Resolution", &res, 1.0f, 8.0f, 256.0f, "%.0f", "Samples per axis"))
            F[3] = std::floor(res);
        DirtyPlacementOnEdit();
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float(
            "Hill height", &F[4], 0.1f, 0.0f, 128.0f, "%.1f", "The analytic hill amplitude (m)");
        DirtyPlacementOnEdit();
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float(
            "Hill frequency", &F[5], 0.002f, 0.0005f, 1.0f, "%.4f", "The analytic hill frequency");
        DirtyPlacementOnEdit();
        int seed = n.i[0];
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        if (attr::IntBox("Noise seed", &seed, "The value-noise seed (analytic hills)"))
            n.i[0] = seed;
        DirtyPlacementOnEdit();
        // Live terrain binding: scatter over a CREATED (painted) terrain
        // group instead of the analytic hills.
        if (n.i.size() < 2)
            n.i.resize(2, -1);
        ImGui::Separator();
        if (n.i[1] >= 0 && m_terrainGroups.contains((uint32_t)n.i[1])) {
            ImGui::Text("Bound to live terrain group #%u", (uint32_t)n.i[1]);
            ImGui::Text("Previews and scatter sample the PAINTED heights; "
                        "painting marks this preview dirty.");
            if (ImGui::Button("Unbind (analytic)")) {
                PushPlacementUndo();
                n.i[1] = -1;
                MarkPlacementDirty();
            }
        } else {
            ImGui::Text("Unbound: analytic hills (two value-noise "
                        "octaves, no scene geometry).");
            if (ImGui::Button("Use selected (bind live terrain)")) {
                const uint32_t group = TerrainGroupOf(m_selected);
                if (group != UINT32_MAX) {
                    PushPlacementUndo();
                    n.i[1] = int(group);
                    MarkPlacementDirty();
                } else {
                }
            }
        }
        break;
    }
    case NodeKind::Slope: {
        if (F.size() < 2)
            F = {0, 40};
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float("Flat deg", &F[0], 0.5f, 0.0f, 90.0f, "%.0f", "Slope below this passes fully");
        DirtyPlacementOnEdit();
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float(
            "Steep deg", &F[1], 0.5f, 0.0f, 90.0f, "%.0f", "Slope above this rejects fully");
        DirtyPlacementOnEdit();
        break;
    }
    case NodeKind::Altitude: {
        if (F.size() < 4)
            F = {0, 5, 15, 25};
        const char* labels[4] = {"Lo in", "Lo full", "Hi full", "Hi out"};
        for (int k = 0; k < 4; ++k) {
            if (ImGui::IsItemActivated())
                PushPlacementUndo();
            attr::Float(labels[k], &F[k], 0.5f, 0.0f, 0.0f, "%.1f", "The altitude band edge (m)");
            DirtyPlacementOnEdit();
        }
        break;
    }
    case NodeKind::Remap: {
        if (F.size() < 4)
            F = {0, 1, 0, 1};
        const char* labels[4] = {"In min", "In max", "Out min", "Out max"};
        for (int k = 0; k < 4; ++k) {
            if (ImGui::IsItemActivated())
                PushPlacementUndo();
            attr::Float(labels[k], &F[k], 0.05f, 0.0f, 0.0f, "%.3f", "The remap range edge");
            DirtyPlacementOnEdit();
        }
        break;
    }
    case NodeKind::Smoothstep: {
        if (F.size() < 2)
            F = {0, 1};
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Vec2("Edges", &F[0], 0.05f, 0.0f, 0.0f, "%.3f", "The smoothstep edge0/edge1 pair");
        DirtyPlacementOnEdit();
        break;
    }
    case NodeKind::Power: {
        if (F.empty())
            F = {2};
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float("Exponent", &F[0], 0.05f, 0.01f, 8.0f, "%.2f", "The power curve exponent");
        DirtyPlacementOnEdit();
        break;
    }
    case NodeKind::Accept: {
        if (F.empty())
            F = {1.0f};
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Slider("Scale",
                     &F[0],
                     0.0f,
                     2.0f,
                     "%.2f",
                     "Stochastic accept: raising density reveals new stable "
                     "instances");
        DirtyPlacementOnEdit();
        break;
    }
    case NodeKind::Prototypes: {
        if (F.size() < 2)
            F = {0, 35};
        bool rock = F[0] != 0.0f;
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        if (attr::Check("Slope to rock", &rock, "Flip to the rock prototype above this slope"))
            F[0] = rock ? 1.0f : 0.0f;
        DirtyPlacementOnEdit();
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float("Rock over deg", &F[1], 0.5f, 0.0f, 90.0f, "%.0f", "The slope threshold (deg)");
        DirtyPlacementOnEdit();
        const size_t rows = n.s.size();
        for (size_t r = 0; r < rows; ++r) {
            ImGui::PushID((int)r);
            char uri[256];
            std::snprintf(uri, sizeof(uri), "%s", n.s[r].c_str());
            if (ImGui::IsItemActivated())
                PushPlacementUndo();
            if (attr::Text("URI",
                           uri,
                           sizeof(uri),
                           "Resolves to a scene mesh at runtime (first cluster "
                           "match wins)"))
                n.s[r] = uri;
            DirtyPlacementOnEdit();
            if (F.size() < 2 + 2 * (r + 1))
                F.resize(2 + 2 * (r + 1), 0.5f);
            if (ImGui::IsItemActivated())
                PushPlacementUndo();
            attr::Float(
                "Weight", &F[2 + 2 * r], 0.05f, 0.0f, 100.0f, "%.2f", "The prototype's pick share");
            DirtyPlacementOnEdit();
            if (ImGui::IsItemActivated())
                PushPlacementUndo();
            attr::Float("Radius",
                        &F[2 + 2 * r + 1],
                        0.05f,
                        0.05f,
                        32.0f,
                        "%.2f",
                        "The prototype's spacing radius (m)");
            DirtyPlacementOnEdit();
            if (ImGui::Button("Remove row") && rows > 1) {
                m_placement.pushUndo();
                n.s.erase(n.s.begin() + r);
                F.erase(F.begin() + 2 + 2 * r, F.begin() + 2 + 2 * r + 2);
                MarkPlacementDirty();
                ImGui::PopID();
                break;
            }
            ImGui::Separator();
            ImGui::PopID();
        }
        if (rows < 8 && ImGui::Button("Add prototype")) {
            m_placement.pushUndo();
            n.s.push_back("Proto" + std::to_string(rows));
            n.f.push_back(1.0f);
            n.f.push_back(0.5f);
            MarkPlacementDirty();
        }
        {
            char rowsb[48];
            std::snprintf(rowsb, sizeof(rowsb), "%u (GPU kernel limit: 8)", (unsigned)n.s.size());
            attr::Readonly("Rows", rowsb);
        }
        break;
    }
    case NodeKind::Transform: {
        if (F.size() < 2)
            F = {0.8f, 1.2f};
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float(
            "Min scale", &F[0], 0.02f, 0.01f, 32.0f, "%.2f", "The instance scale range floor");
        DirtyPlacementOnEdit();
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float(
            "Max scale", &F[1], 0.02f, 0.01f, 32.0f, "%.2f", "The instance scale range ceiling");
        DirtyPlacementOnEdit();
        break;
    }
    case NodeKind::Spacing: {
        if (F.empty())
            F = {0.0f};
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        attr::Float("Min spacing",
                    &F[0],
                    0.1f,
                    0.0f,
                    64.0f,
                    "%.1f",
                    "The spacing solver radius (m; 0 = off)");
        DirtyPlacementOnEdit();
        break;
    }
    case NodeKind::Layer: {
        if (F.empty())
            F = {4096};
        int cands = (int)F[0];
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        if (attr::Int("Candidates", &cands, 64, 65536, "The per-tile candidate cap"))
            F[0] = (float)cands;
        DirtyPlacementOnEdit();
        if (n.s.empty())
            n.s = {"1234"};
        char seed[64];
        std::snprintf(seed, sizeof(seed), "%s", n.s[0].c_str());
        if (ImGui::IsItemActivated())
            PushPlacementUndo();
        if (attr::Text("Seed",
                       seed,
                       sizeof(seed),
                       "Stable IDs derive from seed+tile+index: streaming order "
                       "never reshuffles"))
            n.s[0] = seed;
        DirtyPlacementOnEdit();
        break;
    }
    default:
        ImGui::Text("No parameters (wire inputs).");
        break;
    }
}

// ---- canvas ------------------------------------------------------------------
void EditorApp::DrawPlacementGraph() {
    GraphDoc* doc = m_placement.current();
    ImGui::SetNextWindowSize(ImVec2(1100, 720), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Placement Graph", &m_placement.showGraph)) {
        ImGui::End();
        return;
    }
    // Keyboard-focus ownership of the Del key: while any window of this
    // hierarchy is focused, the canvas's own Del (node/wire removal)
    // wins and ModalDelete stands down. Reset by DrawUI each frame.
    m_imguiFocusInPlacementGraph = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    // Toolbar: graph select/add/delete, undo/redo, badges, preview controls.
    {
        if (ImGui::BeginCombo("Graph", doc ? doc->name.c_str() : "-")) {
            for (const auto& [gid, g] : m_placement.graphs) {
                const bool sel = gid == m_placement.active;
                if (ImGui::Selectable((g.name + "##" + std::to_string(gid)).c_str(), sel)) {
                    m_placement.active = gid;
                    m_placementCanvasId = 0;
                    MarkPlacementDirty();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button("New")) {
            m_placement.pushUndo();
            m_placement.addGraph("");
            MarkPlacementDirty();
        }
        ImGui::SameLine();
        if (ImGui::Button("Undo") && m_placement.undo()) {
            MarkPlacementDirty();
            AutosaveTour();
        }
        ImGui::SameLine();
        if (ImGui::Button("Redo") && m_placement.redo()) {
            MarkPlacementDirty();
            AutosaveTour();
        }
        ImGui::SameLine();
        if (ImGui::Button("Refresh"))
            MarkPlacementDirty();
        ImGui::SameLine();
        ImGui::Checkbox("Overlay", &m_placement.showOverlay);
        ImGui::SameLine();
        ImGui::Checkbox("Rejected", &m_placement.showRejected);
        // Undo and redo replace the graph map and invalidate its pointers.
        doc = m_placement.current();
        DrawBrushPresetControls(true);
        if (doc) {
            if (ImGui::Checkbox("Paint GPU instancer density", &m_paintScatter)) {
                if (m_paintScatter) {
                    EnsureScatterMaskGraph();
                    m_paintTerrain = false;
                } else
                    m_scatterPaintLast = glm::vec2(-1e9f, -1e9f);
            }
            ImGui::SameLine();
            ImGui::Checkbox("Erase", &m_eraseScatter);
            ImGui::DragFloat(
                "Brush radius##scatter", &m_scatterBrushRadius, 0.25f, 0.5f, 256.0f, "%.1f m");
            ImGui::SameLine();
            ImGui::DragFloat(
                "Opacity##scatter", &m_scatterBrushStrength, 0.01f, 0.0f, 1.0f, "%.2f");
            ImGui::SameLine();
            ImGui::DragFloat(
                "Spacing##scatter", &m_scatterBrushSpacing, 0.01f, 0.05f, 2.0f, "%.2f radius");
            ImGui::Checkbox("Pen pressure to strength##scatter", &m_penPressureToStrength);
            ImGui::SameLine();
            ImGui::Checkbox("Pen pressure to radius##scatter", &m_penPressureToRadius);
            if (ImGui::Button("Undo placement edit") && m_placement.undo()) {
                MarkPlacementDirty();
                AutosaveTour();
            }
            ImGui::SameLine();
            auto& strokes = m_placement.paintStamps[m_placement.active];
            if (ImGui::Button("Clear scatter mask") && !strokes.empty()) {
                m_placement.pushUndo();
                strokes.clear();
                MarkPlacementDirty();
                AutosaveTour();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%zu stamps | mouse or pen in viewport", strokes.size());
        }
        doc = m_placement.current();
        if (!doc) {
            ImGui::TextDisabled("No graph: create one to start scattering.");
            ImGui::End();
            return;
        }
    }
    CheckSurfaceBrushPlacementChanges();
    if (m_placement.preview.dirty)
        RefreshPlacementPreview();
    PreviewCache& pv = m_placement.preview;
    // Status line: compile + GPU badge + stats.
    {
        if (pv.ok) {
            ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.55f, 1), "Compiled OK");
            ImGui::SameLine();
            ImGui::TextDisabled("| GPU runtime: OK");
            ImGui::SameLine();
            ImGui::TextDisabled("| %s", pv.stats.c_str());
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1), "Error: %s", pv.error.c_str());
        }
        if (!pv.compiled.warning.empty())
            ImGui::TextDisabled("Note: %s", pv.compiled.warning.c_str());
    }
    // Canvas + side panel split.
    const float panelW = 340.0f;
    auto& canvas = m_placementCanvas;
    if (m_placementCanvasId != m_placement.active) {
        canvas = {};
        m_placementCanvasId = m_placement.active;
        canvas.fit = true;
    }
    canvas.annotations = doc->annotations;
    canvas.positions.clear();
    canvas.roles.clear();
    for (const auto& [id, n] : doc->nodes) {
        canvas.positions[id] = {n.pos[0], n.pos[1]};
        const std::string_view kind = NodeKindCategory(n.kind);
        canvas.roles[id] = kind == "Domain"   ? graphui::Role::Source
                           : kind == "Output" ? graphui::Role::Sink
                           : kind == "Field"  ? graphui::Role::Producer
                                              : graphui::Role::Operator;
    }
    const auto event = graphui::DrawCanvas(
        doc->Topology(), canvas, "##pcanvas", {-panelW - 8, -230}, [&] { m_placement.pushUndo(); });
    if (event.moved) {
        doc->annotations = canvas.annotations;
        for (auto& [id, n] : doc->nodes) {
            auto pos = canvas.positions.at(id);
            n.pos[0] = pos.x;
            n.pos[1] = pos.y;
        }
        m_tourDirty = true;
    }
    if (graphui::FinishLayoutEdit(event, canvas))
        AutosaveTour();
    auto commit = [&]() {
        MarkPlacementDirty();
        AutosaveTour();
    };
    if (event.connect) {
        // Replacing an input is one validated, undoable operation.
        auto next = *doc;
        if (auto old = next.inputLink(event.to, event.input))
            next.removeLink(old->id);
        if (next.addLink(event.from, event.output, event.to, event.input) &&
            tour::Validate(next.Topology()).ok) {
            m_placement.pushUndo();
            *doc = std::move(next);
            canvas.selectedLink = -1;
            commit();
        } else
            Log("Placement link rejected. Check plug types and cycles.");
    }
    if (event.contextNode)
        ImGui::OpenPopup("##placement-node");
    if (event.contextBackground)
        ImGui::OpenPopup("##placement-add");
    if (ImGui::BeginPopup("##placement-add")) {
        for (auto category : {"Domain", "Field", "Flow", "Output"}) {
            ImGui::SeparatorText(category);
            for (int k = 0; k < int(NodeKind::Count); ++k) {
                auto kind = NodeKind(k);
                if (std::string_view(NodeKindCategory(kind)) != category)
                    continue;
                if (ImGui::MenuItem(NodeKindName(kind))) {
                    m_placement.pushUndo();
                    canvas.Select(
                        int(doc->addNode(kind, canvas.context.x - 90, canvas.context.y - 15)));
                    commit();
                }
            }
        }
        ImGui::EndPopup();
    }
    bool erase = false;
    if (ImGui::BeginPopup("##placement-node")) {
        if (auto* n = doc->find(canvas.selectedNode)) {
            if (ImGui::MenuItem("Duplicate")) {
                m_placement.pushUndo();
                auto copy = *n;
                copy.id = doc->allocId();
                copy.pos[0] += 28;
                copy.pos[1] += 28;
                doc->nodes[copy.id] = copy;
                canvas.Select(int(copy.id));
                commit();
            }
            erase = ImGui::MenuItem("Delete");
        }
        ImGui::EndPopup();
    }
    if (erase ||
        (m_imguiFocusInPlacementGraph && !ImGui::IsAnyItemActive() &&
         (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace)))) {
        if (canvas.selectedLink >= 0 || canvas.selectedNode >= 0) {
            m_placement.pushUndo();
            if (canvas.selectedLink >= 0)
                doc->removeLink(canvas.selectedLink);
            else {
                doc->removeNode(canvas.selectedNode);
                for (auto id : canvas.extra)
                    doc->removeNode(id);
            }
            canvas.Select();
            commit();
        }
    }
    ImGui::SameLine();
    // Side panel: params + trace.
    ImGui::BeginChild("##ppanel", ImVec2(-1, -230.0f), true);
    {
        if (canvas.selectedNode >= 0) {
            if (PNode* n = doc->find(uint32_t(canvas.selectedNode)))
                DrawPlacementParams(*doc, *n);
            else
                canvas.Select();
        } else {
            ImGui::TextDisabled("Select a node to edit its parameters.");
            ImGui::TextDisabled("Select a wire to delete it.");
        }
    }
    ImGui::EndChild();
    // Bottom: trace + preview list.
    ImGui::BeginChild("##ptrace", ImVec2(-1, -1), true);
    {
        if (!pv.ok) {
            ImGui::TextDisabled("Fix the graph error to preview and trace instances.");
        } else {
            ImGui::Text("Accepted: %u   Rejected shown: %u",
                        (unsigned)pv.accepted.size(),
                        (unsigned)pv.rejected.size());
            ImGui::SameLine();
            static int traceIdx = 0;
            ImGui::SetNextItemWidth(120.0f);
            ImGui::InputInt("Trace #", &traceIdx, 1, 10);
            if (traceIdx < 0)
                traceIdx = 0;
            if (traceIdx >= 0 && (size_t)traceIdx < pv.accepted.size())
                pv.picked = traceIdx;
            else if ((size_t)traceIdx >= pv.accepted.size())
                pv.picked = -1;
            if (pv.picked >= 0 && (size_t)pv.picked < pv.accepted.size()) {
                const PreviewPoint& pp = pv.accepted[(size_t)pv.picked];
                char idb[96];
                std::snprintf(idb,
                              sizeof(idb),
                              "%08x %08x %08x %08x",
                              pp.id.w[0],
                              pp.id.w[1],
                              pp.id.w[2],
                              pp.id.w[3]);
                ImGui::Text("pos (%.2f, %.2f, %.2f)  proto %u  stable %s",
                            pp.p.x,
                            pp.p.y,
                            pp.p.z,
                            pp.proto,
                            idb);
                // Re-evaluate the field program at this point: per-node values.
                ::tour::DomainSample s =
                    (pv.domainKind == ::tour::DomainKind::Grid)
                        ? pv.grid.sample(pp.id, pp.candidate)
                        : (pv.domainKind == ::tour::DomainKind::Heightfield
                               ? pv.terrainDom.sample(pp.id)
                               : (pv.domainKind == ::tour::DomainKind::PointCloud
                                      ? pv.pointCloud.sample(pp.candidate)
                                      : ::tour::SampleMeshSurface(pv.mesh, pp.id)));
                std::vector<float> values = ::tour::EvaluateProgram(pv.compiled.program, s);
                if (ImGui::BeginTable("##ptracevals",
                                      2,
                                      ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("Node");
                    ImGui::TableSetupColumn("Value");
                    ImGui::TableHeadersRow();
                    for (size_t vi = 0; vi < values.size(); ++vi) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        int enid =
                            vi < pv.compiled.instrToNode.size() ? pv.compiled.instrToNode[vi] : -1;
                        const PNode* en = enid >= 0 ? doc->find((uint32_t)enid) : nullptr;
                        char nb[80];
                        // vi in the visible label AND the ID: one editor node
                        // can own several instructions (Accept scale-folding
                        // emits two), and identical labels would share an ID.
                        std::snprintf(nb,
                                      sizeof(nb),
                                      "v%u: %s #%d##trace%u",
                                      (unsigned)vi,
                                      en ? NodeKindName(en->kind) : "?",
                                      enid,
                                      (unsigned)vi);
                        if (ImGui::Selectable(nb, false, ImGuiSelectableFlags_SpanAllColumns))
                            if (en)
                                canvas.Select(enid);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.4g", (double)values[vi]);
                    }
                    ImGui::EndTable();
                }
            } else {
                ImGui::TextDisabled("Enter an accepted-point index to trace it through the graph.");
            }
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

// ---- viewport overlay -----------------------------------------------------------
void EditorApp::DrawPlacementOverlay() {
    PreviewCache& pv = m_placement.preview;
    if (!m_placement.showOverlay)
        return;
    CheckSurfaceBrushPlacementChanges();
    if (pv.dirty)
        RefreshPlacementPreview();
    if (!pv.ok)
        return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const auto protoColor = [](uint32_t proto, int alpha) {
        const float hue = std::fmod(float(proto) * 0.23f + 0.33f, 1.0f);
        ImColor c = ImColor::HSV(hue, 0.75f, 1.0f);
        c.Value.w = float(alpha) / 255.0f;
        return (ImU32)c;
    };
    for (int i = 0; i < ViewportCount(); ++i) {
        const EditorViewport& vp = m_viewports[i];
        if (vp.rect.w < 40 || vp.rect.h < 40)
            continue;
        const glm::mat4 vpm = vp.viewProj;
        const auto project = [&](const glm::vec3& w, ImVec2& out) {
            const glm::vec4 c = vpm * glm::vec4(w, 1.0f);
            if (c.w <= 1e-6f)
                return false;
            // The projection's near plane (reversed-Z ZO: ndc z = 1) and
            // the far side (z = 0): markers between the eye and near used
            // to draw over the view through the eye-plane-only test.
            if (c.z < 0.0f || c.z > c.w)
                return false;
            out.x = vp.rect.x + (c.x / c.w * 0.5f + 0.5f) * float(vp.rect.w);
            out.y = vp.rect.y + (c.y / c.w * 0.5f + 0.5f) * float(vp.rect.h);
            return true;
        };
        dl->PushClipRect(ImVec2(vp.rect.x, vp.rect.y),
                         ImVec2(vp.rect.x + vp.rect.w, vp.rect.y + vp.rect.h),
                         true);
        // Rejected first (under), then accepted.
        if (m_placement.showRejected) {
            size_t step = pv.rejected.size() > 1000 ? pv.rejected.size() / 1000 : 1;
            for (size_t k = 0; k < pv.rejected.size(); k += step) {
                ImVec2 s;
                if (!project(pv.rejected[k].p, s))
                    continue;
                dl->AddRectFilled(
                    ImVec2(s.x - 1, s.y - 1), ImVec2(s.x + 1, s.y + 1), IM_COL32(255, 70, 60, 140));
            }
        }
        {
            size_t step = pv.accepted.size() > 4000 ? pv.accepted.size() / 4000 : 1;
            for (size_t k = 0; k < pv.accepted.size(); k += step) {
                ImVec2 s;
                if (!project(pv.accepted[k].p, s))
                    continue;
                const ImU32 col = protoColor(pv.accepted[k].proto, 235);
                dl->AddRectFilled(
                    ImVec2(s.x - 1.5f, s.y - 1.5f), ImVec2(s.x + 1.5f, s.y + 1.5f), col);
            }
        }
        // Scatter-rect bounds (ground rect + label): grid tile or terrain field.
        if (pv.domainKind == ::tour::DomainKind::Grid ||
            pv.domainKind == ::tour::DomainKind::Heightfield) {
            float x0, z0, x1, z1, y;
            if (pv.domainKind == ::tour::DomainKind::Grid) {
                const ::tour::GridDomain& g = pv.grid;
                x0 = g.origin.x;
                z0 = g.origin.z;
                x1 = g.origin.x + g.extent.x;
                z1 = g.origin.z + g.extent.y;
                y = g.origin.y;
            } else {
                const ::tour::HeightfieldDomain& h = pv.terrainDom;
                x0 = h.extentMin.x;
                z0 = h.extentMin.y;
                x1 = h.extentMax.x;
                z1 = h.extentMax.y;
                y = 0.5f *
                    (pv.terrainField.sampleHeight(x0, z0) + pv.terrainField.sampleHeight(x1, z1));
            }
            glm::vec3 corners[4] = {
                {x0, y, z0},
                {x1, y, z0},
                {x1, y, z1},
                {x0, y, z1},
            };
            ImVec2 s[4];
            bool ok = true;
            for (int k = 0; k < 4; ++k)
                ok &= project(corners[k], s[k]);
            if (ok) {
                for (int k = 0; k < 4; ++k)
                    dl->AddLine(s[k], s[(k + 1) % 4], IM_COL32(240, 220, 90, 220), 1.5f);
                char label[64];
                std::snprintf(
                    label, sizeof(label), "placement: %u pts", (unsigned)pv.accepted.size());
                dl->AddText(
                    ImVec2(s[0].x + 4.0f, s[0].y - 10.0f), IM_COL32(240, 220, 90, 255), label);
            }
        }
        // Picked point cross.
        if (pv.picked >= 0 && (size_t)pv.picked < pv.accepted.size()) {
            ImVec2 s;
            if (project(pv.accepted[(size_t)pv.picked].p, s)) {
                dl->AddLine(
                    ImVec2(s.x - 7, s.y), ImVec2(s.x + 7, s.y), IM_COL32(255, 255, 255, 255), 2.0f);
                dl->AddLine(
                    ImVec2(s.x, s.y - 7), ImVec2(s.x, s.y + 7), IM_COL32(255, 255, 255, 255), 2.0f);
            }
        }
        dl->PopClipRect();
    }
}

} // namespace editor

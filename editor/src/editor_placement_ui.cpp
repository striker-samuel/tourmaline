// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// PlacementGraph editor UI: node canvas, inspector panels, viewport overlay.
// Model/compiler/persistence live in editor_placement.cpp; this file is
// presentation only (ImGui). All functions are EditorApp methods.

#include "editor_app.h"
#include "editor_attr_ui.h" // the attribute-widget stubs (attr::Float/...)
#include "editor_placement.h"

#include <cmath>
#include <cstdio>

#include <imgui.h>

namespace editor {
namespace {

using namespace editor::placement;
using namespace tour;

constexpr float kNodeW = 190.0f;
constexpr float kHeaderH = 26.0f;
constexpr float kRowH = 20.0f;

const char* DisplayName(NodeKind kind) {
    switch (kind) {
    case NodeKind::AudioEmitter:
        return "Point emitter";
    case NodeKind::Soundscape:
        return "Soundscape";
    case NodeKind::RayWorld:
        return "RT world";
    case NodeKind::Canopy:
        return "World canopy";
    case NodeKind::Clouds:
        return "Instance clouds";
    default:
        return NodeKindName(kind);
    }
}

ImU32 PinColor(PinType t) {
    switch (t) {
    case PinType::Domain:
        return IM_COL32(220, 220, 230, 255);
    case PinType::Field:
        return IM_COL32(120, 220, 130, 255);
    case PinType::Protos:
        return IM_COL32(240, 170, 80, 255);
    case PinType::Xform:
        return IM_COL32(110, 200, 240, 255);
    case PinType::Spacing:
        return IM_COL32(200, 140, 240, 255);
    case PinType::Instances:
        return IM_COL32(120, 209, 195, 255);
    default:
        return IM_COL32(255, 255, 255, 255);
    }
}
ImU32 KindHeaderColor(NodeKind k) {
    const char* cat = NodeKindCategory(k);
    if (cat[0] == 'D')
        return IM_COL32(52, 86, 140, 255); // Domain
    if (cat[0] == 'F' && cat[1] == 'i')
        return IM_COL32(46, 110, 58, 255); // Field
    if (cat[0] == 'F')
        return IM_COL32(150, 110, 40, 255); // Flow
    if (cat[0] == 'R')
        return IM_COL32(41, 98, 96, 255); // Offline RT
    return IM_COL32(150, 52, 52, 255);    // Output
}

float NodeHeight(const PNode& n) {
    const size_t rows = std::max(NodeInputs(n.kind).size(), NodeOutputs(n.kind).size());
    return kHeaderH + (float)rows * kRowH + 10.0f;
}

// Pin screen position (canvas space -> caller adds origin+pan).
ImVec2 PinPos(const PNode& n, bool input, size_t idx) {
    const float y = n.pos[1] + kHeaderH + 5.0f + float(idx) * kRowH + kRowH * 0.5f;
    return input ? ImVec2(n.pos[0], y) : ImVec2(n.pos[0] + kNodeW, y);
}

float BezierDist(ImVec2 p0, ImVec2 p1, ImVec2 p2, ImVec2 p3, ImVec2 m) {
    float best = 1e9f;
    for (int i = 1; i <= 20; ++i) {
        const float t = float(i) / 20.0f;
        const float u = 1.0f - t;
        ImVec2 q{
            u * u * u * p0.x + 3 * u * u * t * p1.x + 3 * u * t * t * p2.x + t * t * t * p3.x,
            u * u * u * p0.y + 3 * u * u * t * p1.y + 3 * u * t * t * p2.y + t * t * t * p3.y,
        };
        const float dx = q.x - m.x, dy = q.y - m.y;
        best = std::min(best, dx * dx + dy * dy);
    }
    return std::sqrt(best);
}

void WireCurve(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col, float thick) {
    const float dx = std::max(40.0f, std::abs(b.x - a.x) * 0.5f);
    dl->AddBezierCubic(a, ImVec2(a.x + dx, a.y), ImVec2(b.x - dx, b.y), b, col, thick);
}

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
    case dg::KnobType::Integer:
        return attr::Int(label, &std::get<int>(value), int(knob.min), int(knob.max), hint);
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
void EditorApp::DrawPlacementParams(GraphDoc&, PNode& target) {
    const attr::ScopedID graphNodeId{int(target.id)};
    ImGui::Text("%s  (#%u)", DisplayName(target.kind), target.id);
    ImGui::Separator();
    if (target.kind == NodeKind::Canopy || target.kind == NodeKind::Clouds) {
        ImGui::TextWrapped(
            target.kind == NodeKind::Canopy
                ? "Uses scene terrain and ecotope canopy rules, including off-screen tiles."
                : "Reads the scene's imported placement clouds. Prototype rows are local to each "
                  "cloud.");
        ImGui::TextWrapped("Connect instances to an RT world output.");
        return;
    }

    // Observe the widget that just ran. The first accepted delta owns
    // the undo boundary, even if it arrives after the activation frame.
    auto control = [&](const char* name, bool edited, auto apply) {
        const auto key = ImGui::GetID(name);
        auto* storage = ImGui::GetStateStorage();
        bool changed = !ImGui::IsItemActivated() && storage->GetBool(key);
        if (edited && apply(!changed)) {
            changed = true;
            storage->SetBool(key, true);
        }
        if (changed && !ImGui::IsItemActive()) {
            storage->SetBool(key, false);
            AutosaveTour();
        }
    };
    if (target.kind == NodeKind::Terrain) {
        const int source = target.terrainSource();
        auto choice = [&](const char* label, int id) {
            ImGui::BeginDisabled(!PlacementSourceAvailable(id));
            if (ImGui::RadioButton(label, source == id) &&
                m_placement.bindTerrain(target.id, id) == KnobEdit::Changed)
                AutosaveTour();
            ImGui::EndDisabled();
        };
        choice("Scene terrain", kSceneTerrain);
        choice("Analytic hills", -1);
        if (source >= 0 && source != kSceneTerrain)
            ImGui::Text("Terrain group #%d", source);
        const auto group = TerrainGroupOf(m_selected);
        if (group < uint32_t(kSceneTerrain))
            choice("Selected terrain group", int(group));
        if (!PlacementSourceAvailable(source))
            ImGui::TextWrapped("The bound terrain is missing. Choose another source.");
        else if (source >= 0)
            ImGui::TextWrapped("Scatter samples the painted heights.");
        if (target.terrainSource() >= 0 || target.terrainSource() != source)
            return;
    }
    const auto* type = PlacementType(target.kind);
    if (type && !type->knobs.empty()) {
        if (target.kind != NodeKind::RayWorld) {
            if (ImGui::Button("Expose controls..."))
                ImGui::OpenPopup("Layer controls");
            ImGui::SetItemTooltip("Choose parameters to keep available across node selections.");
            if (ImGui::BeginPopup("Layer controls")) {
                for (const auto& knob : type->knobs) {
                    bool exposed = target.exposes(knob.name);
                    if (ImGui::Checkbox(knob.label, &exposed) &&
                        m_placement.exposeKnob(target.id, knob.name, exposed)) {
                        SetTourDirty(true);
                        AutosaveTour();
                    }
                }
                ImGui::Separator();
                if (ImGui::Button("Done") || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
        }
        for (const auto& knob : type->knobs) {
            const attr::ScopedID knobId{knob.name};
            auto value = ReadKnob(target, knob.name);
            if (!value) {
                attr::Readonly(knob.label, "Invalid value");
                continue;
            }
            if (target.kind == NodeKind::RayWorld) {
                const auto shape = ReadKnobAs<int>(target, "representation");
                const std::string_view name(knob.name);
                if (name == "representation" || name == "band") {
                    if (name == "band" && shape == int(RayShape::Off))
                        continue;
                    const char* labels = name == "representation" ? "Off\0Bounds\0Isosurface\0"
                                                                  : "Lower\0Upper canopy\0";
                    if (attr::Enum(knob.label, &std::get<int>(*value), labels, knob.hint) &&
                        m_placement.editKnob(target.id, knob.name, *value) == KnobEdit::Changed)
                        AutosaveTour();
                    continue;
                }
                if (shape == int(RayShape::Off) ||
                    (name == "trim" && shape != int(RayShape::Bounds)))
                    continue;
            }
            control("changed", DrawKnob(knob, *value), [&](bool first) {
                return m_placement.editKnob(target.id, knob.name, *value, first) ==
                       KnobEdit::Changed;
            });
        }
        if (target.kind == NodeKind::AudioEmitter || target.kind == NodeKind::Soundscape) {
            const auto clip = GetAttrS(target, "sound");
            attr::LabelCell("Loop", "Sound asset");
            ImGui::SetNextItemWidth(-1.f);
            if (const auto picked = PickAsset("##loop", picker::Type::Sound, clip);
                picked && picked->value != clip &&
                m_placement.setAudioClip(target.id, picked->value)) {
                MarkPlacementDirty();
                SetTourDirty(true);
                AutosaveTour();
            }
            if (!tour::ValidPlacementSoundPath(clip))
                ImGui::TextWrapped("Select a sound.");
        }
        if (target.kind == NodeKind::RayWorld) {
            if (ReadKnobAs<int>(target, "representation") == int(RayShape::Isosurface)) {
                char bundle[65];
                std::snprintf(bundle, sizeof(bundle), "%s", GetAttrS(target, "bundle").c_str());
                attr::LabelCell("Samples",
                                "Project bundle stem. Use letters, digits and underscores.");
                ImGui::SetNextItemWidth(-1.f);
                const bool apply = ImGui::InputText(
                    "##bundle", bundle, sizeof(bundle), ImGuiInputTextFlags_EnterReturnsTrue);
                if (!ValidRayBundle(bundle))
                    ImGui::TextWrapped("Use letters, digits and underscores.");
                else {
                    if ((apply || ImGui::IsItemDeactivatedAfterEdit()) &&
                        m_placement.editRayBundle(target.id, bundle) == KnobEdit::Changed)
                        AutosaveTour();
                    ImGui::TextWrapped("bakes/%s.crowns", bundle);
                }
            }
            ImGui::TextWrapped("Rebuild hulls in Ray scene to publish these settings.");
        }
        if (target.kind != NodeKind::Layer && target.kind != NodeKind::Terrain)
            return;
    }

    // Specialized controls work on a copy. Inspecting a short record
    // must not write defaults to the graph or consume redo history.
    PNode n = target;
    auto& F = n.f;
    auto commit = [&](bool first) {
        if (n == target || m_placement.painting())
            return false;
        if (first)
            m_placement.pushUndo();
        target = n;
        MarkPlacementDirty();
        return true;
    };
    auto item = [&](const char* name) { control(name, ImGui::IsItemEdited(), commit); };
    auto clicked = [&]() {
        if (commit(true))
            AutosaveTour();
    };
    switch (n.kind) {
    case NodeKind::Mesh: {
        if (n.i.empty())
            n.i = {-1};
        int node = n.i[0];
        if (attr::IntBox("Scene node",
                         &node,
                         "The scene node whose glTF primitive is extracted at "
                         "compile"))
            n.i[0] = node;
        item("meshEdit");
        if (ImGui::Button("Use selected")) {
            n.i[0] = (m_selected == UINT32_MAX) ? -1 : (int)m_selected;
            clicked();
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
            n.i[0] = std::max(-1, source);
        }
        item("strokeEdit");
        ImGui::TextDisabled("Sources: %zu painted strokes. -1 = all.", m_surfaceStrokes.size());
        ImGui::TextWrapped("Each painted point becomes one instancing candidate. "
                           "Connect this domain to Layer; density, prototype and "
                           "spacing controls remain active. GPU scatter uses the same source.");
        break;
    }
    case NodeKind::Terrain: {
        int seed = n.i.empty() ? 1 : n.i.front();
        if (attr::IntBox("Noise seed", &seed, "Seed for analytic hills"))
            SetAttrI(n, "seed32", std::max(0, seed));
        item("hillSeedEdit");
        break;
    }
    case NodeKind::Prototypes: {
        if (F.size() < 2)
            F = {0, 35};
        bool rock = F[0] != 0.0f;
        if (attr::Check("Slope to rock", &rock, "Flip to the rock prototype above this slope"))
            F[0] = rock ? 1.0f : 0.0f;
        item("slopeEdit");
        attr::Float("Rock over deg", &F[1], 0.5f, 0.0f, 90.0f, "%.0f", "The slope threshold (deg)");
        item("thresholdEdit");
        const size_t rows = n.s.size();
        for (size_t r = 0; r < rows; ++r) {
            ImGui::PushID((int)r);
            char uri[256];
            std::snprintf(uri, sizeof(uri), "%s", n.s[r].c_str());
            if (attr::Text("URI",
                           uri,
                           sizeof(uri),
                           "Resolves to a scene mesh at runtime (first cluster "
                           "match wins)"))
                n.s[r] = uri;
            item("uriEdit");
            if (F.size() < 2 + 2 * (r + 1)) {
                ImGui::TextDisabled("Missing prototype parameters");
                ImGui::PopID();
                continue;
            }
            auto values = Float2{F[2 + 2 * r], F[3 + 2 * r]};
            auto apply = [&](bool first) {
                return m_placement.editPrototype(
                           target.id, PrototypeAction::Set, r, values, first) == KnobEdit::Changed;
            };
            control("weightEdit",
                    attr::Float("Weight",
                                &values[0],
                                .05f,
                                0,
                                100,
                                "%.2f",
                                "Relative probability of this prototype"),
                    apply);
            control(
                "radiusEdit",
                attr::Float(
                    "Radius", &values[1], .05f, .05f, 32, "%.2f", "Prototype spacing radius (m)"),
                apply);
            ImGui::BeginDisabled(rows <= 1);
            const bool remove = ImGui::Button("Remove row");
            ImGui::EndDisabled();
            ImGui::Separator();
            ImGui::PopID();
            if (remove && m_placement.editPrototype(target.id, PrototypeAction::Remove, r) ==
                              KnobEdit::Changed) {
                AutosaveTour();
                break;
            }
        }
        if (rows < kPrototypeRows && ImGui::Button("Add prototype") &&
            m_placement.editPrototype(target.id, PrototypeAction::Add) == KnobEdit::Changed)
            AutosaveTour();
        ImGui::TextDisabled("%zu of %zu prototypes", target.s.size(), kPrototypeRows);
        break;
    }
    case NodeKind::Layer: {
        if (n.s.empty())
            n.s = {"1234"};
        char seed[64];
        std::snprintf(seed, sizeof(seed), "%s", n.s[0].c_str());
        if (attr::Text("Seed",
                       seed,
                       sizeof(seed),
                       "Stable IDs derive from seed+tile+index: streaming order "
                       "never reshuffles"))
            n.s[0] = seed;
        item("layerSeedEdit");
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
    m_panelWindows.prepare("Placement Graph");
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
        const float width = ImGui::GetContentRegionAvail().x;
        const float right = ImGui::GetCursorScreenPos().x + width;
        const auto& style = ImGui::GetStyle();
        const auto beside = [&](const char* label, bool check = false) {
            const float pad = check ? ImGui::GetFrameHeight() + style.ItemInnerSpacing.x
                                    : 2 * style.FramePadding.x;
            if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x +
                    pad <=
                right)
                ImGui::SameLine();
        };
        ImGui::SetNextItemWidth(std::clamp(.24f * width, 90.f, 260.f));
        if (ImGui::BeginCombo("Graph", doc ? doc->name.c_str() : "-")) {
            for (const auto& [gid, g] : m_placement.graphs) {
                const bool sel = gid == m_placement.active;
                if (ImGui::Selectable((g.name + "##" + std::to_string(gid)).c_str(), sel)) {
                    m_placement.active = gid;
                    m_placement.selected = -1;
                    m_placement.selectedLink = -1;
                    m_placement.linkFrom = -1;
                    MarkPlacementDirty();
                }
            }
            ImGui::EndCombo();
        }
        beside("New");
        if (ImGui::Button("New")) {
            m_placement.pushUndo();
            m_placement.addGraph("");
            MarkPlacementDirty();
        }
        beside("Undo");
        if (ImGui::Button("Undo"))
            ToolHistory(false, Tool::Scatter);
        beside("Redo");
        if (ImGui::Button("Redo"))
            ToolHistory(true, Tool::Scatter);
        beside("Refresh");
        if (ImGui::Button("Refresh"))
            MarkPlacementDirty();
        beside("Audio...");
        if (ImGui::Button("Audio..."))
            ImGui::OpenPopup("Layer audio");
        if (ImGui::BeginPopup("Layer audio")) {
            static std::string feedback;
            auto& clip = m_assetPicker.clip;
            if (ImGui::IsWindowAppearing()) {
                feedback.clear();
                clip.clear();
            }
            ImGui::TextUnformatted("Layer instances");
            ImGui::SetNextItemWidth(316 + ImGui::GetStyle().ItemSpacing.x);
            if (const auto picked = PickAsset("##clip", picker::Type::Sound, clip)) {
                clip = picked->value;
                feedback.clear();
            }
            auto action = [&](const char* label, const char* op, const char* hint) {
                if (ImGui::Button(label, ImVec2(158, 0))) {
                    feedback.clear();
                    if (ChangePlacementAudio(op, clip, feedback))
                        feedback = std::string(label) + " done";
                }
                ImGui::SetItemTooltip("%s", hint);
            };
            ImGui::BeginDisabled(clip.empty());
            action("Point emitter", "point", "Pan each loop from its placement.");
            ImGui::SameLine();
            action("Soundscape", "bed", "Blend regions into one centred loop per clip.");
            ImGui::EndDisabled();
            if (!feedback.empty())
                ImGui::TextWrapped("%s", feedback.c_str());
            ImGui::EndPopup();
        }
        beside("Overlay", true);
        ImGui::Checkbox("Overlay", &m_placement.showOverlay);
        beside("Rejected", true);
        if (ImGui::Checkbox("Rejected", &m_placement.showRejected))
            MarkPlacementDirty();

        // History and graph switching can replace the entire node table.
        doc = m_placement.current();
        if (doc && std::any_of(doc->nodes.begin(), doc->nodes.end(), [](const auto& entry) {
                return entry.second.kind == NodeKind::Layer;
            })) {
            bool paint = m_tool == Tool::Scatter;
            if (ImGui::Checkbox("Paint", &paint))
                ActivateTool(paint ? Tool::Scatter : Tool::Select);
            ImGui::SetItemTooltip("Paint scatter density in the viewport or World Map.");
            beside("Erase", true);
            ImGui::Checkbox("Erase", &m_eraseScatter);
            beside("Brush...");
            if (ImGui::Button("Brush..."))
                ImGui::OpenPopup("Scatter brush");
            ImGui::SetNextWindowSizeConstraints({320, 0},
                                                {360, ImGui::GetMainViewport()->WorkSize.y * .84f});
            if (ImGui::BeginPopup("Scatter brush")) {
                DrawBrushPresetControls(true);
                ImGui::PushItemWidth(-ImGui::CalcTextSize("Strength").x - 16.f);
                constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
                ImGui::DragFloat(
                    "Radius", &m_scatterBrushRadius, .25f, .5f, 256.f, "%.1f m", clamp);
                ImGui::DragFloat(
                    "Strength", &m_scatterBrushStrength, .01f, .01f, 1.f, "%.2f", clamp);
                ImGui::DragFloat(
                    "Spacing", &m_scatterBrushSpacing, .01f, .05f, 2.f, "%.2f radius", clamp);
                ImGui::PopItemWidth();
                ImGui::EndPopup();
            }
            const auto it = m_placement.paintStamps.find(m_placement.active);
            const size_t count = it == m_placement.paintStamps.end() ? 0 : it->second.size();
            beside("Clear mask");
            ImGui::BeginDisabled(count == 0);
            if (ImGui::Button("Clear mask")) {
                m_placement.pushUndo();
                it->second.clear();
                MarkPlacementDirty();
                AutosaveTour();
            }
            ImGui::EndDisabled();
            beside("000000 stamps");
            ImGui::TextDisabled("%zu stamps", count);
        }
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
    if (pv.ok) {
        if (pv.compiled.hasLayer && m_tool == Tool::Scatter && !pv.compiled.usesPaintMask)
            ImGui::TextWrapped("Connect the ecotope mask to paint density.");
        else
            ImGui::TextDisabled("%s", pv.stats.c_str());
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, .45f, .4f, 1.f));
        ImGui::TextWrapped("%s", pv.error.c_str());
        ImGui::PopStyleColor();
    }
    if (!pv.compiled.warning.empty())
        ImGui::TextWrapped("%s", pv.compiled.warning.c_str());
    if (pv.ok && pv.compiled.hasLayer) {
        const auto& ids = pv.compiled.instrToNode;
        if (std::find(ids.begin(), ids.end(), pv.viewNode) == ids.end())
            pv.viewNode = -1;
        auto label = [&](int id) -> std::string {
            const auto* node = id < 0 ? nullptr : doc->find(uint32_t(id));
            if (!node)
                return "Final layer";
            std::string_view name = DisplayName(node->kind);
            if (name.starts_with("placement."))
                name.remove_prefix(10);
            return std::string(name) + " #" + std::to_string(id);
        };
        ImGui::SetNextItemWidth(std::min(225.f, .55f * ImGui::GetContentRegionAvail().x));
        if (ImGui::BeginCombo("Viewport preview", label(pv.viewNode).c_str())) {
            if (ImGui::Selectable("Final layer", pv.viewNode < 0))
                m_placement.setFieldView(-1);
            for (auto it = ids.begin(); it != ids.end(); ++it) {
                if (*it < 0 || !doc->find(uint32_t(*it)) ||
                    std::find(it + 1, ids.end(), *it) != ids.end())
                    continue;
                if (ImGui::Selectable(label(*it).c_str(), pv.viewNode == *it)) {
                    m_placement.setFieldView(*it);
                }
            }
            ImGui::EndCombo();
        }
        if (pv.viewNode >= 0) {
            const auto& layer = pv.compiled;
            const std::string source = [&]() -> std::string {
                switch (layer.domainKind) {
                case DomainKind::MeshSurface:
                    return "Mesh #" + std::to_string(layer.meshNode);
                case DomainKind::Heightfield:
                    if (layer.terrainBind == kSceneTerrain)
                        return "Scene terrain";
                    return layer.terrainBind == UINT32_MAX
                               ? "Analytic hills"
                               : "Terrain group #" + std::to_string(layer.terrainBind);
                case DomainKind::PointCloud:
                    return "Point cloud";
                default:
                    return "Grid";
                }
            }();
            ImGui::TextWrapped("%s / %s",
                               source.c_str(),
                               !m_placement.showOverlay
                                   ? "Turn on Overlay to see the field."
                                   : "Sampled values. Dark blue = 0, bright yellow = 1. "
                                     "Enable Rejected to include skipped samples.");
        }
    }

    // Leave space for graph editing in a short dock or with large UI fonts.
    const auto room = ImGui::GetContentRegionAvail();
    const float panelW = std::min(340.f, .38f * room.x);
    const float traceH = std::clamp(.36f * room.y, 82.f, 230.f);
    ImVec2 canvasSz(-panelW - ImGui::GetStyle().ItemSpacing.x, -traceH);
    ImGui::BeginChild("##pcanvas",
                      canvasSz,
                      true,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        auto toScreen = [&](ImVec2 p) {
            return ImVec2(origin.x + p.x + m_placement.pan[0], origin.y + p.y + m_placement.pan[1]);
        };
        // Pan: MMB drag anywhere; wheel = vertical pan.
        if (ImGui::IsWindowHovered() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
            m_placement.pan[0] += ImGui::GetIO().MouseDelta.x;
            m_placement.pan[1] += ImGui::GetIO().MouseDelta.y;
        }
        if (ImGui::IsWindowHovered()) {
            m_placement.pan[0] += ImGui::GetIO().MouseWheelH * 40.f;
            m_placement.pan[1] += ImGui::GetIO().MouseWheel * 40.f;
        }
        // Grid dots.
        {
            const ImVec2 sz = ImGui::GetWindowSize();
            for (float gx = fmodf(m_placement.pan[0], 28.0f); gx < sz.x; gx += 28.0f)
                for (float gy = fmodf(m_placement.pan[1], 28.0f); gy < sz.y; gy += 28.0f)
                    dl->AddCircleFilled(
                        ImVec2(origin.x + gx, origin.y + gy), 1.0f, IM_COL32(255, 255, 255, 22));
        }
        // Wires (under nodes).
        for (const auto& [lid, l] : doc->links) {
            const PNode* a = doc->find(l.from);
            const PNode* b = doc->find(l.to);
            if (!a || !b)
                continue;
            int ai = -1, bi = -1;
            const auto outs = NodeOutputs(a->kind);
            for (size_t k = 0; k < outs.size(); ++k)
                if (outs[k].name == l.fromPin)
                    ai = (int)k;
            const auto ins = NodeInputs(b->kind);
            for (size_t k = 0; k < ins.size(); ++k)
                if (ins[k].name == l.toPin)
                    bi = (int)k;
            if (ai < 0 || bi < 0)
                continue;
            ImVec2 sa = toScreen(PinPos(*a, false, (size_t)ai));
            ImVec2 sb = toScreen(PinPos(*b, true, (size_t)bi));
            PinType pt = PinType::Field;
            for (const PinDef& p : outs)
                if (p.name == l.fromPin)
                    pt = p.type;
            const bool sel = m_placement.selectedLink == (int)lid;
            WireCurve(
                dl, sa, sb, sel ? IM_COL32(255, 255, 120, 255) : PinColor(pt), sel ? 3.0f : 2.0f);
            // Click-select the wire.
            if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                m_placement.linkFrom < 0) {
                const float dx = std::max(40.0f, std::abs(sb.x - sa.x) * 0.5f);
                if (BezierDist(sa, ImVec2(sa.x + dx, sa.y), ImVec2(sb.x - dx, sb.y), sb, mouse) <
                    7.0f) {
                    m_placement.selectedLink = (int)lid;
                    m_placement.selected = -1;
                }
            }
        }
        std::optional<WireTargets> targets;
        if (m_placement.linkFrom >= 0)
            targets.emplace(*doc, uint32_t(m_placement.linkFrom), m_placement.linkFromPin);
        // Link-drag temp wire.
        if (m_placement.linkFrom >= 0) {
            const PNode* a = doc->find((uint32_t)m_placement.linkFrom);
            if (a) {
                const auto outs = NodeOutputs(a->kind);
                for (size_t k = 0; k < outs.size(); ++k)
                    if (outs[k].name == m_placement.linkFromPin)
                        WireCurve(dl,
                                  toScreen(PinPos(*a, false, k)),
                                  mouse,
                                  PinColor(outs[k].type),
                                  2.0f);
            }
        }
        // Nodes.
        for (auto& [nid, n] : doc->nodes) {
            const float h = NodeHeight(n);
            ImVec2 ns = toScreen(ImVec2(n.pos[0], n.pos[1]));
            // Reserve the edge strips for plugs. A full-size InvisibleButton
            // would consume presses on the inner half of each plug.
            ImGui::SetCursorScreenPos({ns.x + 8.f, ns.y});
            ImGui::InvisibleButton(("##node" + std::to_string(nid)).c_str(),
                                   ImVec2(kNodeW - 16.f, h));
            const bool hovered = ImGui::IsItemHovered();
            const bool active = ImGui::IsItemActive();
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                m_placement.selected = (int)nid;
                m_placement.selectedLink = -1;
            }
            if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left) &&
                m_placement.linkFrom < 0) {
                auto* storage = ImGui::GetStateStorage();
                const auto delta = ImGui::GetIO().MouseDelta;
                const bool first = !storage->GetBool(ImGui::GetItemID());
                if (m_placement.moveNode(nid, {n.pos[0] + delta.x, n.pos[1] + delta.y}, first) &&
                    first)
                    storage->SetBool(ImGui::GetItemID(), true);
            }
            // Canvas layout never changes the placement program or its tiles.
            if (ImGui::IsItemDeactivated() &&
                ImGui::GetStateStorage()->GetBool(ImGui::GetItemID())) {
                ImGui::GetStateStorage()->SetBool(ImGui::GetItemID(), false);
                AutosaveTour();
            }
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                m_placement.selected = (int)nid;
                ImGui::OpenPopup(("nodectx" + std::to_string(nid)).c_str());
            }
            const bool sel = m_placement.selected == (int)nid;
            // Body.
            dl->AddRectFilled(ns, ImVec2(ns.x + kNodeW, ns.y + h), IM_COL32(30, 32, 38, 245), 6.0f);
            dl->AddRectFilled(
                ns, ImVec2(ns.x + kNodeW, ns.y + kHeaderH), KindHeaderColor(n.kind), 6.0f);
            dl->AddRectFilled(ImVec2(ns.x, ns.y + kHeaderH - 6.0f),
                              ImVec2(ns.x + kNodeW, ns.y + kHeaderH),
                              KindHeaderColor(n.kind));
            dl->AddRect(ns,
                        ImVec2(ns.x + kNodeW, ns.y + h),
                        sel ? IM_COL32(255, 230, 120, 255) : IM_COL32(90, 95, 105, 255),
                        6.0f,
                        0,
                        sel ? 2.0f : 1.0f);
            dl->AddText(ImVec2(ns.x + 8.0f, ns.y + 5.0f),
                        IM_COL32(255, 255, 255, 255),
                        DisplayName(n.kind));
            char idbuf[16];
            std::snprintf(idbuf, sizeof(idbuf), "#%u", nid);
            dl->AddText(ImVec2(ns.x + kNodeW - 8.0f - ImGui::CalcTextSize(idbuf).x, ns.y + 5.0f),
                        IM_COL32(255, 255, 255, 160),
                        idbuf);
            // Pins (buttons after body so they win hits).
            const auto ins = NodeInputs(n.kind);
            const auto outs = NodeOutputs(n.kind);
            for (size_t k = 0; k < ins.size(); ++k) {
                ImVec2 pc = toScreen(PinPos(n, true, k));
                dl->AddCircleFilled(pc, 5.0f, PinColor(ins[k].type));
                dl->AddText(
                    ImVec2(pc.x + 9.0f, pc.y - 7.0f), IM_COL32(200, 200, 205, 255), ins[k].name);
                ImGui::SetCursorScreenPos(ImVec2(pc.x - 8.0f, pc.y - 8.0f));
                ImGui::InvisibleButton(
                    ("##pin" + std::to_string(nid) + "i" + std::to_string(k)).c_str(),
                    ImVec2(16, 16));
                if (!targets || m_placement.linkFrom < 0)
                    continue;
                using Hint = WireTargets::Hint;
                const auto hint = targets->hint(nid, ins[k]);
                const bool valid = hint == Hint::Connect || hint == Hint::Replace;
                if (valid)
                    dl->AddCircle(pc, 8.f, IM_COL32_WHITE, 12, 1.5f);
                // The source owns the active ID until release. Hit-test independently.
                if (!ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
                    !ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()))
                    continue;
                if (!valid && hint != Hint::Same) {
                    const auto red = IM_COL32(255, 135, 125, 255);
                    dl->AddLine({pc.x - 6, pc.y - 6}, {pc.x + 6, pc.y + 6}, red, 2.f);
                    dl->AddLine({pc.x + 6, pc.y - 6}, {pc.x - 6, pc.y + 6}, red, 2.f);
                }
                switch (hint) {
                case Hint::Connect:
                    ImGui::SetTooltip("Connect to %s", ins[k].name);
                    break;
                case Hint::Replace:
                    ImGui::SetTooltip("Replace the current %s wire", ins[k].name);
                    break;
                case Hint::Same:
                    ImGui::SetTooltip("Already connected");
                    break;
                case Hint::Cycle:
                    ImGui::SetTooltip("This connection would feed back into itself.");
                    break;
                case Hint::Terminal:
                    ImGui::SetTooltip("%s",
                                      ins[k].type == PinType::Instances
                                          ? "Audio needs instances from a Layer."
                                          : "Connect Accept directly to Layer density.");
                    break;
                case Hint::WrongType:
                    ImGui::SetTooltip("%s needs %s. This output supplies %s.",
                                      ins[k].name,
                                      PinTypeName(ins[k].type),
                                      targets->type ? PinTypeName(*targets->type) : "no value");
                    break;
                }
                if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    if (valid && !ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                        const auto result = m_placement.wire(nid,
                                                             ins[k].name,
                                                             uint32_t(m_placement.linkFrom),
                                                             m_placement.linkFromPin);
                        if (result == WireEdit::Changed)
                            AutosaveTour();
                        else
                            Log("Placement wiring unchanged. Check the graph and try again.");
                    }
                    m_placement.linkFrom = -1;
                }
            }
            for (size_t k = 0; k < outs.size(); ++k) {
                ImVec2 pc = toScreen(PinPos(n, false, k));
                dl->AddCircleFilled(pc, 5.0f, PinColor(outs[k].type));
                const float tw = ImGui::CalcTextSize(outs[k].name).x;
                dl->AddText(ImVec2(pc.x - 9.0f - tw, pc.y - 7.0f),
                            IM_COL32(200, 200, 205, 255),
                            outs[k].name);
                ImGui::SetCursorScreenPos(ImVec2(pc.x - 8.0f, pc.y - 8.0f));
                ImGui::InvisibleButton(
                    ("##pin" + std::to_string(nid) + "o" + std::to_string(k)).c_str(),
                    ImVec2(16, 16));
                if (ImGui::IsItemActivated()) {
                    m_placement.linkFrom = (int)nid;
                    m_placement.linkFromPin = outs[k].name;
                }
            }
            // Node context menu.
            if (ImGui::BeginPopup(("nodectx" + std::to_string(nid)).c_str())) {
                if (ImGui::MenuItem("Duplicate")) {
                    m_placement.pushUndo();
                    PNode copy = n;
                    copy.id = doc->allocId();
                    copy.pos[0] += 28.0f;
                    copy.pos[1] += 28.0f;
                    doc->nodes[copy.id] = copy;
                    m_placement.selected = (int)copy.id;
                    MarkPlacementDirty();
                }
                if (ImGui::MenuItem("Delete")) {
                    m_placement.pushUndo();
                    doc->removeNode(nid);
                    m_placement.selected = -1;
                    MarkPlacementDirty();
                    ImGui::EndPopup();
                    break; // removing nid invalidates the range iterator
                }
                ImGui::EndPopup();
            }
        }
        // An empty release cancels only after every input got a chance to take it.
        if (m_placement.linkFrom >= 0 &&
            (!ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsKeyPressed(ImGuiKey_Escape)))
            m_placement.linkFrom = -1;
        // Background context menu (add nodes).
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup) &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Right) && m_placement.linkFrom < 0) {
            // Only when not on a node: node ctx takes precedence via item
            // hover; check no node hovered.
            bool onNode = false;
            for (const auto& [nid, n] : doc->nodes) {
                ImVec2 ns = toScreen(ImVec2(n.pos[0], n.pos[1]));
                if (mouse.x >= ns.x && mouse.x <= ns.x + kNodeW && mouse.y >= ns.y &&
                    mouse.y <= ns.y + NodeHeight(n)) {
                    onNode = true;
                    break;
                }
            }
            if (!onNode)
                ImGui::OpenPopup("##pcanvasctx");
        }
        const auto& io = ImGui::GetIO();
        if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemActive() && !io.WantTextInput &&
            !io.KeyMods && m_placement.linkFrom < 0 && !m_placement.painting() &&
            ImGui::IsKeyPressed(ImGuiKey_Tab, false))
            ImGui::OpenPopup("##pcanvasctx");
        ImGui::SetNextWindowSizeConstraints({245, 0}, {420, 390});
        if (ImGui::BeginPopup("##pcanvasctx")) {
            auto& filter = m_placement.addNodeSearch;
            if (ImGui::IsWindowAppearing()) {
                filter[0] = 0;
                ImGui::SetKeyboardFocusHere();
            }
            ImGui::SetNextItemWidth(-1);
            const bool enter = ImGui::InputTextWithHint("##findNode",
                                                        "Search nodes or categories",
                                                        filter,
                                                        sizeof filter,
                                                        ImGuiInputTextFlags_EnterReturnsTrue);
            const char* lastCat = nullptr;
            for (int k = 0; k < int(NodeKind::Count); ++k) {
                const auto kind = NodeKind(k);
                std::string label = DisplayName(kind);
                if (label.starts_with("placement.")) {
                    label.erase(0, 10);
                    if (!label.empty() && label[0] >= 'a' && label[0] <= 'z')
                        label[0] = char(label[0] - 'a' + 'A');
                }
                if (kind == NodeKind::Mul)
                    label = "Multiply";
                else if (kind == NodeKind::EcotopeMask)
                    label = "Painted ecotope mask";
                else if (kind == NodeKind::PointCloud)
                    label = "Point cloud";
                if (!MatchesNodeSearch(kind, label, filter))
                    continue;
                const bool first = !lastCat;
                const char* cat = NodeKindCategory(kind);
                if (first || std::string_view(cat) != lastCat) {
                    if (!first)
                        ImGui::Separator();
                    ImGui::TextDisabled("%s", cat);
                    lastCat = cat;
                }
                ImGui::PushID(k);
                const bool add = ImGui::Selectable(label.c_str(), first && filter[0]);
                ImGui::PopID();
                if (add || (enter && first)) {
                    // The pointer can travel across the menu or scroll before selection.
                    const ImVec2 at = ImGui::GetMousePosOnOpeningCurrentPopup();
                    if (m_placement.placeNode(kind,
                                              {at.x - origin.x - m_placement.pan[0] - kNodeW * 0.5f,
                                               at.y - origin.y - m_placement.pan[1] - 20.f}))
                        AutosaveTour();
                    ImGui::CloseCurrentPopup();
                    break;
                }
            }
            if (!lastCat)
                ImGui::TextDisabled("No matching nodes");
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        // Delete key. Focus may sit anywhere in this window hierarchy:
        // toolbar controls (Graph combo, New/Undo/...) live in the PARENT
        // window, so a canvas-only focus check made Del dead after using
        // them. RootAndChild covers parent + canvas + panels; the
        // !IsAnyItemActive() guard still blocks text fields and drags.
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            !ImGui::IsAnyItemActive() &&
            (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace))) {
            if (m_placement.selectedLink >= 0) {
                const auto it = doc->links.find(uint32_t(m_placement.selectedLink));
                if (it != doc->links.end() &&
                    m_placement.wire(it->second.to, it->second.toPin) == WireEdit::Changed)
                    AutosaveTour();
                m_placement.selectedLink = -1;
            } else if (m_placement.selected >= 0) {
                m_placement.pushUndo();
                doc->removeNode((uint32_t)m_placement.selected);
                m_placement.selected = -1;
                MarkPlacementDirty();
                AutosaveTour();
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(origin.x + 8.0f, origin.y + 8.0f));
        ImGui::TextDisabled("drag pins to link - MMB/wheel: pan - Tab/RMB: add - Del: remove");
    }
    ImGui::EndChild();
    ImGui::SameLine();
    // Side panel: params + trace.
    ImGui::BeginChild("##ppanel", ImVec2(-1, -traceH), true);
    {
        if (std::any_of(doc->nodes.begin(),
                        doc->nodes.end(),
                        [](const auto& entry) { return !entry.second.controls.empty(); }) &&
            ImGui::CollapsingHeader("Layer controls", ImGuiTreeNodeFlags_DefaultOpen)) {
            const attr::ScopedID section{"layerControls"};
            const attr::ScopedID graphKey{std::to_string(m_placement.active).c_str()};
            for (const auto& [id, node] : doc->nodes) {
                if (node.controls.empty())
                    continue;
                const attr::ScopedID source{int(id)};
                const std::string label =
                    std::string(DisplayName(node.kind)) + " #" + std::to_string(id);
                if (ImGui::Selectable(label.c_str(), m_placement.selected == int(id))) {
                    m_placement.selected = int(id);
                    m_placement.selectedLink = -1;
                }
                ImGui::SetItemTooltip("Select the source node");
                for (const auto& name : node.controls) {
                    const auto* knob = PlacementType(node.kind)->findKnob(name);
                    if (!knob)
                        continue;
                    const attr::ScopedID item{name.c_str()};
                    auto value = ReadKnob(node, name);
                    if (value) {
                        auto* storage = ImGui::GetStateStorage();
                        const auto key = ImGui::GetID("drag");
                        const bool edit = DrawKnob(*knob, *value);
                        bool active = !ImGui::IsItemActivated() && storage->GetBool(key);
                        if (edit &&
                            m_placement.editKnob(id, name, *value, !active) == KnobEdit::Changed) {
                            active = true;
                            storage->SetBool(key, true);
                        }
                        if (active && !ImGui::IsItemActive()) {
                            storage->SetBool(key, false);
                            AutosaveTour();
                        }
                        PNode defaults;
                        defaults.kind = node.kind;
                        const auto initial = ReadKnob(defaults, name);
                        ImGui::BeginDisabled(!initial || value == initial);
                        if (ImGui::SmallButton("Reset") && initial &&
                            m_placement.editKnob(id, name, *initial) == KnobEdit::Changed)
                            AutosaveTour();
                        ImGui::EndDisabled();
                        ImGui::SetItemTooltip("Restore the node default");
                        ImGui::SameLine();
                    } else {
                        ImGui::TextWrapped("%s is unavailable for this source.", knob->label);
                    }
                    if (ImGui::SmallButton("Unpin")) {
                        if (m_placement.exposeKnob(id, name, false)) {
                            SetTourDirty(true);
                            AutosaveTour();
                        }
                        break; // removing the name invalidates the iterator
                    }
                }
            }
            ImGui::Separator();
        }
        if (m_placement.selected >= 0) {
            if (PNode* n = doc->find((uint32_t)m_placement.selected))
                DrawPlacementParams(*doc, *n);
            else
                m_placement.selected = -1;
        } else {
            const auto link = doc->links.find(uint32_t(m_placement.selectedLink));
            if (link == doc->links.end()) {
                ImGui::TextWrapped("Select a node to edit its parameters.");
                ImGui::TextWrapped("Select a field wire to insert a step.");
            } else {
                const auto& edge = link->second;
                const auto* src = doc->find(edge.from);
                const auto* dst = doc->find(edge.to);
                ImGui::TextWrapped("#%u.%s to #%u.%s",
                                   edge.from,
                                   edge.fromPin.c_str(),
                                   edge.to,
                                   edge.toPin.c_str());
                const auto* pin =
                    src ? PlacementType(src->kind)->findOutput(edge.fromPin.c_str()) : nullptr;
                if (pin && dst && pin->channel == dg::Channel::Field) {
                    if (src->kind == NodeKind::Accept) {
                        ImGui::TextWrapped("Select the density wire before Accept to add a mask.");
                    } else {
                        ImGui::SeparatorText("Insert on wire");
                        ImGui::BeginDisabled(m_placement.painting());
                        for (const auto& [label, kind] :
                             {std::pair{"Multiply by slope", NodeKind::Slope},
                              {"Remap", NodeKind::Remap},
                              {"Clamp to 0-1", NodeKind::Clamp},
                              {"Invert", NodeKind::Invert},
                              {"Power", NodeKind::Power},
                              {"Smoothstep", NodeKind::Smoothstep}}) {
                            if (!ImGui::Button(label, {-1, 0}))
                                continue;
                            if (m_placement.insertField(edge.id, kind)) {
                                MarkPlacementDirty();
                                AutosaveTour();
                            } else {
                                Log("Cannot insert on this wire. The original connection is "
                                    "intact.");
                            }
                            break;
                        }
                        ImGui::EndDisabled();
                    }
                }
                ImGui::TextDisabled("Delete disconnects a selected wire.");
            }
        }
    }
    ImGui::EndChild();
    // Bottom: trace + preview list.
    ImGui::BeginChild("##ptrace", ImVec2(-1, -1), true);
    {
        if (!pv.ok) {
            ImGui::TextDisabled("Fix the graph error to preview and trace instances.");
        } else if (!pv.compiled.hasLayer) {
            ImGui::TextWrapped(
                "Offline only. View > Ray scene combines outputs from every placement graph.");
            for (const auto& out : pv.compiled.rayOutputs)
                ImGui::Text("#%u  %s  %s  %.1f%%",
                            out.node,
                            DisplayName(out.source),
                            out.shape == RayShape::Isosurface ? "Isosurface" : "Bounds",
                            100.f * out.density);
        } else {
            ImGui::Text(
                "%zu accepted   %zu rejected shown", pv.accepted.size(), pv.rejected.size());
            if (ImGui::GetContentRegionAvail().x >
                ImGui::GetItemRectSize().x + 150.f + ImGui::CalcTextSize("Trace #   Clear trace").x)
                ImGui::SameLine();
            int traceIdx = pv.picked;
            ImGui::SetNextItemWidth(120.0f);
            if (ImGui::InputInt("Trace #", &traceIdx, 1, 10)) {
                if (traceIdx < 0)
                    pv.clearTrace();
                else
                    pv.pin(traceIdx);
            }
            if (!pv.rejected.empty()) {
                int skipped = pv.rejectedIndex();
                ImGui::SetNextItemWidth(120);
                if (ImGui::InputInt("Rejected #", &skipped, 1, 10)) {
                    if (skipped < 0)
                        pv.clearTrace();
                    else
                        pv.pinRejected(skipped);
                }
                ImGui::SetItemTooltip("Only sampled density rejections are listed here.");
            }
            if (pv.traceId) {
                if (ImGui::GetContentRegionAvail().x > 110)
                    ImGui::SameLine();
                if (ImGui::SmallButton("Clear trace"))
                    pv.clearTrace();
            }
            const int rejected = pv.rejectedIndex();
            const auto* point = rejected >= 0 ? &pv.rejected[size_t(rejected)] : pv.traced();
            if (point) {
                const auto& pp = *point;
                const char* domain = "Grid";
                switch (pv.compiled.domainKind) {
                case DomainKind::MeshSurface:
                    domain = "Mesh surface";
                    break;
                case DomainKind::Heightfield:
                    domain = "Terrain";
                    break;
                case DomainKind::PointCloud:
                    domain = "Point cloud";
                    break;
                default:
                    break;
                }
                ImGui::TextWrapped("%s / %s / tile (%d, %d, %d) / seed %llu / candidate %u",
                                   doc->name.c_str(),
                                   domain,
                                   pp.tile.x,
                                   pp.tile.y,
                                   pp.tile.z,
                                   static_cast<unsigned long long>(pv.compiled.seed),
                                   pp.candidate);
                char idb[96];
                std::snprintf(idb,
                              sizeof(idb),
                              "%08x %08x %08x %08x",
                              pp.id.w[0],
                              pp.id.w[1],
                              pp.id.w[2],
                              pp.id.w[3]);
                ImGui::TextWrapped(
                    "Position (%.2f, %.2f, %.2f) / ID %s", pp.p.x, pp.p.y, pp.p.z, idb);
                const auto values = pv.traceValues();
                const auto accept = pv.compiled.program.acceptIndex;
                if (rejected >= 0 || accept < values.size()) {
                    const float density =
                        rejected >= 0
                            ? pp.rejectedDensity
                            : QuantizeDensity(values[accept] * pv.compiled.config.densityScale);
                    ImGui::TextWrapped("%s / density %.6f / fixed threshold %.6f",
                                       rejected >= 0 ? "Rejected by density" : "Accepted",
                                       density,
                                       Random01(pp.id, RandomChannel::Density));
                }
                if (rejected < 0)
                    ImGui::Text("Prototype %u", pp.proto);
                if (!values.empty() &&
                    ImGui::BeginTable("##ptracevals",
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
                                m_placement.selected = enid;
                        ImGui::TableNextColumn();
                        ImGui::Text("%.4g", (double)values[vi]);
                    }
                    ImGui::EndTable();
                }
            } else {
                ImGui::TextDisabled(
                    pv.traceId ? "Pinned ID is outside the current samples. Enable Rejected "
                                 "or return to the original tile to check again."
                               : "Shift-click a Scatter dot or enter a Trace index.");
            }
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

// ---- viewport overlay -----------------------------------------------------------
void EditorApp::DrawPlacementOverlay(ImDrawList* dl) {
    PreviewCache& pv = m_placement.preview;
    if (!m_placement.showOverlay)
        return;
    CheckSurfaceBrushPlacementChanges();
    if (pv.useScatterCells && pv.scatter.limited && !m_placement.painting()) {
        const auto& eye = ActiveCam().pivot();
        const auto center = m_placement.scatterCenter({eye.x, eye.z});
        if (pv.scatter.focus != SceneScatterPreview::key(center))
            pv.dirty = true;
    }
    if (pv.dirty)
        RefreshPlacementPreview();
    if (!pv.ok)
        return;
    const bool fieldView = pv.prepareFieldView();
    const auto fieldColor = [](float value) {
        if (!std::isfinite(value))
            return IM_COL32(255, 0, 170, 255);
        const float t = std::clamp(value, 0.f, 1.f);
        return IM_COL32(int(38 + 217 * t), int(65 + 175 * t), int(170 - 120 * t), 255);
    };
    const auto origin = StageHost()->Pos;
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
            const auto uv = ProjectMarker(vpm, w);
            if (!uv)
                return false;
            out.x = origin.x + vp.rect.x + uv->x * float(vp.rect.w);
            out.y = origin.y + vp.rect.y + uv->y * float(vp.rect.h);
            return true;
        };
        dl->PushClipRect(ImVec2(origin.x + vp.rect.x, origin.y + vp.rect.y),
                         ImVec2(origin.x + vp.rect.x + vp.rect.w, origin.y + vp.rect.y + vp.rect.h),
                         true);
        // Rejected first (under), then accepted. Keep partially clipped
        // markers but avoid emitting quads entirely outside the viewport.
        auto dots = [&](const std::vector<PreviewPoint>& points,
                        uint32_t budget,
                        float radius,
                        auto color) {
            const MarkerSample sample{points.size(), budget};
            for (size_t index = 0; index < points.size(); ++index) {
                const auto& point = points[index];
                if (!sample.includes(point.id))
                    continue;
                ImVec2 s;
                if (!project(point.p, s) || s.x + radius <= origin.x + vp.rect.x ||
                    s.y + radius <= origin.y + vp.rect.y ||
                    s.x - radius >= origin.x + vp.rect.x + vp.rect.w ||
                    s.y - radius >= origin.y + vp.rect.y + vp.rect.h)
                    continue;
                dl->AddRectFilled(ImVec2(s.x - radius, s.y - radius),
                                  ImVec2(s.x + radius, s.y + radius),
                                  color(index));
            }
        };
        if (m_placement.showRejected)
            dots(pv.rejected, MarkerSample::Rejected, fieldView ? 2.f : 1.f, [&](size_t index) {
                return fieldView ? fieldColor(pv.rejectedField[index]) : IM_COL32(255, 70, 60, 140);
            });
        dots(pv.accepted, MarkerSample::Accepted, fieldView ? 2.f : 1.5f, [&](size_t index) {
            return fieldView ? fieldColor(pv.acceptedField[index])
                             : protoColor(pv.accepted[index].proto, 235);
        });
        // Scene paint follows the landscape. A flat box around one cached
        // preview cell would incorrectly imply a boundary for the brush.
        if (pv.domainKind == ::tour::DomainKind::Grid ||
            (pv.domainKind == ::tour::DomainKind::Heightfield &&
             pv.compiled.terrainBind != placement::kSceneTerrain)) {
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
        // Preserve the cross on a pinned point that now fails the density test.
        const int skipped = pv.rejectedIndex();
        if (const auto* point = skipped >= 0 ? &pv.rejected[size_t(skipped)] : pv.traced()) {
            ImVec2 s;
            if (project(point->p, s)) {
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

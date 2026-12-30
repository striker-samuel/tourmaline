// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Editor UI: menu bar, outliner (hierarchy), inspector (transform /
// material / flags), cook panel, console, viewport overlay.
//
// Every edit goes through the CRUD command stack (Do/Undo/Redo); drags
// coalesce into one command per gesture via m_pending.

#include "editor_app.h"
#include "editor_asset_browser_nav.h" // collection folders belong at root
#include "editor_asset_creation.h"
#include "editor_asset_dcc.h"     // DCC source link + export build stage
#include "editor_asset_inspect.h" // generic file/directory inspector
#include "editor_attr_ui.h"       // the attribute-widget stubs (attr::Bool/...)
#include "editor_brush_presets.h"
#include "editor_node_flags.h"
#include "editor_transform_trs.h"
#include "modal_bindings.h"
#include "ui/inspector/section_registry.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <unordered_map>

#include <glm/gtc/type_ptr.hpp>

#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/shape_asset.h>
#include <Engine/Profile/profile.h>

#include <Engine/Asset/spriteset.h>
#include <SDL3/SDL_filesystem.h> // SDL_GetBasePath (staged export scripts)
#include <SDL3/SDL_misc.h>       // SDL_OpenURL: launch the local asset history UI
#include <imgui.h>
#include <imgui_impl_vulkan.h> // ImGui_ImplVulkan_AddTexture (TextureThumb)
#include <imgui_internal.h>    // DockBuilder: initial workspace graph + user reset
#include <stb_image.h>         // stbi_load (AssetSidecarThumb; impl in editor_branding)

#include <ktx.h>

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shellapi.h> // ShellExecuteA (reveal-in-explorer)
#include <windows.h>
#endif

namespace editor {
EditorApp::InspectorPage EditorApp::ActiveInspectorPage() const {
    if (m_workspace == Workspace::World && m_world && m_materialFocus != UINT32_MAX)
        return InspectorPage::Material;
    if (!m_assetsSel.empty())
        return InspectorPage::Asset;
    if (m_worldSelected)
        return InspectorPage::World;
    if (m_nonDagSel.valid && m_nonDagSel.kind == NonDagKind::ExportSettings &&
        ExportProfile(m_nonDagSel.index))
        return InspectorPage::ExportSettings;
    if (m_world && m_selected < m_world->m_hierarchy.hierarchy.size())
        return InspectorPage::Node;
    return InspectorPage::Empty;
}

const char* EditorApp::InspectorNodeType(uint32_t node) const {
    const auto& scene = m_world->m_hierarchy;
    // Read the actual associations. A reference namespace or an artist's
    // display name cannot tell us whether this is a probe, mesh or light.
    if (FindCubemap(scene, node))
        return "Pinned cubemap probe";
    if (IsRefPlaceholder(node))
        return IsPrefabReference(ReferenceForNode(node)) ? "Prefab reference" : "Scene reference";
    if (const auto* light = FindNodeLight(node)) {
        if (light->type == tour::SceneLight::Type::Spot)
            return "Spot light";
        if (light->type == tour::SceneLight::Type::Directional)
            return node == FindSunNode() ? "Sun" : "Directional light";
        return "Point light";
    }
    if (FindCamera(scene, node))
        return "Camera";
    if (FindGiVolume(scene, node))
        return "GI volume";
    if (FindDecal(scene, node))
        return "Decal";
    if (FindAudioSource(scene, node))
        return "Audio source";
    if (FindAudioRoom(scene, node))
        return "Audio room";
    if (FindEnvVolume(scene, node))
        return "Environment volume";
    if (IsEnvNode(node))
        return "Environment";
    if (const auto group = TerrainGroupOf(node); group != UINT32_MAX)
        return node == group ? "Terrain" : "Terrain tile";
    if (FindMesh(scene, node))
        return "Mesh";
    return "Transform";
}

bool EditorApp::SetInspectorFlag(uint32_t node, EditVerb verb, bool enabled) {
    auto& scene = m_world->m_hierarchy;
    if (node >= scene.hierarchy.size())
        return false;
    EditCmd c{};
    c.node = node;
    c.verb = verb;
    if (verb == EditVerb::SetVisibility) {
        c.beforeFlag = m_isolateVisibility.authoredHidden(node, scene.hidden);
        c.afterFlag = !enabled;
    } else if (verb == EditVerb::SetStatic) {
        c.beforeFlag = node < scene.staticRoot.size() && scene.staticRoot[node] != 0;
        c.afterFlag = enabled;
    } else
        return false;
    if (c.beforeFlag != c.afterFlag)
        Do(std::move(c));
    return true;
}

bool EditorApp::SetInspectorChannels(uint32_t node, bool emit, uint32_t mask) {
    EditCmd c{};
    c.verb = EditVerb::SetLightAttr;
    c.node = node;
    c.lightAttr = emit ? "layerMask" : "receiverMask";
    c.number = double(mask);
    if (!ReadNodeLightAttr(
            node, c.lightAttr, c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText))
        return false;
    if (c.beforeNum != c.number)
        Do(std::move(c));
    return true;
}

void EditorApp::ReadLightChannels() {
    m_lightChannels = {};
    m_lightChannels[0] = "Default";
    m_lightNameError.clear();
    if (m_projectRoot.empty())
        return;
    std::ifstream input(std::filesystem::path(m_projectRoot) / "light_channels.ini");
    std::string row;
    while (std::getline(input, row)) {
        const auto sep = row.find('=');
        unsigned i = 0;
        if (sep == std::string::npos || sep == 0 || row.size() - sep > m_lightNameDraft[0].size())
            continue;
        const auto end = row.data() + sep;
        auto [p, ec] = std::from_chars(row.data(), end, i);
        if (ec == std::errc{} && p == end && i < m_lightChannels.size())
            m_lightChannels[i] = row.substr(sep + 1);
    }
}

void EditorApp::DrawInspectorChannels(uint32_t node, bool emit, uint32_t mask) {
    const attr::ScopedID id(emit ? "emit" : "receive");
    const uint32_t original = mask;
    uint32_t named = 0;
    for (unsigned i = 0; i < 32; ++i)
        if (!m_lightChannels[i].empty())
            named |= 1u << i;
    const char* heading = emit ? "Emit light channels" : "Receive light channels";
    char title[96];
    std::snprintf(title, sizeof(title), "%s   %d/32###channels", heading, int(std::popcount(mask)));
    if (!ImGui::CollapsingHeader(title, ImGuiTreeNodeFlags_DefaultOpen))
        return;
    ImGui::SetItemTooltip(
        "Direct lighting applies if a light and receiver share at least one channel.");
    if (ImGui::SmallButton("All"))
        mask = UINT32_MAX;
    ImGui::SameLine();
    if (ImGui::SmallButton("None"))
        mask = 0;
    ImGui::SameLine();
    if (ImGui::SmallButton("Named only"))
        mask = named;
    ImGui::SetItemTooltip("Enable all named channels and disable every unnamed slot.");
    if (!m_projectRoot.empty()) {
        if (ImGui::GetContentRegionAvail().x > ImGui::GetFontSize() * 14)
            ImGui::SameLine();
        if (ImGui::SmallButton("Names...")) {
            for (size_t i = 0; i < 32; ++i)
                std::snprintf(m_lightNameDraft[i].data(),
                              m_lightNameDraft[i].size(),
                              "%s",
                              m_lightChannels[i].c_str());
            m_lightNameError.clear();
            ImGui::OpenPopup("Project light channels");
        }
        if (ImGui::BeginPopup("Project light channels")) {
            ImGui::TextUnformatted("Project light channels");
            ImGui::TextDisabled("Clear a name to unlist its bit. Masks stay unchanged.");
            if (ImGui::BeginChild("names",
                                  ImVec2(ImGui::GetFontSize() * 24,
                                         ImGui::GetTextLineHeightWithSpacing() * 12))) {
                for (int i = 0; i < 32; ++i) {
                    ImGui::PushID(i);
                    ImGui::Text("%02d", i);
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(-1);
                    ImGui::InputText(
                        "##name", m_lightNameDraft[i].data(), m_lightNameDraft[i].size());
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
            if (ImGui::Button("Save names")) {
                auto names = m_lightChannels;
                std::set<std::string> unique;
                m_lightNameError.clear();
                for (size_t i = 0; i < names.size(); ++i) {
                    auto& s = names[i];
                    s = m_lightNameDraft[i].data();
                    s.erase(0, s.find_first_not_of(" \t"));
                    s.erase(s.find_last_not_of(" \t") + 1);
                    if (!s.empty() && (!unique.insert(s).second || s.find("##") != s.npos))
                        m_lightNameError = "Use unique names without double hashes.";
                }
                if (m_lightNameError.empty()) {
                    auto file = std::filesystem::path(m_projectRoot) / "light_channels.ini";
                    auto temp = file;
                    temp += ".tmp";
                    std::ofstream out(temp);
                    for (size_t i = 0; i < 32; ++i)
                        out << i << '=' << names[i] << '\n';
                    out.close();
                    std::error_code ec;
                    if (out)
                        std::filesystem::rename(temp, file, ec);
                    if (!out || ec)
                        m_lightNameError = "Cannot write project light_channels.ini";
                    else {
                        m_lightChannels = std::move(names);
                        ImGui::CloseCurrentPopup();
                    }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            if (!m_lightNameError.empty())
                ImGui::TextUnformatted(m_lightNameError.c_str());
            ImGui::EndPopup();
        }
    }
    auto drawBits = [&](uint32_t bits, bool names) {
        const float width = ImGui::GetContentRegionAvail().x;
        float cell = ImGui::GetFontSize() * (names ? 7.f : 3.8f);
        if (names)
            for (const auto& s : m_lightChannels)
                cell = std::max(cell,
                                ImGui::CalcTextSize(s.c_str()).x + ImGui::GetFrameHeight() + 16.f);
        const int cols = std::clamp(int(width / cell), 1, names ? 4 : 8);
        if (bits && ImGui::BeginTable(
                        names ? "named" : "numbered", cols, ImGuiTableFlags_SizingStretchSame)) {
            for (unsigned i = 0; i < 32; ++i) {
                const uint32_t bit = 1u << i;
                if (!(bits & bit))
                    continue;
                ImGui::TableNextColumn();
                ImGui::PushID(int(i));
                bool on = (mask & bit) != 0;
                const std::string label = names ? m_lightChannels[i] : std::to_string(i);
                if (ImGui::Checkbox(label.c_str(), &on))
                    mask ^= bit;
                ImGui::SetItemTooltip("%s, bit %u (%s)",
                                      names ? label.c_str() : "Unnamed",
                                      i,
                                      on ? "enabled" : "disabled");
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    };
    drawBits(named, true);
    if (named != UINT32_MAX) {
        char label[80];
        std::snprintf(label,
                      sizeof(label),
                      "Unnamed (%d enabled)###unnamed",
                      int(std::popcount(mask & ~named)));
        if (ImGui::TreeNode(label)) {
            drawBits(~named, false);
            ImGui::TreePop();
        }
    }
    if (mask != original)
        SetInspectorChannels(node, emit, mask);
}

void EditorApp::DrawInspector() {
    SetupDefaultCameras();
    const auto page = ActiveInspectorPage();
    // Material focus page: the Inspector is "traveling" in a material.
    if (page == InspectorPage::Material) {
        DrawMaterialFocusPage();
        return;
    }
    // Browser-selected ASSET page: a .material/.mesh click in the asset
    // browser inspects here (view parameters only; edits happen on
    // scenes — Unity-style). A .texture click opens the TEXTURE-ASSET
    // page: its import settings ARE the authoring (editable for LDR
    // sources; a KTX2 source pre-decided them — read-only).
    if (page == InspectorPage::Asset) {
        const auto kind = std::filesystem::is_directory(m_assetsSel)
                              ? BrowserInspectorKind::Generic
                              : ClassifyBrowserInspector(m_assetsSel);
        if (kind == BrowserInspectorKind::TextureSource)
            DrawImportableTexturePage();
        else if (kind == BrowserInspectorKind::Generic ||
                 kind == BrowserInspectorKind::AnimationClip)
            DrawAssetGenericPage();
        else
            DrawAssetReadonlyPage();
        return;
    }
    // World pseudo-node page (global render settings, not a scene node).
    if (page == InspectorPage::World) {
        DrawWorldPanel();
        return;
    }
    if (page == InspectorPage::ExportSettings) {
        DrawExportSettingsSection(m_nonDagSel.index);
        return;
    }
    if (page == InspectorPage::Empty) {
        ImGui::TextDisabled("Nothing selected.");
        return;
    }
    ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    const uint32_t node = m_selected;
    const attr::ScopedID nodeId{int(node)};
    // Highlight properties at their edit sites (local overrides win
    // over regex-wide rules). Transform edits are per-axis in the UI;
    // current history represents each transform gesture as one verb.
    std::unordered_map<std::string, int> provenance;
    std::array<plugs::FlagDelta, std::size(plugs::flags)> deltas{};
    auto mark = [&](const char* property, int kind) {
        if (kind == 1 || provenance.find(property) == provenance.end())
            provenance[property] = kind;
    };
    for (size_t i = 0; i < m_historyCursor && i < m_history.size(); ++i) {
        const EditCmd& cmd = m_history[i];
        if (cmd.node != node)
            continue;
        switch (cmd.verb) {
        case EditVerb::Translate:
        case EditVerb::Rotate:
        case EditVerb::Scale: {
            // The command stores the entire vector. Attribute provenance
            // must nevertheless identify only axes that actually changed.
            glm::vec3 beforeT, beforeR, beforeS;
            transform::ReadLocalTRS(cmd.beforeMat, beforeT, beforeR, beforeS);
            const glm::vec3 before = cmd.verb == EditVerb::Translate
                                         ? beforeT
                                         : (cmd.verb == EditVerb::Rotate ? beforeR : beforeS);
            const char* family =
                cmd.verb == EditVerb::Translate
                    ? "transform.translate."
                    : (cmd.verb == EditVerb::Rotate ? "transform.rotate." : "transform.scale.");
            for (int axis = 0; axis < 3; ++axis) {
                if (std::fabs(double(cmd.afterVec[axis] - before[axis])) <= 0.00001)
                    continue;
                const std::string plug = std::string(family) + "xyz"[axis];
                if (const auto* d = plugs::Find(plugs::NodeType::Transform, plug))
                    mark(d->label.data(), 1);
            }
            break;
        }
        case EditVerb::Rename:
            mark("Name", 1);
            break;
        case EditVerb::AssignMaterial:
            mark("Material", 1);
            break;
        default:
            for (size_t j = 0; j < deltas.size(); ++j)
                if (plugs::flags[j].edit == cmd.verb)
                    deltas[j].add(cmd);
            break;
        }
    }
    for (size_t j = 0; j < deltas.size(); ++j)
        if (deltas[j].changed())
            mark(plugs::flags[j].plug.label.data(), 1);
    const std::string nodeName = ::tour::getNodeName(scene, int(node));
    for (const auto& flag : plugs::flags)
        if (LastWideRuleFor(flag.rule, nodeName))
            mark(flag.plug.label.data(), 2);
    if (LastWideRuleFor(tour::OverrideAttr::Material, nodeName))
        mark("Material", 2);
    const attr::ScopedOverrideLabels highlightedProperties(&provenance);
    // Keep these local marks reachable even for nodes with large components.
    const bool enabled = !m_isolateVisibility.authoredHidden(node, scene.hidden);
    const bool fixed = node < scene.staticRoot.size() && scene.staticRoot[node] != 0;
    auto toggle =
        [&](const char* label, const char* property, EditVerb verb, bool value, const char* hint) {
            const auto marked = provenance.find(property);
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            if (ImGui::Checkbox(label, &value))
                SetInspectorFlag(node, verb, value);
            if (marked != provenance.end()) {
                const bool local = marked->second == 1;
                ImGui::GetWindowDrawList()->AddLine({pos.x, pos.y},
                                                    {pos.x, pos.y + ImGui::GetFrameHeight()},
                                                    local ? IM_COL32(255, 176, 59, 255)
                                                          : IM_COL32(116, 200, 245, 255),
                                                    3.f);
                ImGui::SetItemTooltip("%s\n%s", hint, local ? "Local override" : "Project rule");
            } else
                ImGui::SetItemTooltip("%s", hint);
        };
    toggle("Enabled",
           "Visibility",
           EditVerb::SetVisibility,
           enabled,
           "Show the node and its children when its parents are visible.");
    if (ImGui::GetContentRegionAvail().x > ImGui::GetFontSize() * 12)
        ImGui::SameLine(0, ImGui::GetFontSize());
    toggle("Static",
           "Static",
           EditVerb::SetStatic,
           fixed,
           "Freeze subtree transforms after the initial build.");
    if (enabled && !tour::IsVisibleNode(scene, int(node)))
        ImGui::TextDisabled(m_isolateVisibility.active() ? "Hidden in isolation"
                                                         : "Hidden by parent");
    if (!fixed && tour::IsStaticNode(scene, int(node)))
        ImGui::TextDisabled("Static through parent");
    if (provenance["Visibility"] == 1 && ImGui::SmallButton("Clear local visibility override"))
        ClearLocalOverrides(node, tour::OverrideAttr::Visibility);
    if (m_selection.size() > 1)
        ImGui::TextDisabled("multi-select: %zu nodes (primary #%u)", m_selection.size(), node);
    // NodeLinks breadcrumb from the root to the selected node.
    std::vector<uint32_t> ancestry;
    int current = int(node);
    for (size_t depth = 0;
         current >= 0 && size_t(current) < scene.hierarchy.size() && depth < scene.hierarchy.size();
         ++depth) {
        if (std::find(ancestry.begin(), ancestry.end(), uint32_t(current)) != ancestry.end())
            break; // corrupt/cyclic hierarchy must not hang the UI
        ancestry.push_back(uint32_t(current));
        current = scene.hierarchy[size_t(current)].parent;
    }
    std::reverse(ancestry.begin(), ancestry.end());
    for (size_t i = 0; i < ancestry.size(); ++i) {
        if (i)
            ImGui::SameLine(0.0f, 5.0f), ImGui::TextUnformatted(">"), ImGui::SameLine(0.0f, 5.0f);
        // Breadcrumbs show the authored scene name, not the internal
        // world-node index (which may differ after imports/creates).
        // Keep the index in the hover tooltip for diagnostics.
        const std::string ancestorName = ::tour::getNodeName(scene, int(ancestry[i]));
        ImGui::TextUnformatted(ancestorName.empty()
                                   ? ("Node #" + std::to_string(ancestry[i])).c_str()
                                   : ancestorName.c_str());
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Internal node ID: %u", ancestry[i]);
    }
    // Sub-object highlight state (selection only, never edited).
    if (m_selMode == SelMode::Face) {
        if (m_selFaceNode != UINT32_MAX && m_selFaceTri != UINT32_MAX)
            ImGui::Text("face: node %u tri %u (%.2f,%.2f,%.2f)",
                        m_selFaceNode,
                        m_selFaceTri,
                        m_selFacePos.x,
                        m_selFacePos.y,
                        m_selFacePos.z);
    } else if (m_selMode == SelMode::Vertex) {
        if (m_selVertNode != UINT32_MAX && m_selVertIdx != UINT32_MAX)
            ImGui::Text("vertex: node %u vert %u (%.2f,%.2f,%.2f)",
                        m_selVertNode,
                        m_selVertIdx,
                        m_selVertPos.x,
                        m_selVertPos.y,
                        m_selVertPos.z);
    }

    attr::LabelCell("Type", "Scene object type");
    ImGui::TextWrapped("%s", InspectorNodeType(node));

    // Name.
    {
        char buf[256];
        const std::string cur = ::tour::getNodeName(scene, int(node));
        std::snprintf(buf, sizeof(buf), "%s", cur.c_str());
        if (attr::Text("Name",
                       buf,
                       sizeof(buf),
                       "The node's display name (Enter commits the "
                       "undoable rename)")) {
            EditCmd c{};
            c.verb = EditVerb::Rename;
            c.node = node;
            c.afterText = buf;
            c.beforeText = cur;
            Do(c);
        }
    }

    // Transform (coalesced drags: one command per gesture). The
    // per-axis rows (attr::Vec3, expandable) AGGREGATE the item
    // state; the activation feeds TrackDrag, the finish edge closes
    // the gesture.
    {
        glm::vec3 t, r, s;
        ReadLocalTRS(node, t, r, s);
        float ts[3] = {t.x, t.y, t.z};
        float rs[3] = {r.x, r.y, r.z};
        float ss[3] = {s.x, s.y, s.z};
        const attr::Vec3Result tv =
            attr::Vec3("Translate", ts, 0.05f, "The node's local translation (m)");
        const bool tOwn =
            TrackDrag(EditVerb::Translate, node, scene.localTransform[node], tv.activated);
        if (tOwn && tv.edited)
            WriteLocalTRS(node, glm::vec3(ts[0], ts[1], ts[2]), r, s);
        if (tOwn && tv.finished) {
            m_pending.cmd.afterVec = glm::vec3(ts[0], ts[1], ts[2]);
            FinishDrag();
        }
        const attr::Vec3Result rv =
            attr::Vec3("Rotate", rs, 0.5f, "The node's local Euler rotation (degrees)");
        const bool rOwn =
            TrackDrag(EditVerb::Rotate, node, scene.localTransform[node], rv.activated);
        if (rOwn && rv.edited)
            WriteLocalTRS(node, t, glm::vec3(rs[0], rs[1], rs[2]), s);
        if (rOwn && rv.finished) {
            m_pending.cmd.afterVec = glm::vec3(rs[0], rs[1], rs[2]);
            FinishDrag();
        }
        const attr::Vec3Result sv =
            attr::Vec3("Scale", ss, 0.02f, "The node's local scale (uniform per axis)");
        const bool sOwn =
            TrackDrag(EditVerb::Scale, node, scene.localTransform[node], sv.activated);
        if (sOwn && sv.edited)
            WriteLocalTRS(node, t, r, glm::vec3(ss[0], ss[1], ss[2]));
        if (sOwn && sv.finished) {
            m_pending.cmd.afterVec = glm::vec3(ss[0], ss[1], ss[2]);
            FinishDrag();
        }
    }

    DrawInspectorChannels(node,
                          false,
                          node < scene.metadata.size() ? scene.metadata[node].lightLayerMask
                                                       : UINT32_MAX);

    // Cooked light on this node (KHR punctual, import or pak).
    if (glm::vec3 aimWs(0.0f); const ::tour::SceneLight* li = FindNodeLight(node, &aimWs)) {
        const attr::ScopedID lightId("light");
        ImGui::Separator();
        const char* tname = li->type == ::tour::SceneLight::Type::Directional ? "Directional (sun)"
                            : li->type == ::tour::SceneLight::Type::Spot      ? "Spot"
                                                                              : "Point";
        ImGui::Text("Light: %s '%s'", tname, li->name.c_str());
        DrawInspectorChannels(node, true, li->layerMask);
        if ((li->flags & ::tour::SceneLight::kSceneLightFlag_Static) != 0 && ImGui::IsItemHovered())
            ImGui::SetTooltip("STATIC: bake-only (excluded from runtime)");
        if (li->type != tour::SceneLight::Type::Directional)
            DrawLightViewControls();
        if (li->type == ::tour::SceneLight::Type::Spot && m_vpLayout != 2) {
            const bool lookingThrough = m_viewports[m_activeVp].boundNode == int(node);
            if (ImGui::Button(lookingThrough ? "Return to editor camera"
                                             : "Bind main camera to spot")) {
                m_viewports[m_activeVp].boundNode = lookingThrough ? -1 : int(node);
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Lock the active viewport to the spotlight's "
                    "position and emission axis. The outer cone defines the view angle. "
                    "Move or rotate the light with its transform gizmo.");
            ImGui::SameLine();
            ImGui::TextDisabled(lookingThrough ? "Bound" : "");
        }

        // ---- editable light properties (point/spot): SetLightAttr,
        // undoable, persisted as setLightAttr tour verbs so cooks replay
        // them. Sliders coalesce one command per drag (mattr pattern);
        // chips commit immediately. Every row rides the attr stubs. ----
        if (li->type != ::tour::SceneLight::Type::Directional) {
            const bool isSpot = li->type == ::tour::SceneLight::Type::Spot;
            auto beginLightDrag = [&](const char* attr) {
                if (m_pending.active &&
                    (m_pending.cmd.verb != EditVerb::SetLightAttr || m_pending.cmd.node != node ||
                     m_pending.cmd.lightAttr != attr))
                    FinalizePending();
                if (!m_pending.active) {
                    m_pending.active = true;
                    m_pending.cmd = EditCmd{};
                    m_pending.cmd.verb = EditVerb::SetLightAttr;
                    m_pending.cmd.node = node;
                    m_pending.cmd.lightAttr = attr;
                    ReadNodeLightAttr(node,
                                      attr,
                                      m_pending.cmd.beforeVec4,
                                      m_pending.cmd.beforeNum,
                                      m_pending.cmd.beforeFlag,
                                      m_pending.cmd.beforeText);
                }
            };
            auto endLightDrag = [&](const char* attr) {
                if (ImGui::IsItemDeactivatedAfterEdit() && m_pending.active &&
                    m_pending.cmd.verb == EditVerb::SetLightAttr && m_pending.cmd.node == node &&
                    m_pending.cmd.lightAttr == attr)
                    FinishDrag();
            };
            glm::vec3 lcol = li->color;
            {
                float col4[4] = {lcol.x, lcol.y, lcol.z, 1.0f};
                char hint[160];
                std::snprintf(hint,
                              sizeof(hint),
                              "Light color (live %.2f %.2f %.2f)",
                              lcol.x,
                              lcol.y,
                              lcol.z);
                if (attr::Color("Color", col4, hint)) {
                    beginLightDrag("color");
                    WriteNodeLightAttr(
                        node, "color", glm::vec4(col4[0], col4[1], col4[2], 1.0f), 0, false, {});
                    m_pending.cmd.vec4 = glm::vec4(col4[0], col4[1], col4[2], 1.0f);
                }
                endLightDrag("color");
            }
            float lint = li->intensity;
            if (attr::Float("Intensity",
                            &lint,
                            1.0f,
                            0.0f,
                            1e7f,
                            "%.1f",
                            isSpot ? "Spot intensity (cd), attenuated by range"
                                   : "Point intensity (cd), attenuated by range")) {
                beginLightDrag("intensity");
                WriteNodeLightAttr(node, "intensity", glm::vec4(0), lint, false, {});
                m_pending.cmd.number = lint;
            }
            endLightDrag("intensity");
            float lrange = li->range;
            if (attr::Float("Range",
                            &lrange,
                            0.1f,
                            0.0f,
                            500.0f,
                            "%.1f",
                            "Attenuation range in m (0 = infinite)")) {
                beginLightDrag("range");
                WriteNodeLightAttr(node, "range", glm::vec4(0), lrange, false, {});
                m_pending.cmd.number = lrange;
            }
            endLightDrag("range");
            if (isSpot) {
                float inner = glm::degrees(li->innerConeAngle);
                if (attr::Slider("Inner cone",
                                 &inner,
                                 0.0f,
                                 89.0f,
                                 "%.1f",
                                 "Inner cone angle (deg) — full intensity inside")) {
                    beginLightDrag("inner");
                    WriteNodeLightAttr(node, "inner", glm::vec4(0), inner, false, {});
                    m_pending.cmd.number = inner;
                }
                endLightDrag("inner");
                float outer = glm::degrees(li->outerConeAngle);
                if (attr::Slider("Outer cone",
                                 &outer,
                                 0.0f,
                                 89.0f,
                                 "%.1f",
                                 "Outer cone angle (deg) — the falloff edge")) {
                    beginLightDrag("outer");
                    WriteNodeLightAttr(node, "outer", glm::vec4(0), outer, false, {});
                    m_pending.cmd.number = outer;
                }
                endLightDrag("outer");
            }
            bool lstatic = (li->flags & ::tour::SceneLight::kSceneLightFlag_Static) != 0;
            if (attr::Bool("Static",
                           lstatic,
                           "STATIC — bake-only (excluded from the runtime "
                           "Forward+ set)")) {
                EditCmd c{};
                c.verb = EditVerb::SetLightAttr;
                c.node = node;
                c.lightAttr = "static";
                c.afterFlag = lstatic ? 0 : 1;
                ReadNodeLightAttr(
                    node, "static", c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText);
                Do(c);
            }
            // Cast-shadow participation: spots get one perspective tile,
            // points get six cube-face tiles - both ride the local-light
            // shadow atlas (spotshadow.h).
            if (isSpot || li->type == ::tour::SceneLight::Type::Point) {
                bool lshadow = (li->flags & ::tour::SceneLight::kSceneLightFlag_CastShadow) != 0;
                if (attr::Bool("Shadows",
                               lshadow,
                               isSpot ? "Spot shadow map participation"
                                      : "Point shadow map participation (six cube-face tiles)")) {
                    EditCmd c{};
                    c.verb = EditVerb::SetLightAttr;
                    c.node = node;
                    c.lightAttr = "shadow";
                    c.afterFlag = lshadow ? 0 : 1;
                    ReadNodeLightAttr(
                        node, "shadow", c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText);
                    Do(c);
                }
                const bool bounce = (li->flags & tour::SceneLight::kSceneLightFlag_DdgiBounce) != 0;
                if (attr::Bool("DDGI bounce",
                               bounce,
                               "Fixed local lamps only. Adds indirect light to live probes and "
                               "page bakes. Rebuild lighting after edits. Uses the steady, "
                               "unfiltered light colour and cone.")) {
                    EditCmd c{};
                    c.verb = EditVerb::SetLightAttr;
                    c.node = node;
                    c.lightAttr = "ddgiBounce";
                    c.beforeFlag = bounce;
                    c.afterFlag = !bounce;
                    Do(c);
                }
            }
            if (isSpot) {
                // Spot COOKIE (gobo): a .texture asset path (or image URI)
                // projected through the cone — the authored cookieUri the
                // light build resolves to the bindless index (empty = none).
                // Browse imports the picked image as a .texture beside the
                // asset tree in one click (see CreateTextureAsset).
                ImGui::SeparatorText("Cookie (spot gobo)");
                char cookieBuf[512] = {};
                std::snprintf(cookieBuf, sizeof(cookieBuf), "%s", li->cookieUri.c_str());
                attr::LabelCell("Cookie",
                                "The .texture (or image) projected through the cone "
                                "as a gobo. Empty = none. Unresolvable refs warn at "
                                "the light build and drop (the light renders "
                                "unmodified).");
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 92.0f);
                if (ImGui::InputText("##lightcookie",
                                     cookieBuf,
                                     sizeof(cookieBuf),
                                     ImGuiInputTextFlags_EnterReturnsTrue)) {
                    EditCmd c{};
                    c.verb = EditVerb::SetLightAttr;
                    c.node = node;
                    c.lightAttr = "cookie";
                    c.afterText = cookieBuf;
                    ReadNodeLightAttr(
                        node, "cookie", c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText);
                    ImportCookieTexture(cookieBuf);
                    Do(c);
                }
                ImGui::SameLine();
                if (ImGui::Button("Browse...")) {
                    std::string picked;
                    if (NativeOpenFile(picked, true) && !picked.empty()) {
                        // Full asset flow in one click: the picked image
                        // becomes a .texture (import settings wrap it from
                        // here on) and the cookie ref points at it.
                        const std::string tex = CreateTextureAsset(picked, m_assetsDir);
                        if (!tex.empty()) {
                            std::string rel = ProjectRelativePath(tex);
                            for (char& ch : rel)
                                if (ch == '\\')
                                    ch = '/';
                            EditCmd c{};
                            c.verb = EditVerb::SetLightAttr;
                            c.node = node;
                            c.lightAttr = "cookie";
                            c.afterText = rel.empty() ? tex : rel;
                            ReadNodeLightAttr(node,
                                              "cookie",
                                              c.beforeVec4,
                                              c.beforeNum,
                                              c.beforeFlag,
                                              c.beforeText);
                            ImportCookieTexture(c.afterText);
                            Do(c);
                        }
                    }
                }
                DrawFixtureCookie(node);
            }
            // Procedural light FUNCTION (points + spots): per-pixel intensity
            // modulation — flicker (candle-like time noise), pulse (sine
            // breathing), bands (moving diagonal bands across the cone;
            // points fall back to pulse). Speed scales time, scale is the
            // modulation depth (1 = dips to black). See light.hlsli.
            ImGui::SeparatorText("Light function (procedural)");
            {
                int fn = int(std::clamp(li->functionType, 0u, 3u));
                if (attr::Enum("Function",
                               &fn,
                               "none\0flicker\0pulse\0bands\0",
                               "Per-pixel intensity modulation (points fall "
                               "back to pulse)")) {
                    EditCmd c{};
                    c.verb = EditVerb::SetLightAttr;
                    c.node = node;
                    c.lightAttr = "function";
                    c.number = double(fn);
                    ReadNodeLightAttr(
                        node, "function", c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText);
                    Do(c);
                }
                float fnspeed = li->functionSpeed;
                if (attr::Float("Speed", &fnspeed, 0.01f, 0.01f, 10.0f, "%.2f", "Scales time")) {
                    beginLightDrag("functionSpeed");
                    WriteNodeLightAttr(node, "functionSpeed", glm::vec4(0), fnspeed, false, {});
                    m_pending.cmd.number = fnspeed;
                }
                endLightDrag("functionSpeed");
                float fnscale = li->functionScale;
                if (attr::Float("Depth",
                                &fnscale,
                                0.01f,
                                0.0f,
                                1.0f,
                                "%.2f",
                                "The modulation depth (1 = dips to "
                                "black)")) {
                    beginLightDrag("functionScale");
                    WriteNodeLightAttr(node, "functionScale", glm::vec4(0), fnscale, false, {});
                    m_pending.cmd.number = fnscale;
                }
                endLightDrag("functionScale");
            }
        }
    }

    // Authored GI volume on this node (GI volume inspector).
    // Components register their existing draw handlers in display order.
    InspectorSectionRegistry sections;
    sections.Register("gi-volume", [this](uint32_t n) { DrawGiVolumeSection(n); });
    sections.Register("trigger", [this](uint32_t n) { DrawTriggerVolumeSection(n); });
    sections.Register("physics", [this](uint32_t n) { DrawPhysicsBodySection(n); });
    sections.Register("cubemap", [this](uint32_t n) { DrawCubemapSection(n); });
    sections.Register("camera", [this](uint32_t n) { DrawCamSection(n); });
    sections.Register("audio", [this](uint32_t n) { DrawAudioSection(n); });
    sections.Register("audio-room", [this](uint32_t n) { DrawAudioRoomSection(n); });
    sections.DrawAll(node);
    // The scene's export config node (cook/export knobs).

    ImGui::SeparatorText("Node flags");
    for (const auto& flag : plugs::flags) {
        if (flag.edit == EditVerb::SetVisibility || flag.edit == EditVerb::SetStatic)
            continue;
        tour::plugs::Value local;
        if (!tour::plugs::Read(scene, node, flag.plug.path, local))
            continue;
        bool value = local.boolean;
        const bool lightmap = flag.edit == EditVerb::SetLightmap;
        const bool excluded = lightmap && node < scene.noLightmap.size() && scene.noLightmap[node];
        if (excluded)
            value = false;
        if (attr::Check(flag.plug.label.data(), &value, flag.help)) {
            EditCmd c{};
            c.verb = flag.edit;
            c.node = node;
            c.beforeFlag = local.boolean != flag.inverted;
            c.afterFlag = value != flag.inverted;
            Do(c);
        }
        if (lightmap) {
            const bool effective =
                tour::IsLightmapNode(scene, int(node)) && !tour::IsNoLightmapNode(scene, int(node));
            if (effective != value)
                ImGui::TextDisabled("Inherited bake setting: %s", effective ? "on" : "off");
        }
    }

    // Environment participation is a regular editor property like Static.
    {
        bool environment = IsEnvNode(node);
        if (attr::Check(
                "Environment node", &environment, "Use this node as an environment/IBL source")) {
            if (environment) {
                MarkEnvNode(node);
                m_envCurrent = node;
                ResolveSceneEnv();
            } else {
                UnmarkEnvNode(node);
            }
        }
        if (environment) {
            if (ImGui::SmallButton("Use as current IBL source")) {
                m_envCurrent = node;
                ResolveSceneEnv();
            }
        }
    }

    // Terrain authoring controls are separate from node flags.
    // Terrain group/tile: height paint controls (editor paint mode).
    if (const uint32_t group = TerrainGroupOf(node); group != UINT32_MAX) {
        ImGui::Separator();
        auto it = m_terrainGroups.find(group);
        if (it != m_terrainGroups.end()) {
            ImGui::Text("Terrain '%s'  (%ux%u tiles)",
                        ::tour::getNodeName(scene, int(group)).c_str(),
                        it->second.data.tilesX,
                        it->second.data.tilesZ);
            {
                char hm[96];
                std::snprintf(hm,
                              sizeof(hm),
                              "%u x %u samples, %.0f m, group #%u",
                              it->second.data.heights.width,
                              it->second.data.heights.height,
                              it->second.data.params.size,
                              group);
                attr::Readonly("Heightmap", hm);
            }
            bool paint = m_tool == Tool::Sculpt;
            if (attr::Check("Sculpt", &paint, "Use the brush on this terrain group"))
                ActivateTool(paint ? Tool::Sculpt : Tool::Select);
        }
    }

    // Scene reference block (placeholder nodes).
    DrawReferenceSection(node);
    // A material is an optional node component. Without one the
    // renderer uses its editor-default material, not a scene binding.
    const ::tour::MaterialRow* matRow = FindMaterial(scene, node);
    if (matRow) {
        const uint32_t curMat = matRow->material;
        const auto* bound = m_world->GetMaterial(curMat);
        if (attr::ComponentHeader(bound && bound->values.layerMaterials.w > 0 ? "Layered material"
                                                                              : "Material")) {
            EditCmd c{};
            c.verb = EditVerb::AssignMaterial;
            c.node = node;
            c.beforeMaterial = curMat;
            c.material = UINT32_MAX; // no binding; editor default
            Do(c);
        } else {
            std::string preview = "mat." + std::to_string(curMat);
            if (ImGui::BeginCombo("##mat", preview.c_str())) {
                const uint32_t count = uint32_t(m_world->materialLocations.size());
                for (uint32_t i = 0; i < count; ++i) {
                    const auto& loc = m_world->materialLocations[i];
                    std::string uri =
                        loc.cluster ? std::string(loc.cluster->GetMaterialUri(loc.handle).Str())
                                    : "";
                    if (auto* candidate = m_world->GetMaterial(i);
                        candidate && candidate->values.layerMaterials.w > 0)
                        uri = "Layered  " + uri;
                    char item[320];
                    std::snprintf(
                        item, sizeof(item), "%u: %s", i, uri.empty() ? "(unnamed)" : uri.c_str());
                    const bool sel = (i == curMat);
                    if (ImGui::Selectable(item, sel) && i != curMat) {
                        EditCmd c{};
                        c.verb = EditVerb::AssignMaterial;
                        c.node = node;
                        c.material = i;
                        c.beforeMaterial = curMat;
                        Do(c);
                        Log("Node " + std::to_string(node) + " -> material " + std::to_string(i));
                    }
                    if (sel)
                        ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            // Travel: open this material in the material editor page.
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit material >>")) {
                m_materialTrail.clear();
                m_materialFocus = curMat;
            }
            // 2D material preview + THE SHARED BODY (the consolidation:
            // this block used to carry its own preview + scalar/flags
            // copy — the same surface the Material tab and the focus
            // page render, from ONE function).
            DrawMaterialBody(curMat);
        }
    }
    // An absent material is not a component. The renderer still uses
    // the editor default; attach a real binding via Add component.
    ImGui::Separator();
    // Add component stays at the bottom. Only list missing
    // associations and reuse the existing undoable attach commands.
    ImGui::Spacing();
    if (ImGui::Button("Add component..."))
        ImGui::OpenPopup("##add_component_picker");
    if (ImGui::BeginPopup("##add_component_picker")) {
        ImGui::TextUnformatted("Add component");
        ImGui::Separator();
        static ImGuiTextFilter componentFilter;
        componentFilter.Draw("Search##component", 230.0f);
        struct ComponentChoice {
            const char* label;
            EditVerb verb;
            bool present;
        };
        const ComponentChoice choices[] = {
            {"Physics Body",
             EditVerb::AttachPhysicsBody,
             tour::FindPhysicsBody(scene, node) != nullptr},
            {"Trigger Volume",
             EditVerb::AttachTriggerVolume,
             tour::FindTriggerVolume(scene, node) != nullptr},
            {"GI Volume", EditVerb::AttachGiVolume, FindGiVolume(scene, node) != nullptr},
            {"Audio Room", EditVerb::AttachAudioRoom, tour::FindAudioRoom(scene, node) != nullptr},
        };
        bool any = false;
        for (const ComponentChoice& choice : choices) {
            if (choice.present || !componentFilter.PassFilter(choice.label))
                continue;
            any = true;
            if (ImGui::Selectable(choice.label)) {
                EditCmd cmd{};
                cmd.verb = choice.verb;
                cmd.node = node;
                Do(cmd);
                ImGui::CloseCurrentPopup();
                break;
            }
        }
        // Material binding is optional: absent means the editor's
        // default material. Add it through the component picker,
        // rather than silently assigning an arbitrary material.
        if (!FindMaterial(scene, node) && !m_world->materialLocations.empty() &&
            componentFilter.PassFilter("Material")) {
            any = true;
            if (ImGui::BeginMenu("Material")) {
                for (uint32_t mat = 0; mat < m_world->materialLocations.size(); ++mat) {
                    const auto& loc = m_world->materialLocations[mat];
                    const std::string uri =
                        loc.cluster ? std::string(loc.cluster->GetMaterialUri(loc.handle).Str())
                                    : "";
                    const std::string label = "mat." + std::to_string(mat) + " " + uri;
                    if (ImGui::MenuItem(label.c_str())) {
                        EditCmd c{};
                        c.verb = EditVerb::AssignMaterial;
                        c.node = node;
                        c.material = mat;
                        c.beforeMaterial = UINT32_MAX;
                        Do(c);
                        ImGui::CloseCurrentPopup();
                        break;
                    }
                }
                ImGui::EndMenu();
            }
        }
        if (!any)
            ImGui::TextDisabled("No available components");
        ImGui::EndPopup();
    }

    // NOTE: the active-viewport orbit camera used to live here; it moved
    // to the World panel ("Viewport camera"). Node pages show authored
    // state only — camera nodes get the lens section above instead.
}

void EditorApp::DrawCameraSection() {
    ImGui::Separator();
    ImGui::Text("Editor camera (viewport %d)", m_activeVp);
    if (m_viewports[m_activeVp].camIdx >= int(m_editorCams.size()))
        return;
    EditorCam& cam = m_editorCams[m_viewports[m_activeVp].camIdx];
    int type = int(cam.type);
    if (attr::Enum("Projection", &type, "Perspective\0Orthographic\0", "The lens projection")) {
        cam.type = EditorCam::Type(type);
        // Switching projection modes: give the ortho a sensible extent
        // from the current framing distance.
        if (cam.type == EditorCam::Type::Orthographic && cam.orthoHalfH < 0.1f)
            cam.orthoHalfH = std::max(cam.dist * 0.25f, 1.0f);
    }
    if (cam.type == EditorCam::Type::Perspective) {
        attr::Slider(
            "FOV", &cam.fovYDeg, 10.0f, 120.0f, "%.0f", "The vertical field of view (deg)");
    } else {
        attr::Float("Ortho half-height",
                    &cam.orthoHalfH,
                    0.25f,
                    0.1f,
                    5000.0f,
                    "%.1f",
                    "The orthographic vertical half-extent (m)");
    }
    attr::Float("Near clip", &cam.nearClip, 0.005f, 0.001f, 50.0f, "%.3f", "The near plane (m)");
    attr::Float("Far clip", &cam.farClip, 5.0f, 10.0f, 100000.0f, "%.0f", "The far plane (m)");
    if (cam.farClip <= cam.nearClip * 1.1f)
        cam.farClip = cam.nearClip * 1.1f + 10.0f;
}

} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include <algorithm>
#include <filesystem>
#include <imgui.h>
#include <span>

namespace editor {
void EditorApp::DrawOutliner() {
    // The scene graph. The old cooked-VFS/pak browsing tab is GONE:
    // paks run in the App (the editor is WYSIWYG authoring over source
    // assets); tools/pak_browser.py remains the standalone inspector.
    if (!m_fullPrefabParentSnapshot.empty()) {
        ImGui::TextWrapped("Prefab  %s",
                           std::filesystem::path(TourTarget()).filename().string().c_str());
        if (!TourDirty()) {
            if (ImGui::Button("Return to scene"))
                RequestReturnFromPrefab(false);
        } else {
            if (ImGui::Button("Save and return"))
                RequestReturnFromPrefab(true);
            ImGui::SameLine();
            if (ImGui::Button("Discard..."))
                ImGui::OpenPopup("Discard prefab edits?");
            if (ImGui::BeginPopupModal(
                    "Discard prefab edits?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                if (ImGui::Button("Discard and return")) {
                    ImGui::CloseCurrentPopup();
                    RequestReturnFromPrefab(false);
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
        }
        ImGui::Separator();
    }
    DrawSceneOutliner();
}

void EditorApp::ClearNonDagSelection() {
    m_nonDagSel = NonDagSel{};
    m_imageFocus = UINT32_MAX;
}

void EditorApp::SelectNonDag(NonDagKind kind, uint32_t index) {
    const bool material =
        kind == NonDagKind::Material && m_world && index < m_world->materialLocations.size();
    ClearSelection(material ? InspectorPage::Material : InspectorPage::Empty);
    m_nonDagSel.valid = true;
    m_nonDagSel.kind = kind;
    m_nonDagSel.index = index;
    if (material) {
        m_matEditorSel = index;
        if (m_materialFocus != index) {
            if (m_materialFocus != UINT32_MAX)
                m_materialTrail.push_back(m_materialFocus);
            m_materialFocus = index; // opens the material page
        }
    } else if (kind == NonDagKind::Image) {
        m_imageFocus = index; // Images-tab highlight (sticky)
    }
}

void EditorApp::CollectNonDagEntries(std::vector<NonDagEntry>& out) const {
    out.clear();
    // Future node sets: add a NonDagKind value + one block here; the
    // section rendering and picking below stay kind-driven.
    for (size_t i = 0; i < m_images.size(); ++i) {
        NonDagEntry e;
        e.kind = NonDagKind::Image;
        e.index = uint32_t(i);
        const std::string& name = m_images[i].name;
        std::string base = m_images[i].path;
        const size_t s = base.find_last_of("/\\");
        if (s != std::string::npos)
            base = base.substr(s + 1);
        e.label = "images:" + (name.empty() ? base : name);
        out.push_back(std::move(e));
    }
    if (m_world) {
        for (uint32_t i = 0; i < uint32_t(m_world->materialLocations.size()); ++i) {
            const auto& loc = m_world->materialLocations[i];
            if (!loc.cluster || !loc.handle.valid())
                continue;
            NonDagEntry e;
            e.kind = NonDagKind::Material;
            e.index = i;
            e.label = "materials:mat." + std::to_string(i) + " " +
                      std::string(loc.cluster->GetMaterialUri(loc.handle).Str());
            out.push_back(std::move(e));
        }
    }
}

void EditorApp::DrawNonDagSection() {
    SetupDefaultCameras();
    std::vector<NonDagEntry> entries;
    CollectNonDagEntries(entries);
    const bool filtering = m_filterBuf[0] != '\0';
    // Editor orbit cameras (virtual rows): click binds the ACTIVE
    // viewport (same as its chip combo). These are session view state,
    // never scene nodes — they don't select, don't cook, and stay out
    // of the shift-range order.
    auto drawEditorCamRow = [&](size_t ci) {
        const EditorCam& ec = m_editorCams[ci];
        const std::string label = "editor:" + ec.name;
        if (!filtering || NameMatches(label, m_filterBuf)) {
            ImGui::PushID(int(2000000 + ci));
            const bool active =
                m_viewports[m_activeVp].camIdx == int(ci) && m_viewports[m_activeVp].boundNode < 0;
            if (ImGui::Selectable(label.c_str(), active)) {
                m_viewports[m_activeVp].camIdx = int(ci);
                m_viewports[m_activeVp].boundNode = -1;
                Log("Viewport " + std::to_string(m_activeVp) + " orbit camera: '" + ec.name + "'.");
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Editor orbit camera (session view "
                                  "state, never cooked). Click binds the active "
                                  "viewport; orbit with Alt+LMB/MMB/RMB.");
            ImGui::PopID();
        }
    };
    auto drawEntry = [&](const NonDagEntry& e) {
        ImGui::PushID(int(e.kind));
        ImGui::PushID(int(e.index));
        const bool sel =
            m_nonDagSel.valid && m_nonDagSel.kind == e.kind && m_nonDagSel.index == e.index;
        if (ImGui::Selectable(e.label.c_str(), sel))
            SelectNonDag(e.kind, e.index);
        // Some sources live on network shares. Never stat every image in
        // the project just because this group is open.
        if (e.kind == NonDagKind::Image && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            const auto& path = m_images[e.index].path;
            std::error_code ec;
            const bool missing = !std::filesystem::exists(std::filesystem::path(path), ec);
            ImGui::SetTooltip("%s%s", missing ? "Missing image\n" : "", path.c_str());
        }
        ImGui::PopID();
        ImGui::PopID();
    };
    auto drawRows = [&](const auto& rows) {
        ImGuiListClipper clip;
        clip.Begin(int(rows.size()), ImGui::GetTextLineHeightWithSpacing());
        while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i)
                drawEntry(rows[i]);
    };
    if (filtering) {
        std::erase_if(entries, [&](const auto& e) { return !NameMatches(e.label, m_filterBuf); });
        drawRows(entries);
        for (size_t ci = 0; ci < m_editorCams.size(); ++ci)
            drawEditorCamRow(ci);
        return;
    }
    ImGui::PushID("nondag");
    const bool open = ImGui::TreeNodeEx("##root", ImGuiTreeNodeFlags_DefaultOpen, "Non-DAG");
    if (!open) {
        ImGui::PopID();
        return;
    }
    auto drawGroup = [&](const char* title, NonDagKind kind) {
        // CollectNonDagEntries appends one contiguous range per kind.
        const auto first = std::find_if(
            entries.begin(), entries.end(), [&](const auto& e) { return e.kind == kind; });
        const auto end =
            std::find_if(first, entries.end(), [&](const auto& e) { return e.kind != kind; });
        if (first == end)
            return;
        ImGui::PushID(title);
        if (ImGui::TreeNodeEx("##g", ImGuiTreeNodeFlags_DefaultOpen, "%s", title)) {
            drawRows(std::span<const NonDagEntry>(first, end));
            ImGui::TreePop();
        }
        ImGui::PopID();
    };
    drawGroup("Images", NonDagKind::Image);
    drawGroup("Materials", NonDagKind::Material);
    drawGroup("World dressing", NonDagKind::Terrain);
    ImGui::PushID("editorcams");
    const bool eopen = ImGui::TreeNodeEx("##g", ImGuiTreeNodeFlags_DefaultOpen, "Editor");
    if (eopen) {
        for (size_t ci = 0; ci < m_editorCams.size(); ++ci)
            drawEditorCamRow(ci);
        ImGui::TreePop();
    }
    ImGui::PopID();
    ImGui::TreePop();
    ImGui::PopID();
}

void EditorApp::DrawSceneOutliner() {
    if (!m_world)
        return;
    if (ImGui::BeginChild("##tree")) {
        const auto& scene = m_world->m_hierarchy;
        const bool filtering = m_filterBuf[0] != 0;
        if (m_outliner.update(scene,
                              m_world->gpuSceneTopologyRevision,
                              m_deletedNodes,
                              m_disabledRefRoots,
                              m_filterBuf,
                              m_revealNode))
            ImGui::SetScrollY(0);

        if (NameMatches(":World", m_filterBuf)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_CheckMark));
            if (ImGui::Selectable(":World", m_worldSelected))
                SelectWorldNode();
            ImGui::PopStyleColor();
        }
        // Scene settings stay visible beside World, even when the asset
        // groups are hidden. They have no transform, tree links or drag target.
        const auto& profiles = m_world->m_hierarchy.tables.exports;
        for (size_t i = 0; i < profiles.size(); ++i) {
            const auto& name = profiles[i].name;
            const auto label = name.find(':') == std::string::npos ? ":" + name : name;
            if (!NameMatches(label.c_str(), m_filterBuf))
                continue;
            const auto key = tour::kCreateExportRefBase | uint32_t(i);
            ImGui::PushID(int(key));
            if (ImGui::Selectable(label.c_str(),
                                  m_nonDagSel.valid &&
                                      m_nonDagSel.kind == NonDagKind::ExportSettings &&
                                      m_nonDagSel.index == key))
                SelectNonDag(NonDagKind::ExportSettings, key);
            ImGui::PopID();
        }
        if (m_showNonDag && !filtering)
            DrawNonDagSection();

        const auto& order = m_outliner.order;
        ImGuiListClipper clip;
        clip.Begin(int(order.size()), ImGui::GetTextLineHeightWithSpacing());
        if (m_revealNode != UINT32_MAX) {
            const auto it = std::find(order.begin(), order.end(), m_revealNode);
            if (it != order.end())
                clip.IncludeItemByIndex(int(it - order.begin()));
            else if (!m_outliner.searching())
                m_revealNode = UINT32_MAX;
        }
        while (clip.Step()) {
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i)
                DrawOutlinerNode(order[i], filtering);
        }
        if (filtering && m_showNonDag)
            DrawNonDagSection();
    }
    ImGui::EndChild();
}

void EditorApp::DrawOutlinerNode(uint32_t node, bool filtering) {
    const auto& scene = m_world->m_hierarchy;
    const auto& links = scene.hierarchy[node];
    const bool disabled = m_disabledRefRoots.contains(node);
    const bool leaf = links.firstChild < 0 || disabled;
    const bool selected = IsSelected(node);
    const float indent = filtering ? 0.f : float(links.level) * ImGui::GetStyle().IndentSpacing;
    ImGui::PushID(int(node));
    if (indent > 0)
        ImGui::Indent(indent);
    if (filtering) {
        ImGui::Selectable("##result", selected);
    } else {
        ImGuiTreeNodeFlags flags =
            ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick |
            ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_NoTreePushOnOpen;
        if (leaf)
            flags |= ImGuiTreeNodeFlags_Leaf;
        else {
            // ImGui writes to its sorted storage on every SetNextItemOpen.
            // Keep the default-closed rows out of that storage while scrolling.
            const bool desired = m_outliner.open(scene, node);
            if (ImGui::GetStateStorage()->GetBool(ImGui::GetID("##node")) != desired)
                ImGui::SetNextItemOpen(desired, ImGuiCond_Always);
        }
        if (selected)
            flags |= ImGuiTreeNodeFlags_Selected;
        const bool open = ImGui::TreeNodeEx("##node", flags);
        if (!leaf && ImGui::IsItemToggledOpen())
            m_outliner.setOpen(scene, node, open);
    }

    if (node == m_revealNode) {
        ImGui::SetScrollHereY(0.5f);
        m_revealNode = UINT32_MAX;
    }
    if (ImGui::IsItemClicked() && (filtering || !ImGui::IsItemToggledOpen())) {
        if (ImGui::GetIO().KeyShift)
            SelectRange(node);
        else if (ImGui::GetIO().KeyCtrl)
            ToggleSelection(node);
        else
            SetSelection(node);
    }
    std::string scratch;
    const auto name = OutlinerName(scene, node, scratch);
    if (ImGui::IsItemVisible()) {
        auto icon = [&] {
            if (FindMesh(scene, node))
                return IconType::Model;
            if (const auto* light = FindNodeLight(node))
                return light->type == tour::SceneLight::Type::Spot ? IconType::Spot
                                                                   : IconType::Light;
            if (FindCamera(scene, node))
                return IconType::Camera;
            if (FindGiVolume(scene, node))
                return IconType::GI;
            if (FindCubemap(scene, node))
                return IconType::Texture;
            if (IsEnvNode(node))
                return IconType::Env;
            if (IsRefPlaceholder(node))
                return m_referenceLayout.prefab(ReferenceForNode(node)) ? IconType::Prefab
                                                                        : IconType::Scene;
            return IconType::Count;
        }();
        const bool unloaded = !m_referenceLayout.unloaded.empty() && IsRefPlaceholder(node) &&
                              m_referenceLayout.unloaded.contains(ReferenceForNode(node));
        const bool dim = unloaded || disabled || !tour::IsVisibleNode(scene, int(node));
        const auto color = ImGui::GetColorU32(dim ? ImGuiCol_TextDisabled : ImGuiCol_Text);
        ImVec2 pos = ImGui::GetItemRectMin();
        const float side = ImGui::GetFontSize();
        pos.x += filtering ? ImGui::GetStyle().FramePadding.x : ImGui::GetTreeNodeToLabelSpacing();
        pos.y += (ImGui::GetItemRectSize().y - side) * .5f;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (icon != IconType::Count && m_icons[size_t(icon)].imgui) {
            dl->AddImage(m_icons[size_t(icon)].imgui,
                         pos,
                         {pos.x + side, pos.y + side},
                         {0, 0},
                         {1, 1},
                         IsLightTheme() || dim ? color : IM_COL32_WHITE);
            pos.x += side + ImGui::GetStyle().ItemInnerSpacing.x;
        }
        dl->AddText(pos, color, name.data(), name.data() + name.size());
        if (unloaded) {
            pos.x += ImGui::CalcTextSize(name.data(), name.data() + name.size()).x;
            dl->AddText(pos, color, "  (unloaded)");
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("%.*s%s",
                              int(name.size()),
                              name.data(),
                              unloaded   ? "\nReference unloaded in this session"
                              : disabled ? "\nReference disabled"
                              : dim      ? "\nHidden"
                                         : "");
    }
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload("EDITOR_NODE", &node, sizeof(node));
        ImGui::TextUnformatted(name.data(), name.data() + name.size());
        ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget()) {
        if (const auto* p = ImGui::AcceptDragDropPayload("EDITOR_NODE")) {
            const uint32_t src = *static_cast<const uint32_t*>(p->Data);
            if (tour::IsLiveSlot(scene, src) && src != node && !m_deletedNodes.contains(src)) {
                if (!ChangeHierarchy({src}, node))
                    Log("Cannot move this node under the drop target.");
            }
        }
        ImGui::EndDragDropTarget();
    }
    if (ImGui::BeginPopupContextItem("##nodeActions")) {
        const auto index = ReferenceForNode(node);
        if (IsPrefabReference(index)) {
            if (ImGui::MenuItem("Open prefab",
                                nullptr,
                                false,
                                m_fullPrefabParentSnapshot.empty() && !m_prefab.dirty))
                OpenReferencePrefab(index, true);
            if (ImGui::MenuItem("Open by the side"))
                OpenReferencePrefab(index, false);
            if (m_referenceLayout.prefab(index) && ImGui::MenuItem("Prefab overrides..."))
                ShowPrefabOverrides(index);
            if (ImGui::MenuItem("Import into Scene", nullptr, false, CanImportReference(index)))
                ImportSceneReference(index);
            ImGui::SetItemTooltip(
                "Keep this copy and its edits in the scene. Stop following the prefab.");
            ImGui::Separator();
        }
        if (index < m_references.size() && ImGui::BeginMenu("Reference")) {
            const bool unloaded = m_referenceLayout.unloaded.contains(index);
            ImGui::TextDisabled("%s", m_references[index].name.c_str());
            if (ImGui::MenuItem(unloaded ? "Load" : "Unload"))
                QueueReference(index, unloaded ? RefAction::Load : RefAction::Unload);
            if (!unloaded && ImGui::MenuItem("Reload"))
                QueueReference(index, RefAction::Reload);
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Select"))
            SetSelection(node);
        ImGui::EndPopup();
    }
    if (indent > 0)
        ImGui::Unindent(indent);
    ImGui::PopID();
}

// Whether `node` sits inside (or is the root of) a DISABLED reference
// subtree: the placeholder row stays, the tree does not.
bool EditorApp::InDisabledRefSubtree(uint32_t node) const {
    if (m_disabledRefRoots.empty() || !m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return false;
    // Walk ancestors (the placeholder itself counts as inside).
    for (uint32_t n = node; n < m_world->m_hierarchy.hierarchy.size();) {
        if (m_disabledRefRoots.contains(n))
            return true;
        const int p = m_world->m_hierarchy.hierarchy[n].parent;
        if (p < 0)
            return false;
        n = uint32_t(p);
    }
    return false;
}

} // namespace editor

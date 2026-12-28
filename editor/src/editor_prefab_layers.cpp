// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_change_ui.h"
#include "editor_prefab_files.h"
#include <Engine/App/world.h>
#include <Engine/Scene/scene.h>
#include <cfloat>
#include <filesystem>
#include <imgui.h>

namespace editor {
namespace fs = std::filesystem;
namespace {
std::string FileLabel(const std::string& path) {
    return fs::path(path).filename().string();
}
bool SameFile(const std::string& a, const std::string& b) {
    std::error_code ec;
    return !b.empty() && fs::equivalent(a, b, ec);
}
} // namespace

bool EditorApp::InspectPrefab(size_t index,
                              prefab::Layers& layers,
                              std::string& error,
                              tour::Doc* snapshot) {
    error.clear();
    layers = {};
    const auto* binding = m_referenceLayout.prefab(index);
    if (!m_world || index >= m_references.size() || m_referenceLayout.unloaded.contains(index) ||
        !binding || binding->layers.empty() || binding->nodeEnd <= binding->firstNode ||
        m_pendingReference || m_cookRunning || !m_pendingGltf.empty()) {
        error = "Select a loaded prefab and finish any pending load or cook.";
        return false;
    }
    const auto& sources = binding->layers;
    if (!prefab::CheckSources(sources, error))
        return false;
    for (const auto& source : sources) {
        if (ProjectRelativePath(source.path).empty() || SameFile(source.path, TourTarget())) {
            error = "The source must be a separate asset inside this project.";
            return false;
        }
        std::vector<std::string> warnings;
        if (!tour::LoadTour(source.path, layers.files.emplace_back(), error, &warnings))
            return false;
        if (!warnings.empty()) {
            error = "Resolve source warnings first. " + warnings.front();
            return false;
        }
    }
    tour::Doc local;
    auto& working = snapshot ? *snapshot : local;
    const auto count = m_references.size();
    if (!BuildTourDoc(working) || working.references.size() != count) {
        error = "Cannot snapshot the working scene. Save and reload references.";
        return false;
    }
    layers.collect(working, m_referenceLayout, *binding, working.references[index]);
    return true;
}

bool EditorApp::ChangePrefab(size_t index,
                             prefab::Action action,
                             const prefab::Selection& selected,
                             size_t layer,
                             std::string_view name,
                             std::string& error) {
    const bool variant = action == prefab::Action::Variant;
    const bool apply = action == prefab::Action::Apply;
    if ((!variant && selected.empty()) || (apply && !layer) || (!apply && layer) ||
        (variant && !prefab::validLabel(name))) {
        error =
            "Select overrides and a valid target. Use letters, digits, - or _ for a variant name.";
        return false;
    }
    if (m_prefab.dirty || !m_prefabRequestedPath.empty() || m_prefabRequestClose ||
        m_gameSession.Active() || m_playQueue.pending) {
        error = "Finish Play and save or close any open prefab edits first.";
        return false;
    }

    auto working = std::make_unique<tour::Doc>();
    prefab::Layers model;
    if (!InspectPrefab(index, model, error, working.get()))
        return false;
    const auto& sources = m_referenceLayout.prefab(index)->layers;
    if ((apply || variant) && !m_assetDb.IsOpen()) {
        error = "Open the project registry before publishing a prefab.";
        return false;
    }
    if (layer > sources.size()) {
        error = "The source layer is unavailable.";
        return false;
    }
    auto& ref = working->references[index];
    tour::Doc created;
    tour::Doc* output = nullptr;
    std::string path;
    if (apply) {
        output = &model.files[layer - 1];
        path = sources[layer - 1].path;
    } else if (variant) {
        if (ref.root || sources.size() >= tour::PrefabBinding::maxLayers) {
            error = "Create variants from placed instances below the layer limit.";
            return false;
        }
        const fs::path parent(sources.front().path);
        path = (parent.parent_path() / (std::string(name) + ".tour")).generic_string();
        std::error_code ec;
        std::string registered;
        if (ProjectRelativePath(path).empty() || fs::exists(path, ec) || ec ||
            fs::exists(path + ".meta", ec) || ec || m_assetDb.GuidForPath(path, registered)) {
            error = "Choose an unused project asset name.";
            return false;
        }
        auto& root = created.references.emplace_back();
        root.root = true;
        root.name = parent.stem().string();
        root.source = ProjectRelativePath(sources.front().path);
        if (!m_assetDb.GuidForPath(sources.front().path, root.guid) || root.guid.empty()) {
            error = "Register the source with the project before creating a variant.";
            return false;
        }
        output = &created;
    }
    if (!model.transfer(*working, selected, output, layer, error))
        return false;
    if (output && SameFile(path, m_prefab.path)) {
        error = "Open the project and close the destination prefab before publishing.";
        return false;
    }
    if (!QueueReference(index, RefAction::Layer)) {
        error = "Cannot rebind this prefab right now.";
        return false;
    }
    if (output) {
        if (!prefab::Publish(path, *output, sources, apply, error)) {
            m_pendingReference.reset();
            return false;
        }
        if (variant) {
            AdoptProjectAsset(path, "scene");
            ref.source = ProjectRelativePath(path);
            ref.guid.clear();
            if (!m_assetDb.GuidForPath(path, ref.guid) || ref.guid.empty()) {
                error = "Created " + FileLabel(path) +
                        " but project registration failed. The instance is unchanged.";
                m_pendingReference.reset();
                return false;
            }
        }
        uint64_t stamp{};
        prefab::FingerprintFile(path, stamp);
        NotifyAssetChanged(path, AssetUpdates::Kind::Asset, AssetUpdates::Source::Editor, stamp);
    }
    m_pendingReference->working = std::move(working);
    Log((variant ? "Created " + FileLabel(path)
         : apply ? "Applied overrides to " + FileLabel(path)
                 : "Reverted prefab overrides") +
        ". Save the parent scene to keep the instance changes.");
    return true;
}

void EditorApp::ShowPrefabOverrides(size_t index) {
    auto& p = m_prefabInspector;
    p = {};
    p.index = index;
    p.scene = m_tcpScene;
    p.focus = true;
    if (!InspectPrefab(index, p.layers, p.error))
        p.layers = {};
    p.revision = m_sceneChangeRevision;
    p.cursor = m_historyCursor;
    for (const auto& row : p.layers.rows)
        if (row.local)
            p.selected.insert(row.key);
}

std::string prefab::DisplayValue(const Command& c) {
    char text[128];
    auto triple = [&](auto v) {
        std::snprintf(text, sizeof(text), "%.3f  %.3f  %.3f", v.x, v.y, v.z);
        return std::string(text);
    };
    if (c.verb == Verb::SetTranslate || c.verb == Verb::SetRotate || c.verb == Verb::SetScale)
        return triple(c.vec);
    if (isAttribute(c.verb)) {
        const auto& a = c.text;
        if (a == "position" || a == "rotation" || a == "size" || a == "color")
            return triple(c.vec4);
        if (a == "tag")
            return c.name;
        if (a != "enabled" && a != "sensor" && a != "once" && a != "static" && a != "shadow") {
            std::snprintf(text, sizeof(text), "%.10g", c.number);
            return text;
        }
    }
    const bool invert = c.verb == Verb::SetIgnoreSdfBake || c.verb == Verb::SetNoLightmap ||
                        c.verb == Verb::SetVisibility;
    return c.flag != invert ? "On" : "Off";
}

void EditorApp::DrawPrefabOverrides() {
    auto& p = m_prefabInspector;
    if (p.index == SIZE_MAX)
        return;
    if (!m_world || p.scene != m_tcpScene || p.index >= m_references.size()) {
        p = {};
        return;
    }
    const auto index = p.index;
    const auto* binding = m_referenceLayout.prefab(index);
    if (!binding || binding->layers.empty()) {
        p = {};
        return;
    }
    const auto& sources = binding->layers;
    const auto& ref = m_references[index];
    auto label = [&](size_t layer) { return FileLabel(sources[layer - 1].path); };
    bool open = true;
    ImGui::SetNextWindowSizeConstraints({655, 325}, {FLT_MAX, FLT_MAX});
    ImGui::SetNextWindowSize({750, 520}, ImGuiCond_FirstUseEver);
    if (p.focus) {
        ImGui::SetNextWindowFocus();
        p.focus = false;
    }
    bool shown = ImGui::Begin("Prefab overrides", &open);
    if (shown) {
        const bool changed = p.revision != m_sceneChangeRevision || p.cursor != m_historyCursor;
        ImGui::Text("%s   /   %s", ref.name.c_str(), label(1).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Refresh"))
            ShowPrefabOverrides(index);
        if (changed)
            ImGui::TextColored(ui::changeColors.conflict,
                               "The scene changed. Refresh before editing.");
        if (!p.error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ui::changeColors.conflict);
            ImGui::TextWrapped("%s", p.error.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::BeginDisabled(changed || m_pendingReference.has_value() ||
                             p.layers.files.size() != sources.size());
        const auto count = p.layers.edits;
        const auto& rows = p.layers.rows;
        auto select = [&](uint32_t slot) {
            p.selected.clear();
            for (const auto& row : rows)
                if (row.local && (slot == UINT32_MAX || slot == row.key.node))
                    p.selected.insert(row.key);
        };
        ImGui::Text("%zu %s   /   %zu inherited",
                    count,
                    count == 1 ? "override" : "overrides",
                    rows.size() - count);
        ImGui::SameLine();
        if (ImGui::SmallButton("All"))
            select(UINT32_MAX);
        ImGui::SameLine();
        if (ImGui::SmallButton("None"))
            p.selected.clear();
        const int node = WorldToCluster(m_selected);
        const auto page = node >= 0 ? m_referenceLayout.liveNode(uint32_t(node)) : UINT32_MAX;
        ImGui::SameLine();
        ImGui::BeginDisabled(page < binding->firstNode || page >= binding->nodeEnd);
        if (ImGui::SmallButton("Selected node"))
            select(page - binding->firstNode + binding->firstLocalNode);
        ImGui::EndDisabled();
        const auto height = std::max(
            95.f, ImGui::GetContentRegionAvail().y - 4 * ImGui::GetFrameHeightWithSpacing());
        if (ImGui::BeginTable("##properties",
                              4,
                              ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg,
                              {0, height})) {
            ImGui::TableSetupColumn("Property");
            ImGui::TableSetupColumn("Source node");
            ImGui::TableSetupColumn("Instance");
            ImGui::TableSetupColumn("Inherited from");
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            ImGuiListClipper clip;
            clip.Begin(int(rows.size()));
            while (clip.Step())
                for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                    const auto& row = rows[i];
                    auto& key = row.key;
                    ImGui::PushID(i);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    std::string attr = prefab::field(key.verb);
                    if (!key.attribute.empty())
                        attr += " / " + key.attribute;
                    if (row.local) {
                        bool picked = p.selected.contains(key);
                        if (ImGui::Checkbox("##include", &picked)) {
                            if (picked)
                                p.selected.insert(key);
                            else
                                p.selected.erase(key);
                        }
                        ImGui::SameLine();
                        ui::PendingChange mark(true);
                        ImGui::TextUnformatted(mark.label(attr).c_str());
                    } else
                        ImGui::TextUnformatted(attr.c_str());
                    ImGui::TableNextColumn();
                    const auto local = binding->firstNode + key.node - binding->firstLocalNode;
                    const auto live = PageToWorld(m_referenceLayout.documentNode(local));
                    std::string nodeName = std::to_string(key.node);
                    if (live < m_world->m_hierarchy.hierarchy.size())
                        nodeName += "  " + tour::getNodeName(m_world->m_hierarchy, int(live));
                    if (ImGui::Selectable(nodeName.c_str()) && live != UINT32_MAX) {
                        SetSelection(live);
                        m_revealNode = live;
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", nodeName.c_str());
                    ImGui::TableNextColumn();
                    const auto value = prefab::DisplayValue(row.value);
                    if (row.local) {
                        ImGui::Text("  %s", value.c_str());
                        ui::PendingBar(true);
                    } else
                        ImGui::TextColored(ui::changeColors.inherited, "%s", value.c_str());
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", value.c_str());
                    ImGui::TableNextColumn();
                    if (row.inheritedFrom) {
                        const auto from = label(row.inheritedFrom);
                        ImGui::TextColored(ui::changeColors.inherited, "%s", from.c_str());
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip(
                                "%s\n%s",
                                from.c_str(),
                                prefab::DisplayValue(row.local ? row.inherited : row.value)
                                    .c_str());
                    } else
                        ImGui::TextDisabled("Imported");
                    ImGui::PopID();
                }
            ImGui::EndTable();
        }
        if (!count)
            ImGui::TextDisabled(
                "No local property overrides. A new variant can start with just the source.");
        else
            ImGui::Text("%zu selected   /   Placement and scene-only edits stay in this scene.",
                        p.selected.size());
        using A = prefab::Action;
        auto confirm = [&](A op) {
            p.confirm = op;
            ImGui::OpenPopup("Confirm prefab changes");
        };
        ImGui::SetNextItemWidth(220);
        if (ImGui::BeginCombo("##target", label(p.target).c_str())) {
            for (size_t n = 1; n <= sources.size(); ++n) {
                ImGui::PushID(int(n));
                if (ImGui::Selectable(label(n).c_str(), n == p.target))
                    p.target = n;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", sources[n - 1].path.c_str());
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(p.selected.empty());
        if (ImGui::Button("Apply to source"))
            confirm(A::Apply);
        ImGui::SameLine();
        if (ImGui::Button("Revert selected"))
            confirm(A::Revert);
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Open source"))
            RequestOpenPrefab(sources[p.target - 1].path);
        if (!ref.root) {
            ImGui::SetNextItemWidth(220);
            ImGui::InputTextWithHint("##variant", "New variant name", p.variant, sizeof(p.variant));
            ImGui::SameLine();
            ImGui::BeginDisabled(!prefab::validLabel(p.variant));
            if (ImGui::Button("Create variant"))
                confirm(A::Variant);
            ImGui::EndDisabled();
        }
        if (ImGui::BeginPopupModal(
                "Confirm prefab changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            const bool apply = p.confirm == A::Apply, variant = p.confirm == A::Variant;
            if (apply)
                ImGui::Text("Write %zu properties to %s for all its instances?",
                            p.selected.size(),
                            label(p.target).c_str());
            else if (variant)
                ImGui::Text("Create %s.tour with %zu overrides and relink only this instance?",
                            p.variant,
                            p.selected.size());
            else
                ImGui::Text("Discard %zu local properties and inherit their values?",
                            p.selected.size());
            ImGui::TextDisabled(
                "Reloading resets undo history. Save the parent scene after review.");
            if (ImGui::Button(apply ? "Apply" : variant ? "Create" : "Revert")) {
                ChangePrefab(
                    index, p.confirm, p.selected, apply ? p.target : 0, p.variant, p.error);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::EndDisabled();
    }
    ImGui::End();
    if (!open)
        p = {};
}
} // namespace editor

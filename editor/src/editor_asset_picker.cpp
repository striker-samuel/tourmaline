// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include <Engine/Placement/placement_audio_path.h>
#include <chrono>
#include <filesystem>
#include <imgui.h>

namespace editor {
namespace {
using picker::Item;
using picker::Type;

// Loose WAVs do not require a sidecar. Enumerate on demand off the UI
// thread, without touching the editor, the SQLite connection or the world.
std::vector<Item> soundFiles(std::string root) {
    namespace fs = std::filesystem;
    std::vector<Item> result;
    if (root.empty())
        return result;
    std::error_code ec;
    const auto project = fs::path(root);
    for (fs::recursive_directory_iterator
             it(project / "content", fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end;
         it.increment(ec)) {
        const auto& file = it->path();
        if (file.extension() != ".wav" || it->is_symlink(ec) || !it->is_regular_file(ec))
            continue;
        auto key = file.lexically_relative(project).generic_string();
        if (tour::ValidPlacementSoundPath(key))
            result.push_back({picker::nameOf(key), std::move(key), {}});
    }
    picker::sortItems(result);
    return result;
}

const char* typeName(Type type) {
    switch (type) {
    case Type::Sound:
        return "Sound";
    case Type::Texture:
        return "Texture";
    case Type::Layer:
        return "Base material";
    default:
        return "Material";
    }
}
} // namespace

std::string EditorApp::MaterialLabel(uint32_t slot) const {
    if (!m_world || slot >= m_world->materialLocations.size())
        return {};
    const auto& loc = m_world->materialLocations[slot];
    if (loc.cluster) {
        const auto key = picker::nameOf(loc.cluster->GetMaterialUri(loc.handle).Str());
        if (const auto it = m_assetIndex.nameByGuid.find(key); it != m_assetIndex.nameByGuid.end())
            return it->second;
        if (!key.empty() && !smvk::cache::IsValidAssetGuid(key))
            return key;
    }
    return "Material " + std::to_string(slot);
}

std::optional<picker::Item> EditorApp::PickAsset(const char* label,
                                                 Type type,
                                                 std::string_view current,
                                                 bool clear,
                                                 uint32_t selected,
                                                 uint32_t exclude) {
    const bool material = type == Type::Material || type == Type::Layer;
    std::string preview = material ? MaterialLabel(selected) : picker::nameOf(current);
    if (!material) {
        if (const auto it = m_assetIndex.nameByGuid.find(preview);
            it != m_assetIndex.nameByGuid.end())
            preview = it->second;
        else if (smvk::cache::IsValidAssetGuid(preview))
            preview = "Unavailable";
    }
    const auto rowHeight = ImGui::GetTextLineHeightWithSpacing();
    ImGui::SetNextWindowSizeConstraints(ImVec2(320, 0), ImVec2(650, rowHeight * 14));
    if (!ImGui::BeginCombo(
            label, preview.empty() ? "Select..." : preview.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (!material && ImGui::BeginDragDropTarget()) {
            const auto* payload = ImGui::AcceptDragDropPayload(
                type == Type::Sound ? "VT_ASSET_SOUND" : "VT_ASSET_TEXTURE");
            ImGui::EndDragDropTarget();
            if (payload && payload->DataSize > 1) {
                const std::string file(static_cast<const char*>(payload->Data),
                                       payload->DataSize - 1);
                const auto key = ProjectRelativePath(file);
                if (type == Type::Sound && tour::ValidPlacementSoundPath(key))
                    return Item{picker::nameOf(key), key, {}};
                if (type == Type::Texture && key.ends_with(".texture"))
                    return Item{picker::nameOf(file), file, {}};
            }
        }
        return {};
    }
    auto& browser = m_assetPicker;
    const bool open = ImGui::IsWindowAppearing();
    bool filter = open;
    if (open) {
        browser.rows.clear();
        browser.search[0] = 0;
        m_assetIndex.refresh(m_assetDb);
        if (material && m_world) {
            for (uint32_t slot = 0; slot < m_world->materialLocations.size(); ++slot) {
                if (slot == exclude)
                    continue;
                const auto* mat = m_world->GetMaterial(slot);
                if (!mat)
                    continue;
                const bool layered = mat->values.layerMaterials.w > 0;
                if (layered && type == Type::Layer)
                    continue;
                browser.rows.push_back({MaterialLabel(slot), {}, layered ? "Layered" : "", slot});
            }
            picker::sortItems(browser.rows);
        } else if (type == Type::Texture) {
            for (const auto& entry : m_assetIndex.textures)
                browser.rows.push_back({picker::nameOf(entry.name), entry.abs, {}});
            picker::sortItems(browser.rows);
        }
    }
    bool loading = false;
    if (type == Type::Sound) {
        using namespace std::chrono_literals;
        if (browser.scan.valid() && browser.scan.wait_for(0s) == std::future_status::ready) {
            auto result = browser.scan.get();
            if (browser.scanRoot == m_projectRoot) {
                browser.rows = std::move(result);
                filter = true;
            }
        }
        if (!browser.scan.valid() && (open || browser.scanRoot != m_projectRoot)) {
            browser.scanRoot = m_projectRoot;
            browser.scan = std::async(std::launch::async, soundFiles, m_projectRoot);
        }
        loading = browser.scan.valid();
    }
    ImGui::TextDisabled("%s", typeName(type));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    if (open)
        ImGui::SetKeyboardFocusHere();
    const bool enter = ImGui::InputTextWithHint("##find",
                                                "Search by name",
                                                browser.search,
                                                sizeof browser.search,
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    if (filter || ImGui::IsItemEdited()) {
        browser.matches.clear();
        for (size_t i = 0; i < browser.rows.size(); ++i) {
            const auto& row = browser.rows[i];
            if (picker::matches(row, browser.search))
                browser.matches.push_back(int(i));
        }
    }
    std::optional<Item> picked;
    if (clear && !browser.search[0] && ImGui::Selectable("None", preview.empty()))
        picked.emplace();
    if (loading)
        ImGui::TextDisabled("Finding sounds...");
    else if (browser.matches.empty())
        ImGui::TextDisabled(browser.search[0] ? "No matches" : "No compatible assets");
    if (enter && !browser.matches.empty())
        picked = browser.rows[browser.matches.front()];
    // A scrollable child keeps the search box in view for large collections.
    const auto height = rowHeight * float(std::clamp<size_t>(browser.matches.size(), 1, 9));
    if (!browser.matches.empty()) {
        if (ImGui::BeginChild("##results",
                              ImVec2(-1, height),
                              ImGuiChildFlags_None,
                              ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
            if (filter)
                ImGui::SetScrollY(0);
            ImGuiListClipper clip;
            clip.Begin(int(browser.matches.size()), rowHeight);
            while (clip.Step()) {
                for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                    const auto& row = browser.rows[browser.matches[i]];
                    const bool active = material ? selected == row.slot : current == row.value;
                    ImGui::PushID(browser.matches[i]);
                    if (ImGui::Selectable(
                            "##asset", active, 0, ImVec2(0, ImGui::GetTextLineHeight())))
                        picked = row;
                    const auto pos = ImGui::GetItemRectMin();
                    const auto end = ImGui::GetItemRectMax();
                    const float right = end.x - ImGui::CalcTextSize(row.context.c_str()).x - 6;
                    auto* draw = ImGui::GetWindowDrawList();
                    if (right > pos.x + 10) {
                        draw->PushClipRect(pos, ImVec2(right - 3, end.y), true);
                        draw->AddText(ImVec2(pos.x + 5, pos.y + 2),
                                      ImGui::GetColorU32(ImGuiCol_Text),
                                      row.name.c_str());
                        draw->PopClipRect();
                    }
                    draw->AddText(ImVec2(right, pos.y + 2),
                                  ImGui::GetColorU32(ImGuiCol_TextDisabled),
                                  row.context.c_str());
                    ImGui::SetItemTooltip("%s", row.name.c_str());
                    ImGui::PopID();
                }
            }
        }
        ImGui::EndChild();
        if (picked)
            ImGui::CloseCurrentPopup();
    }
    ImGui::EndCombo();
    return picked;
}
} // namespace editor

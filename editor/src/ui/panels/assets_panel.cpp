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
#include "editor_change_ui.h"
#include "editor_tcp_names.h"
#include "modal_bindings.h"
#include "ui/dialogs/system_modal.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include <glm/gtc/type_ptr.hpp>

#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/shape_asset.h>
#include <Engine/Profile/profile.h>
#include <source_import/source_formats.h>

#include <Engine/Asset/spriteset.h>
#include <SDL3/SDL_filesystem.h> // SDL_GetBasePath (staged export scripts)
#include <SDL3/SDL_misc.h>       // SDL_OpenURL: launch the local asset history UI
#include <imgui.h>
#include <imgui_impl_vulkan.h> // ImGui_ImplVulkan_AddTexture (TextureThumb)
#include <imgui_internal.h>    // DockBuilder: initial workspace graph + user reset
#include <stb_image.h>         // stbi_load (AssetSidecarThumb; impl in editor_branding)

#include <ktx.h>

#include <cmath>
#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shellapi.h> // ShellExecuteA (reveal-in-explorer)
#include <windows.h>
#endif

namespace editor {
namespace {
enum class AssetGlyph { Parent, Create, Refresh, History, More, Collapse };

bool AssetIconButton(const char* id, AssetGlyph glyph, float size, const char* tip) {
    const bool clicked = ImGui::Button(id, {size, size});
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", tip);
    if (!ImGui::IsItemVisible())
        return clicked;
    // Keep the glyphs independent of the desktop font and use the button's
    // current alpha, including the disabled state at the project root.
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const auto a = ImGui::GetItemRectMin();
    const ImVec2 center{a.x + size * .5f, a.y + size * .5f};
    const auto c = ImGui::GetColorU32(ImGuiCol_Text);
    const float stroke = std::max(1.5f, size * .068f);
    const float r = size * .24f;
    const auto p = [&](float x, float y) { return ImVec2{center.x + x * r, center.y + y * r}; };
    switch (glyph) {
    case AssetGlyph::Parent:
        dl->AddLine(p(0, 1), p(0, -1), c, stroke);
        dl->AddLine(p(-.86f, -.1f), p(0, -1), c, stroke);
        dl->AddLine(p(.86f, -.1f), p(0, -1), c, stroke);
        break;
    case AssetGlyph::Create:
        dl->AddLine(p(-1, 0), p(1, 0), c, stroke);
        dl->AddLine(p(0, -1), p(0, 1), c, stroke);
        break;
    case AssetGlyph::History:
        dl->AddCircle(center, r, c, 20, stroke);
        dl->AddLine(p(0, -.62f), center, c, stroke);
        dl->AddLine(center, p(.5f, .29f), c, stroke);
        break;
    case AssetGlyph::More:
        for (int i = -1; i <= 1; ++i)
            dl->AddCircleFilled(p(float(i), 0), r * .24f, c, 8);
        break;
    case AssetGlyph::Collapse:
        dl->AddLine(p(-.8f, -.8f), p(.8f, .8f), c, stroke);
        dl->AddLine(p(-.8f, .8f), p(.8f, -.8f), c, stroke);
        break;
    case AssetGlyph::Refresh:
        constexpr float pi = 3.14159265f;
        for (int half = 0; half < 2; ++half) {
            const float start = half * pi + .25f, finish = start + pi - .50f;
            dl->PathArcTo(center, r, start, finish, 12);
            dl->PathStroke(c, 0, stroke);
            const float x = std::cos(finish), y = std::sin(finish);
            dl->AddTriangleFilled(p(x, y),
                                  p(x * 1.35f + .55f * y, y * 1.35f - .55f * x),
                                  p(x * .65f + .55f * y, y * .65f - .55f * x),
                                  c);
        }
        break;
    }
    return clicked;
}

// Resolve visible rows by identity only while the popup is open. An old
// notification follows a renamed asset and never replays an old document.
std::string DrawAssetChanges(const AssetUpdates& updates, smvk::cache::AssetDatabase& db) {
    std::string chosen;
    const auto count = int(updates.size());
    const auto line = ImGui::GetTextLineHeightWithSpacing();
    ImGui::SetNextWindowSize({std::min(560.f, ImGui::GetMainViewport()->WorkSize.x * .9f), 0});
    if (!ImGui::BeginPopup("##asset_changes"))
        return {};
    ImGui::SeparatorText("Recent project changes");
    if (!count) {
        ImGui::TextDisabled("No asset changes in this session.");
    } else if (ImGui::BeginTable("##recent",
                                 4,
                                 ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                     ImGuiTableFlags_SizingStretchProp |
                                     ImGuiTableFlags_NoSavedSettings,
                                 {0, line * float(std::min(count, 10) + 2)})) {
        ImGui::TableSetupColumn("Event", ImGuiTableColumnFlags_WidthFixed, line * 3);
        ImGui::TableSetupColumn("From", ImGuiTableColumnFlags_WidthFixed, line * 8);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, line * 4);
        ImGui::TableSetupColumn("Asset", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        ImGuiListClipper clip;
        clip.Begin(count);
        while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                const auto event = updates.newest(size_t(i));
                const auto id = std::to_string(event.next);
                std::string path;
                const bool known = db.PathForGuid(event.guid.data(), path) && !path.empty() &&
                                   !HideAssetBrowserFile(path);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(!known);
                if (ImGui::Selectable(id.c_str(), false, ImGuiSelectableFlags_SpanAllColumns))
                    chosen = path;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        "Open latest saved asset\n%s\n%s", path.c_str(), event.guid.data());
                ImGui::TableNextColumn();
                if (event.session) {
                    ImGui::TextUnformatted(tcp::sessionName(event.session).c_str());
                    ImGui::SetItemTooltip("%s", event.source);
                } else
                    ImGui::TextUnformatted(event.source);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(event.kind);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(known
                                           ? std::filesystem::path(path).filename().string().c_str()
                                           : "Unavailable");
                ImGui::EndDisabled();
            }
        ImGui::EndTable();
    }
    // A scrolling table owns a child window. Selecting a row there does
    // not dismiss the parent popup and would swallow the next editor click.
    if (!chosen.empty())
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return chosen;
}
} // namespace

void EditorApp::DrawAssetsPanel() {
    // Asset browser: a GRID directory explorer of the project folder
    // (Unity Project window style). Breadcrumb + Up; folders first;
    // SVG icon tiles (m_icons via ImDrawList::AddImage, drawn shapes
    // as the fallback); a green badge marks assets with a registered
    // GUID (assets.db); click selects, double-click enters folders /
    // opens scenes; Import + Rescan ride the header.
    if (m_projectRoot.empty()) {
        ImGui::TextDisabled("Assets: open a project first (File > New / "
                            "Open Project...).");
        return;
    }
    namespace fs = std::filesystem;
    const auto clearAssetSelection = [&]() {
        ClearAssetBrowserSelection(m_assetsSel, m_assetsSelSet, m_assetsAnchor);
    };
    // Creating/reimporting an internal artifact can select it from code.
    // Drop that stale browser selection: the corresponding tile is hidden.
    if (!m_assetsSel.empty()) {
        std::error_code selEc;
        if (std::filesystem::is_regular_file(m_assetsSel, selEc) &&
            HideAssetBrowserFile(m_assetsSel))
            clearAssetSelection();
    }
    const auto navigateAssetDirectory = [&](const std::string& path) {
        m_assetsDir = path;
        m_assetsExpandGltf.clear();
        m_assetsFilter = 0;
        clearAssetSelection();
    };
    ImGui::BeginChild("##assets_root",
                      ImVec2(0, 0),
                      false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    // Navigation state heal: home = <root>/content, but the project
    // root itself is also a valid browsing location.
    std::error_code ec;
    if (m_assetsDir.empty() || !fs::is_directory(fs::path(m_assetsDir), ec) ||
        (!InProjectDir(m_assetsDir) && !AssetBrowserAtProjectRoot(m_projectRoot, m_assetsDir))) {
        navigateAssetDirectory((fs::path(m_projectRoot) / "content").generic_string());
    }

    // ---- OS drag-and-drop target (Windows Explorer -> browser) -------
    // The input hook (OnInputEvent) collects FileDrop batches;
    // route them HERE by the drop point against this panel's rect (the
    // only drop target in the editor): images become .texture assets in
    // the browsed dir, .gltf/.glb run the full import. A drop outside
    // the panel drops with a log (nothing silently swallowed).
    if (m_pendingDropX >= 0.0f) {
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        const ImVec2 vp = ImGui::GetMainViewport()->Pos;
        const float dx = vp.x + m_pendingDropX;
        const float dy = vp.y + m_pendingDropY;
        if (dx >= wp.x && dx < wp.x + ws.x && dy >= wp.y && dy < wp.y + ws.y)
            HandleDroppedFiles(m_pendingDropFiles);
        else if (!m_pendingDropFiles.empty())
            Log("Drop: landed outside the asset browser (" +
                std::to_string(m_pendingDropFiles.size()) +
                " file(s) ignored — drop onto the Assets panel).");
        m_pendingDropX = -1.0f;
        m_pendingDropY = -1.0f;
        m_pendingDropFiles.clear();
    }

    // Reserve fixed actions before sizing the path. Long folder names and
    // a selected asset must not push the grid down on a narrow dock.
    const auto& style = ImGui::GetStyle();
    const float room = ImGui::GetContentRegionAvail().x;
    const float gap = style.ItemSpacing.x;
    const bool database = m_assetDb.IsOpen();
    const int icons = database ? 5 : 3;
    const float side = std::clamp((room - icons * gap) / (icons + 2), 1.f, ImGui::GetFrameHeight());
    const auto buttonWidth = [&](const char* text) {
        return ImGui::CalcTextSize(text).x + style.FramePadding.x * 2;
    };
    const float labels = buttonWidth("Actions") + (database ? buttonWidth("Changes") : 0.f);
    const float fixed = (database ? 3 : 2) * side + icons * gap;
    const bool named = room >= fixed + labels + side * 4;
    const float pathWidth =
        std::max(1.f, room - fixed - (named ? labels : (database ? 2 : 1) * side));
    const auto relative = ProjectRelativePath(m_assetsDir);
    ImGui::BeginDisabled(relative.empty());
    if (AssetIconButton("##asset_parent", AssetGlyph::Parent, side, "Go up one folder")) {
        const size_t slash = relative.find_last_of('/');
        navigateAssetDirectory(
            slash == std::string::npos
                ? m_projectRoot
                : (fs::path(m_projectRoot) / relative.substr(0, slash)).generic_string());
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const auto dir = fs::path(m_assetsDir);
    const auto caption = dir.filename().string();
    ImGui::SetNextItemWidth(pathWidth);
    if (ImGui::BeginCombo("##asset_path", caption.c_str())) {
        auto current = fs::path(m_projectRoot);
        if (ImGui::Selectable(m_projectName.c_str(), current == dir))
            navigateAssetDirectory(m_projectRoot);
        for (const auto& segment : fs::path(relative)) {
            current /= segment;
            ImGui::PushID(current.generic_string().c_str());
            if (ImGui::Selectable(segment.string().c_str(), current == dir))
                navigateAssetDirectory(current.generic_string());
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("%s", m_assetsDir.c_str());
    // The toolbar and grid context menu share the same creation
    // actions; new assets are placed in the browsed directory.
    const auto drawNewAssetMenu = [&]() {
        if (ImGui::MenuItem("New Scene (.tour)", nullptr, false, !m_cookRunning))
            CreateSceneAsset(m_assetsDir);
        if (ImGui::MenuItem("New Particle Effect", nullptr, false, !m_cookRunning)) {
            if (SetWorkspace(Workspace::Particles))
                EffectAction(particles::FileOp::New);
        }
        if (ImGui::BeginMenu("New Animation Clip", !m_cookRunning)) {
            static float seconds = 1.0f;
            ImGui::SetNextItemWidth(130);
            ImGui::InputFloat("Duration (s)", &seconds, 0.1f, 1.0f, "%.3f");
            ImGui::BeginDisabled(!std::isfinite(seconds) || seconds <= 0);
            if (ImGui::MenuItem("Create clip")) {
                const auto dir = AssetCreateDirectory(m_projectRoot, m_assetsDir, "animations");
                std::error_code createError;
                fs::create_directories(dir, createError);
                const auto target = createError ? fs::path{} : NewAnimationClipPath(dir);
                tour::AnimDoc doc;
                auto& clip = doc.clips.emplace_back();
                clip.name = target.stem().string();
                clip.duration = seconds;
                std::string error;
                if (target.empty())
                    Log("Could not create animation clip in " + dir.generic_string());
                else if (!tour::SaveTourAnim(target.string(), doc, error))
                    Log("Could not save animation clip: " + error);
                else {
                    AdoptProjectAsset(target.generic_string(), "anim");
                    std::string bytes;
                    NotifyAssetChanged(target.generic_string(),
                                       AssetUpdates::Kind::Animation,
                                       AssetUpdates::Source::Editor,
                                       ReadCueSource(target, bytes) ? AssetUpdates::revision(bytes)
                                                                    : 0);
                    navigateAssetDirectory(dir.generic_string());
                    m_assetSearch.Clear();
                    m_assetsMetaScanDir.clear();
                    m_assetsSel = m_assetsAnchor = target.generic_string();
                    m_assetsSelSet = {m_assetsSel};
                    Log("Created animation clip: " + m_assetsSel);
                }
            }
            ImGui::EndDisabled();
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("New Folder"))
            CreateAssetFolder(m_assetsDir);
        ImGui::Separator();
        // Authoring-only .shape documents. The importer/runtime draw
        // paths are intentionally separate from this source creation.
        if (ImGui::BeginMenu("New Procedural Shape")) {
            for (tour::ShapeKind kind : {tour::ShapeKind::Spline,
                                         tour::ShapeKind::PointCloud,
                                         tour::ShapeKind::Plane,
                                         tour::ShapeKind::Box,
                                         tour::ShapeKind::Sphere,
                                         tour::ShapeKind::Cylinder,
                                         tour::ShapeKind::Cone}) {
                const char* name = tour::ShapeKindName(kind);
                if (!ImGui::MenuItem(name))
                    continue;
                const fs::path dir = AssetCreateDirectory(m_projectRoot, m_assetsDir, "shapes");
                const fs::path target = UniqueAssetCreatePath(dir, name, ".shape");
                std::error_code ec;
                fs::create_directories(dir, ec);
                if (ec || target.empty()) {
                    Log("Could not create shape asset directory");
                    continue;
                }
                std::ofstream output(target, std::ios::binary);
                output << tour::SerializeShapeAsset(tour::DefaultShapeAsset(kind));
                output.close();
                if (!output) {
                    Log("Could not write shape asset: " + target.generic_string());
                    continue;
                }
                AdoptProjectAsset(target.generic_string(), "shape");
                m_assetsMetaScanDir.clear();
                m_assetsSel = m_assetsAnchor = target.generic_string();
                m_assetsSelSet = {m_assetsSel};
                Log("Created shape source: " + m_assetsSel);
            }
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("New GI Volume Asset (.givolume)"))
            CreateGivolumeAsset(m_assetsDir);
        if (ImGui::MenuItem("New Texture (from image)...")) {
            std::string picked;
            if (NativeOpenFile(picked, true) && !picked.empty())
                CreateTextureAsset(picked, m_assetsDir);
        }
    };
    ImGui::SameLine();
    if (AssetIconButton("##new_asset", AssetGlyph::Create, side, "Create an asset or folder"))
        ImGui::OpenPopup("##newcookasset");
    if (ImGui::BeginPopup("##newcookasset")) {
        drawNewAssetMenu();
        ImGui::EndPopup();
    }
    if (database) {
        ImGui::SameLine();
        const bool rescan = AssetIconButton("##rescan_assets",
                                            AssetGlyph::Refresh,
                                            side,
                                            "Rescan project assets and refresh identity mappings");
        if (rescan) {
            m_assetGrid.filter = -1;
            m_assetsMetaScanDir.clear();
            smvk::cache::RescanStats stats;
            std::string rerr;
            if (m_assetDb.RescanProject(stats, rerr))
                Log("Asset rescan: " + std::to_string(stats.adopted) + " adopted, " +
                    std::to_string(stats.moved) + " re-pointed, " + std::to_string(stats.derived) +
                    " derived, " + std::to_string(stats.missing) + " missing.");
            else
                Log("Asset rescan failed: " + rerr);
        }
        ImGui::SameLine();
        if (named
                ? ImGui::Button("Changes")
                : AssetIconButton("##changes", AssetGlyph::History, side, "Recent project changes"))
            ImGui::OpenPopup("##asset_changes");
        auto chosen = DrawAssetChanges(m_assetChanges, m_assetDb);
        if (!chosen.empty()) {
            std::error_code error;
            if (!InProjectDir(chosen) || !fs::is_regular_file(chosen, error))
                Log("The changed asset is no longer available in this project.");
            else if (OpenWorkspaceAsset(chosen)) {
                m_assetsDir = fs::path(chosen).parent_path().generic_string();
                m_assetSearch.Clear();
                m_assetsExpandGltf.clear();
            } else
                Log("Could not open the updated asset. Check for unsaved work.");
        }
    }
    // Selection actions (Open = scene files only; paks run in the App).
    static const auto isOpenable = [](const std::string& p) {
        std::string e = fs::path(p).extension().string();
        for (char& c : e)
            c = char(std::tolower((unsigned char)c));
        return smvk::assets::IsMeshSourceExtension(e) || e == ".tour";
    };
    ImGui::SameLine();
    if (named ? ImGui::Button("Actions")
              : AssetIconButton("##actions", AssetGlyph::More, side, "Selection actions"))
        ImGui::OpenPopup("##asset_actions");
    if (ImGui::BeginPopup("##asset_actions")) {
        const bool selFile = !m_assetsSel.empty() && fs::is_regular_file(fs::path(m_assetsSel), ec);
        ImGui::BeginDisabled(!(selFile && isOpenable(m_assetsSel)));
        if (ImGui::MenuItem("Open##sel")) {
            if (!m_cookRunning)
                OpenAnySceneFile(m_assetsSel);
            else
                Log("Assets: a cook is running - wait for it to "
                    "finish.");
        }
        ImGui::EndDisabled();
        const std::string selectedExt = fs::path(m_assetsSel).extension().string();
        const bool canReimport =
            selFile && !m_cookRunning &&
            (smvk::assets::IsMeshSourceFile(fs::path(m_assetsSel)) || selectedExt == ".texture");
        ImGui::BeginDisabled(!canReimport);
        if (ImGui::MenuItem("Reimport##sel"))
            ReimportAsset(m_assetsSel);
        ImGui::EndDisabled();
        ImGui::BeginDisabled(m_assetsSel.empty());
        if (ImGui::MenuItem("Reveal##sel"))
            RevealInExplorer(m_assetsSel);
        ImGui::EndDisabled();
        // Add-to-scene (mesh/geometry selection): the click twin of the
        // viewport drag-drop (AddSceneReference asset-bind). Imports
        // land in-project first (ImportAsset), so this only ever adds
        // in-project assets. A mesh-source container adds its first
        // derived geometry (same as expanding it and dropping the tile).
        {
            auto isMeshAsset = [](const std::string& p) {
                std::string e = fs::path(p).extension().string();
                for (char& c : e)
                    c = char(std::tolower((unsigned char)c));
                return e == ".geometry" || e == ".mesh";
            };
            auto isGltfContainer = [](const std::string& p) {
                std::string e = fs::path(p).extension().string();
                for (char& c : e)
                    c = char(std::tolower((unsigned char)c));
                return smvk::assets::IsMeshSourceExtension(e);
            };
            const bool canAdd = selFile && m_world != nullptr && !m_cookRunning &&
                                (isMeshAsset(m_assetsSel) || isGltfContainer(m_assetsSel));
            ImGui::BeginDisabled(!canAdd);
            if (ImGui::MenuItem("Add to scene##sel")) {
                std::string target = m_assetsSel;
                if (isGltfContainer(target) && !isMeshAsset(target)) {
                    // Resolve the container's first derived geometry.
                    smvk::assets::AssetManifest man;
                    std::string merr;
                    if (smvk::assets::LoadAssetManifest(target, man, merr)) {
                        const std::string base = fs::path(target).parent_path().generic_string();
                        for (const auto& e : man.entries) {
                            if (e.kind == smvk::assets::AssetKind::Geometry) {
                                target = (fs::path(base) / e.file).generic_string();
                                break;
                            }
                        }
                    }
                }
                if (isMeshAsset(target) || target != m_assetsSel) {
                    if (AddSceneReference(target, {}, true))
                        Log("Assets: added geometry asset '" + target + "' (asset bind).");
                } else {
                    Log("Assets: '" + m_assetsSel +
                        "' has no derived mesh yet — reimport it first.");
                }
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Add the selected mesh to the scene\n"
                                  "(same as dropping its tile on a viewport).");
        }
        // Delete (selection action): plans + confirms through the modal
        // (refusals — open scene, derived assets, cache — log + no-op).
        // MULTI: the set deletes as one request when >1.
        ImGui::BeginDisabled(m_assetsSel.empty());
        const std::string deleteLabel =
            m_assetsSelSet.size() > 1
                ? "Delete (" + std::to_string(m_assetsSelSet.size()) + ")##sel"
                : "Delete##sel";
        if (ImGui::MenuItem(deleteLabel.c_str())) {
            if (m_assetsSelSet.size() > 1)
                RequestAssetDelete(m_assetsSelSet.data(), m_assetsSelSet.size());
            else
                RequestAssetDelete(&m_assetsSel, 1);
        }
        ImGui::EndDisabled();
        if (!m_assetsSel.empty()) {
            std::string selGuid;
            if (database)
                m_assetDb.GuidForPath(m_assetsSel, selGuid);
            const auto selected = fs::path(m_assetsSel).filename().string();
            ImGui::Separator();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 240.f);
            ImGui::TextDisabled("%s", selected.c_str());
            ImGui::PopTextWrapPos();
            ImGui::SetItemTooltip("%s", m_assetsSel.c_str());
            if (!selGuid.empty()) {
                if (ImGui::MenuItem("Copy UUID##sel"))
                    ImGui::SetClipboardText(selGuid.c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", selGuid.c_str());
            }
        }
        ImGui::EndPopup();
    }
    // The second row stays in place in normal, collection and glTF views.
    if (m_assetSearchDirectory != m_assetsDir) {
        m_assetSearchDirectory = m_assetsDir;
        m_assetSearch.Clear();
    }
    if (!m_assetsExpandGltf.empty()) {
        const auto tip = "Close " + fs::path(m_assetsExpandGltf).filename().string();
        if (AssetIconButton("##expand", AssetGlyph::Collapse, side, tip.c_str())) {
            m_assetSearch.Clear();
            m_assetsExpandGltf.clear();
            clearAssetSelection();
        }
        ImGui::SameLine();
    }
    const float available = ImGui::GetContentRegionAvail().x;
    const float filterWidth = std::min(buttonWidth("Animation Clips") + ImGui::GetFrameHeight(),
                                       std::max(1.f, (available - gap) * .43f));
    ImGui::SetNextItemWidth(std::max(1.f, available - filterWidth - gap));
    if (ImGui::InputTextWithHint("##asset_search",
                                 "Search assets...",
                                 m_assetSearch.InputBuf,
                                 sizeof(m_assetSearch.InputBuf),
                                 ImGuiInputTextFlags_EscapeClearsAll)) {
        m_assetSearch.Build();
        clearAssetSelection();
    }
    ImGui::SetItemTooltip("Filter this folder by name. Separate alternatives with commas or prefix "
                          "exclusions with a minus.");
    ImGui::SameLine();
    const char* filters[] = {"All items",
                             "Meshes",
                             "Materials",
                             "Animation Clips",
                             "GI bakes",
                             "Lightmap cooks",
                             "GI volumes"};
    ImGui::SetNextItemWidth(filterWidth);
    if (ImGui::Combo("##assetsfilter", &m_assetsFilter, filters, IM_ARRAYSIZE(filters))) {
        m_assetSearch.Clear();
        clearAssetSelection();
    }
    ImGui::SetItemTooltip("Show files and folders, or browse assets by type.");

    // ---- scrollable grid --------------------------------------------
    // Defer tile-context deletes until after the grid child has ended:
    // OpenPopup() and BeginPopupModal() must run at the same popup depth.
    std::string tileDeleteRequested;
    bool tileDeleteMulti = false;
    static std::string renameTarget;
    static char renameName[256]{};
    bool openRename = false;
    const auto requestRename = [&](const std::string& path) {
        if (path.empty() || m_cookRunning)
            return;
        // Never move an active scene: autosave still targets its path.
        if (path == m_gltfPath || path == m_gltfHostPath) {
            Log("Rename: close the open scene first.");
            return;
        }
        renameTarget = path;
        const std::string filename = fs::path(path).filename().string();
        std::snprintf(renameName, sizeof(renameName), "%s", filename.c_str());
        openRename = true;
    }; // the multi-set delete request
    ImGui::Separator();
    // The grid alone fills the remaining height, so toolbar rows never
    // compete with tiles. IMPORTANT: obtain dl after BeginChild; using
    // the parent draw list causes custom labels/icons to bleed over the
    // toolbar when scrolling.
    ImGui::BeginChild("##assetgrid", ImVec2(0, 0), false, ImGuiWindowFlags_AlwaysVerticalScrollbar);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // Background context menu shares the header's New... actions.
    // .gicook/.lmcook are bake outputs, never user-created.
    if (ImGui::BeginPopupContextWindow("##assetgrid_ctx",
                                       ImGuiPopupFlags_MouseButtonRight |
                                           ImGuiPopupFlags_NoOpenOverItems)) {
        drawNewAssetMenu();
        ImGui::EndPopup();
    }
    const bool indexChanged = m_assetIndex.refresh(m_assetDb);
    const auto& guidByAbs = m_assetIndex.guidByAbs;
    // Entries: directories first, then files, both by name (skip
    // .meta sidecars + dotfiles).
    using Entry = AssetGridEntry;
    auto& grid = m_assetGrid;
    auto& dirs = grid.directories;
    auto& files = grid.files;
    const auto now = ImGui::GetTime();
    bool rebuild = indexChanged || grid.root != m_projectRoot || grid.directory != m_assetsDir ||
                   grid.expanded != m_assetsExpandGltf || grid.filter != m_assetsFilter;
    // The watcher invalidates edits. Poll names as a fallback for external file managers.
    if (rebuild || now >= grid.checkAfter) {
        std::error_code error;
        auto stamp = fs::last_write_time(m_assetsDir, error);
        rebuild |= grid.stamp != stamp || m_assetsFilter != 0 || !m_assetsExpandGltf.empty();
        grid.stamp = stamp;
        grid.checkAfter = now + (m_assetsFilter == 0 ? 0.75 : 3.0);
    }
    if (rebuild) {
        grid.root = m_projectRoot;
        grid.directory = m_assetsDir;
        grid.expanded = m_assetsExpandGltf;
        grid.filter = m_assetsFilter;
        grid.visible.clear();
        dirs.clear();
        files.clear();
        // ---- VIRTUAL FOLDERS (the canon collection views) ---------------
        // At the project root, the header filter views appear as FOLDER
        // TILES in the grid: each enters its collection
        // on double-click; the active view's ".." leaves back to All. The
        // tile ids ride the "vfolder://<n>" scheme — never a real path
        // (plus the per-tile numeric uid below makes every tile id unique
        // regardless — the duplicate-abs conflict fix).
        {
            struct VFolderDef {
                const char* label;
                int filter;
                IconType icon;
            };
            static const VFolderDef kVFolders[6] = {
                {"Meshes", 1, IconType::Model},
                {"Materials", 2, IconType::Material},
                {"Animation Clips", 3, IconType::Animation},
                {"GI bakes", 4, IconType::GI},
                {"Lightmap cooks", 5, IconType::GI},
                {"GI volumes", 6, IconType::GI},
            };
            if (m_assetsFilter != 0) {
                // The active collection view's leave tile (".." -> All).
                // The expanded glTF view builds its own back tile.
                Entry back{};
                back.name = "..";
                back.abs = "vfolder://up";
                back.dir = true;
                back.back = true;
                back.icon = IconType::Folder;
                dirs.push_back(back);
            } else if (ShowAssetBrowserCollectionFolders(
                           m_projectRoot, m_assetsDir, !m_assetsExpandGltf.empty())) {
                // Only the project root shows collection tiles; keep them
                // ahead of real directories in the stable sort below.
                for (const VFolderDef& v : kVFolders) {
                    Entry t{};
                    t.name = v.label;
                    t.abs = "vfolder://" + std::to_string(v.filter);
                    t.dir = true;
                    t.vfilter = v.filter;
                    t.icon = v.icon;
                    dirs.push_back(t);
                }
            }
        }
        const auto iconForAsset = [&](smvk::assets::AssetKind k) {
            switch (k) {
            case smvk::assets::AssetKind::Geometry:
                return IconType::Model;
            case smvk::assets::AssetKind::Material:
                return IconType::Material;
            case smvk::assets::AssetKind::Anim:
                return IconType::Animation;
            }
            return IconType::File;
        };
        // A glTF's derived assets (its manifest children), for BOTH the
        // expanded view and the collection filters.
        const std::string expandGltf = m_assetsExpandGltf;
        auto manifestChildren =
            [&](const std::string& gltfAbs, int kindFilter, std::vector<Entry>& out) {
                smvk::assets::AssetManifest man;
                std::string merr;
                if (!smvk::assets::LoadAssetManifest(gltfAbs, man, merr))
                    return;
                const std::string base = fs::path(gltfAbs).parent_path().generic_string();
                for (const auto& e : man.entries) {
                    if (kindFilter >= 0 && int(e.kind) != kindFilter)
                        continue;
                    const fs::path assetPath = fs::path(base) / e.file;
                    if (HideAssetBrowserFile(assetPath))
                        continue;
                    Entry t{};
                    t.name = e.name.empty() ? e.file : e.name;
                    t.abs = assetPath.generic_string();
                    t.icon = iconForAsset(e.kind);
                    t.dragMesh = (e.kind == smvk::assets::AssetKind::Geometry);
                    t.dragMaterial = (e.kind == smvk::assets::AssetKind::Material);
                    out.push_back(std::move(t));
                }
            };
        // Scan mesh manifests and standalone clips together. Manifest rows
        // supply the display name for imported clips regardless of traversal
        // order. CACHED: the O(tree) filesystem walk + manifest
        // parse must not run every frame while a filter is active (the
        // large-project browser stalls). Rebuilt on a directory change or
        // every kAssetMetaScanRefreshFrames (~2s at 60 fps) so new files
        // still surface without a per-frame rescan.
        if (m_assetsFilter >= 1 && m_assetsFilter <= 3) {
            static constexpr uint64_t kAssetMetaScanRefreshFrames = 120;
            if (m_assetsMetaScanDir != m_assetsDir ||
                m_frameCounter >= m_assetsMetaScanFrame + kAssetMetaScanRefreshFrames) {
                m_assetsMetaScanDir = m_assetsDir;
                m_assetsMetaScanFrame = m_frameCounter;
                m_assetsMetaCache.clear();
                std::vector<fs::path> clips;
                std::unordered_set<std::string> importedClips;
                std::vector<fs::path> stack{fs::path(m_assetsDir)};
                while (!stack.empty()) {
                    const fs::path d = stack.back();
                    stack.pop_back();
                    std::error_code sec;
                    for (fs::directory_iterator it(d, sec), end; !sec && it != end;
                         it.increment(sec)) {
                        if (sec)
                            break;
                        std::error_code fec;
                        if (it->is_directory(fec) && !fec) {
                            stack.push_back(it->path());
                            continue;
                        }
                        if (!it->is_regular_file(fec) || fec)
                            continue;
                        const std::string n = it->path().filename().string();
                        if (ClassifyBrowserInspector(it->path()) ==
                            BrowserInspectorKind::AnimationClip)
                            clips.push_back(it->path());
                        if (!smvk::assets::IsMeshSourceMetaSidecar(n))
                            continue;
                        const std::string meta = it->path().string();
                        const std::string gltf = meta.substr(0, meta.size() - 5); // strip ".meta"
                        smvk::assets::AssetManifest man;
                        std::string merr;
                        if (!smvk::assets::LoadAssetManifest(gltf, man, merr))
                            continue;
                        const std::string base = fs::path(gltf).parent_path().generic_string();
                        for (const auto& e : man.entries) {
                            CachedAssetRow row;
                            row.abs = (fs::path(base) / e.file).generic_string();
                            row.name = e.name.empty() ? e.file : e.name;
                            row.kind = static_cast<int>(e.kind);
                            if (e.kind == smvk::assets::AssetKind::Anim)
                                importedClips.insert(row.abs);
                            m_assetsMetaCache.push_back(std::move(row));
                        }
                    }
                }
                for (const auto& clip : clips) {
                    if (!importedClips.contains(clip.generic_string()))
                        m_assetsMetaCache.push_back({clip.generic_string(),
                                                     clip.filename().string(),
                                                     int(smvk::assets::AssetKind::Anim)});
                }
            }
        }
        if (m_assetsFilter != 0) {
            if (m_assetsFilter <= 3) {
                // Collection view: every derived asset of the kind under the
                // current directory tree (served from the cached scan above).
                for (const CachedAssetRow& row : m_assetsMetaCache) {
                    if (row.kind != m_assetsFilter - 1)
                        continue;
                    if (HideAssetBrowserFile(fs::path(row.abs)))
                        continue;
                    Entry t{};
                    t.name = row.name;
                    t.abs = row.abs;
                    t.icon = iconForAsset(static_cast<smvk::assets::AssetKind>(row.kind));
                    t.dragMesh = (row.kind == static_cast<int>(smvk::assets::AssetKind::Geometry));
                    t.dragMaterial =
                        (row.kind == static_cast<int>(smvk::assets::AssetKind::Material));
                    files.push_back(std::move(t));
                }
            } else {
                // Visible bake/cook collections (GI bakes / lightmap cooks /
                // GI volumes): the assetdb rows adopted from
                // the .meta sidecars (see Engine/Asset/bake_asset.h for the
                // bake rows, Engine/Asset/cook_asset.h for the cook rows) —
                // moves/renames heal through the rescan, so these stay
                // correct where stem-named loose listings would rot. Rows
                // whose file is gone are skipped (the db keeps them as
                // retargets).
                const char* want = (m_assetsFilter == 4)   ? "gi"
                                   : (m_assetsFilter == 5) ? "lmcook"
                                                           : "givolume";
                for (const auto& r : m_assetIndex.collections) {
                    if (r.kind != want)
                        continue;
                    const auto& abs = r.path;
                    if (HideAssetBrowserFile(abs, r.kind))
                        continue;
                    std::error_code fec;
                    if (abs.empty() || !fs::is_regular_file(abs, fec) || fec)
                        continue;
                    Entry t{};
                    t.name = fs::path(abs).filename().generic_string();
                    t.abs = abs;
                    t.icon = IconType::GI;
                    files.push_back(std::move(t));
                }
            }
        } else if (!expandGltf.empty()) {
            // Expanded glTF: its derived assets + a back tile (Unity-style
            // folder view; the glTF itself stays listed as the source).
            Entry back{};
            back.name = "..";
            back.abs = expandGltf;
            back.dir = true;  // plain-directory styling
            back.back = true; // double-click = leave the folder
            back.icon = IconType::Folder;
            dirs.push_back(back);
            manifestChildren(expandGltf, -1, files);
            Entry src{};
            src.name = fs::path(expandGltf).filename().string();
            src.abs = expandGltf;
            src.icon = IconType::Model;
            src.gltf = false; // inside the folder, double-click opens the source
            files.push_back(src);
        } else {
            std::unordered_set<std::string> importedClips, textureSidecars;
            for (fs::directory_iterator it(m_assetsDir, ec), end; !ec && it != end;
                 it.increment(ec)) {
                if (ec)
                    break;
                std::error_code fec;
                const bool isDir = it->is_directory(fec) && !fec;
                if (!isDir && (!it->is_regular_file(fec) || fec))
                    continue;
                const fs::path& p = it->path();
                std::string name = p.filename().string();
                if (name.empty() || name[0] == '.')
                    continue;
                bool isGltf = false;
                bool dragMesh = false;
                bool dragMaterial = false;
                IconType icon = IconTypeFor(name, isDir);
                if (!isDir) {
                    std::string e = p.extension().string();
                    for (char& c : e)
                        c = char(std::tolower((unsigned char)c));
                    // The ordinary folder lists authored source files only.
                    // Derived geometry/material/animation files remain accessible
                    // as logical subassets through their source manifest, rather
                    // than appearing again as loose sibling files.
                    const bool generated = e == ".geometry" || e == ".mesh" || e == ".material";
                    if (e == ".meta" || generated || HideAssetBrowserFile(p))
                        continue; // generated output or internal bake artifact
                    if (e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".tga" || e == ".bmp")
                        textureSidecars.insert(p.stem().string() + ".ktx2");
                    if (smvk::assets::IsMeshSourceExtension(e)) {
                        // With a manifest the source presents as a FOLDER
                        // of its derived assets; without one it opens as
                        // a scene (the legacy path).
                        std::string merr;
                        smvk::assets::AssetManifest man;
                        isGltf = smvk::assets::LoadAssetManifest(p.generic_string(), man, merr);
                        if (isGltf) {
                            icon = IconType::Folder;
                            for (const auto& child : man.entries)
                                if (child.kind == smvk::assets::AssetKind::Anim)
                                    importedClips.insert(child.file);
                        }
                    } else if (ClassifyBrowserInspector(p) == BrowserInspectorKind::AnimationClip)
                        icon = IconType::Animation;
                    else if (e == ".geometry" || e == ".mesh")
                        dragMesh = true;
                    else if (e == ".material")
                        dragMaterial = true;
                }
                (isDir ? dirs : files)
                    .push_back({name,
                                p.generic_string(),
                                isDir,
                                icon,
                                isGltf,
                                false, // back
                                dragMesh,
                                dragMaterial});
            }
            for (auto& file : files)
                file.textureSidecar = textureSidecars.contains(file.name);
            std::erase_if(files, [&](const Entry& file) {
                return file.icon == IconType::Animation && importedClips.contains(file.name);
            });
        }
        const auto byName = [](const Entry& a, const Entry& b) {
            std::string la = a.name, lb = b.name;
            for (char& c : la)
                c = char(std::tolower((unsigned char)c));
            for (char& c : lb)
                c = char(std::tolower((unsigned char)c));
            return la < lb;
        };
        // The canon VIRTUAL FOLDERS stay PINNED to the front of the dirs
        // row (pre-sort push order preserved: a stable partition — the
        // vfolders first in their authored order, the real directories
        // byName behind them). The Unity feel: the collection roots are
        // the affordance, the real folders follow.
        const auto vfolderFirst = [](const Entry& a, const Entry& b) {
            if ((a.vfilter >= 0) != (b.vfilter >= 0))
                return a.vfilter >= 0;
            if (a.vfilter >= 0 && b.vfilter >= 0)
                return a.vfilter < b.vfilter;
            return false;
        };
        std::stable_sort(dirs.begin(), dirs.end(), [&](const Entry& a, const Entry& b) {
            if (vfolderFirst(a, b))
                return true;
            if (vfolderFirst(b, a))
                return false;
            return byName(a, b);
        });
        std::sort(files.begin(), files.end(), byName);
    }
    // Search changes never walk the filesystem. Preserve sorted order for range selection.
    if (rebuild || grid.search != m_assetSearch.InputBuf) {
        grid.visible.clear();
        grid.search = m_assetSearch.InputBuf;
        grid.hasBack = false;
        for (const auto* entries : {&dirs, &files})
            for (const auto& entry : *entries) {
                // Keep generated KTX2 siblings searchable without drawing each thumbnail twice.
                if (entry.textureSidecar && !m_assetSearch.IsActive())
                    continue;
                if (!entry.back && m_assetSearch.IsActive() &&
                    !m_assetSearch.PassFilter(entry.name.c_str()))
                    continue;
                grid.hasBack |= entry.back;
                grid.visible.push_back(&entry);
            }
    }
    const bool dense =
        ImGui::GetContentRegionAvail().x < 270.f || ImGui::GetContentRegionAvail().y < 160.f;
    const float tileW = dense ? 80.f : 96.f, tileH = dense ? 86.f : 104.f,
                iconS = dense ? 40.f : 56.f;
    int cols = std::max(1, int(ImGui::GetContentRegionAvail().x / tileW));
    auto tile = [&](const Entry& e, int tileOrdinal) {
        ImGui::PushID(tileOrdinal);
        ImGui::PushID(e.abs.data());
        ImGui::PushID(e.name.data());
        ImGui::PushID(e.back ? 1 : 0);
        ImGui::PushID(e.vfilter);
        // The SET highlight (the multi-selection); the primary
        // (m_assetsSel) is redundant inside the set on plain clicks.
        // NAVIGATION CHROME NEVER HIGHLIGHTS: the ".." back tile
        // carries the SAME abs as the expanded view's SOURCE tile
        // (both = the glTF path) — selecting the source lit the
        // ".." too ("the .. up directory gets highlighted"); the
        // VIRTUAL FOLDERS are chrome the same way.
        const bool chrome = e.back || e.vfilter >= 0;
        const bool sel =
            !chrome && (std::find(m_assetsSelSet.begin(), m_assetsSelSet.end(), e.abs) !=
                            m_assetsSelSet.end() ||
                        m_assetsSel == e.abs);
        const ImVec2 tileSz(tileW - 8.0f, tileH);
        (void)ImGui::InvisibleButton("##tile", tileSz);
        const bool hovered = ImGui::IsItemHovered();
        const bool clicked = ImGui::IsItemClicked();
        const bool dbl = hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        const ImVec2 bmin = ImGui::GetItemRectMin();
        const ImVec2 bmax = ImGui::GetItemRectMax();
        // hover/selection chrome under the icon art.
        if (sel) {
            dl->AddRectFilled(bmin, bmax, IM_COL32(70, 130, 190, 60), 6.0f);
            dl->AddRect(bmin, bmax, IM_COL32(120, 200, 255, 220), 6.0f, 0, 1.5f);
        } else if (hovered) {
            dl->AddRectFilled(bmin, bmax, IM_COL32(255, 255, 255, 16), 6.0f);
        }
        // icon centered (SVG texture, drawn shapes as fallback).
        const ImVec2 ico(bmin.x + (tileSz.x - iconS) * 0.5f, bmin.y + 6.0f);
        // Save a preview as <file>.material.png beside the material to
        // replace its generic icon. AssetSidecarThumb tracks file changes.
        ImTextureID sidecar = 0;
        if (!e.dir) {
            // Manifest rows use friendly display names without a suffix.
            std::string ext = fs::path(e.abs).extension().string();
            for (char& c : ext)
                c = char(std::tolower((unsigned char)c));
            if (ext == ".material")
                sidecar = AssetSidecarThumb(e.abs + ".png");
            else if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" ||
                     ext == ".tga" || ext == ".ktx2")
                sidecar = AssetSidecarThumb(e.abs);
        }
        if (sidecar != 0) {
            dl->AddImage(sidecar, ico, ImVec2(ico.x + iconS, ico.y + iconS));
        } else {
            const IconTex& icon = m_icons[size_t(e.icon)];
            if (icon.imgui != 0) {
                const ImU32 tint = e.dir            ? ImGui::GetColorU32(ImGuiCol_CheckMark)
                                   : IsLightTheme() ? ImGui::GetColorU32(ImGuiCol_Text)
                                                    : IM_COL32_WHITE;
                dl->AddImage(
                    icon.imgui, ico, ImVec2(ico.x + iconS, ico.y + iconS), {0, 0}, {1, 1}, tint);
            } else {
                DrawAssetIconFallback(dl, ico, iconS, e.icon);
            }
        }
        // Keep drafts discoverable after switching the inspected asset.
        const bool pending =
            !e.dir && (m_cueEdits.contains(e.abs) || (m_prefab.dirty && m_prefab.path == e.abs) ||
                       (m_effect.dirty && m_effect.path == e.abs) ||
                       (m_stateGraph.Dirty() && m_stateGraph.Path() == e.abs));
        if (pending) {
            const auto ink = ImGui::GetColorU32(ui::changeColors.pending);
            dl->AddRectFilled(bmin, {bmin.x + 3, bmax.y}, ink);
            dl->AddText({bmin.x + 6, bmin.y + 1}, ink, "*");
        }
        // Registered-asset badge (green dot, bottom-right of icon).
        const auto registered = guidByAbs.find(e.abs);
        const bool changed = registered != guidByAbs.end() &&
                             registered->second == m_assetUpdateGuid &&
                             ImGui::GetTime() < m_assetNoticeUntil;
        if (!e.dir && registered != guidByAbs.end()) {
            if (changed)
                dl->AddCircle(ImVec2(ico.x + iconS - 3.f, ico.y + iconS - 3.f),
                              6.5f,
                              IM_COL32(111, 190, 245, 255),
                              16,
                              2.f);
            dl->AddCircleFilled(ImVec2(ico.x + iconS - 3.0f, ico.y + iconS - 3.0f),
                                3.5f,
                                IM_COL32(90, 220, 120, 255),
                                10);
        }
        // Label: up to two centered lines, clipped with "...".
        {
            ImFont* font = ImGui::GetFont();
            const float fsize = ImGui::GetFontSize();
            const float maxW = (tileSz.x) - 10.0f;
            auto textW = [&](const char* s) {
                return font->CalcTextSizeA(fsize, 10000.0f, 0.0f, s).x;
            };
            std::string l1 = e.name, l2;
            if (textW(l1.c_str()) > maxW) {
                // Longest fitting prefix, preferring a separator.
                std::string growing;
                size_t best = 0;
                for (size_t i = 0; i < e.name.size(); ++i) {
                    growing.push_back(e.name[i]);
                    if (textW(growing.c_str()) > maxW)
                        break;
                    best = i + 1;
                }
                size_t cut = best;
                for (size_t i = best; i > 1; --i)
                    if (e.name[i - 1] == '_' || e.name[i - 1] == '-' || e.name[i - 1] == ' ' ||
                        e.name[i - 1] == '.') {
                        cut = i;
                        break;
                    }
                l1 = e.name.substr(0, cut);
                l2 = e.name.substr(cut);
                if (textW(l2.c_str()) > maxW) {
                    while (!l2.empty() && textW((l2 + "...").c_str()) > maxW)
                        l2.pop_back();
                    l2 += "...";
                }
            }
            const ImU32 tcol = ImGui::GetColorU32(ImGuiCol_Text);
            dl->PushClipRect(bmin, bmax, true);
            const float yBase = bmax.y - 2.0f * fsize - 3.0f;
            const float cx = bmin.x + tileSz.x * 0.5f;
            if (l2.empty()) {
                dl->AddText(font,
                            fsize,
                            ImVec2(cx - textW(l1.c_str()) * 0.5f, yBase + fsize * 0.5f),
                            tcol,
                            l1.c_str());
            } else {
                dl->AddText(
                    font, fsize, ImVec2(cx - textW(l1.c_str()) * 0.5f, yBase), tcol, l1.c_str());
                dl->AddText(font,
                            fsize,
                            ImVec2(cx - textW(l2.c_str()) * 0.5f, yBase + fsize + 1.0f),
                            tcol,
                            l2.c_str());
            }
            dl->PopClipRect();
        }
        // ---- SELECTION: single / ctrl-toggle / shift-range ----------
        // The SET is the browser's selection (m_assetsSel stays the
        // PRIMARY for the single-flow consumers: drags, the header
        // buttons). A plain click replaces the set; ctrl toggles the
        // entry; shift selects the anchor..entry RANGE over the
        // display order (dirs then files — the vectors in scope).
        // NAVIGATION TILES NEVER JOIN: the virtual-folder chrome (the
        // ".." back tile, the canon VIRTUAL FOLDERS) is a move, not
        // an asset — chrome entering the set made ranges span it +
        // the delete target the folder's PARENT.
        if (clicked && !e.back && e.vfilter < 0) {
            const bool ctrl = ImGui::GetIO().KeyCtrl;
            const bool shift = ImGui::GetIO().KeyShift;
            m_assetsSel = e.abs;
            if (e.back) {
                // Navigation-only; handled on double-click below.
            } else if (ctrl) {
                // Toggle; the anchor moves (the next shift ranges
                // from HERE).
                auto it = std::find(m_assetsSelSet.begin(), m_assetsSelSet.end(), e.abs);
                if (it != m_assetsSelSet.end())
                    m_assetsSelSet.erase(it);
                else
                    m_assetsSelSet.push_back(e.abs);
                m_assetsAnchor = e.abs;
            } else if (shift && !m_assetsAnchor.empty()) {
                // The anchor..entry range over the display order.
                auto collectRange = [&] {
                    const auto& v = grid.visible;
                    const auto span = [&](const Entry* en) {
                        return en->abs == e.abs || en->abs == m_assetsAnchor;
                    };
                    auto first = std::find_if(v.begin(), v.end(), span);
                    auto last = std::find_if(v.rbegin(), v.rend(), span).base();
                    for (auto it = first; it < last; ++it) {
                        const auto& item = **it;
                        if (!item.back && item.vfilter < 0 &&
                            std::find(m_assetsSelSet.begin(), m_assetsSelSet.end(), item.abs) ==
                                m_assetsSelSet.end())
                            m_assetsSelSet.push_back(item.abs);
                    }
                };
                // Clear the non-range picks? Shift-select ADDS the
                // range to the set (the ctrl-picks survive — the
                // standard additive model).
                collectRange();

            } else {
                m_assetsSelSet = {e.abs};
                m_assetsAnchor = e.abs;
            }
        }
        if (dbl) {
            if (e.vfilter >= 0 || e.dir || e.back || e.gltf)
                m_assetSearch.Clear();
            if (e.vfilter >= 0) {
                // ENTER THE CANON COLLECTION VIEW (the virtual
                // folder): the filter combo and the tile are the same
                // knob.
                m_assetsFilter = e.vfilter;
                clearAssetSelection();
            } else {
                if (!e.back) {
                    m_assetsSel = e.abs;
                    m_assetsSelSet = {e.abs};
                    m_assetsAnchor = e.abs;
                }
                if (e.back) {
                    // Leave the expanded glTF folder or collection view.
                    m_assetsExpandGltf.clear();
                    m_assetsFilter = 0;
                    clearAssetSelection();
                } else if (e.gltf) {
                    // A glTF with a manifest: open the FOLDER (the derived
                    // assets) — never the scene (the .tour references the
                    // .mesh asset; the glTF is the container/source).
                    m_assetsExpandGltf = e.abs;
                    clearAssetSelection();
                } else if (e.dir) {
                    navigateAssetDirectory(e.abs);
                } else if (e.dragMaterial && m_workspace == Workspace::World) {
                    std::string guid;
                    const int index =
                        m_assetDb.GuidForPath(e.abs, guid) ? MatWorldForUri("asset://" + guid) : -1;
                    if (index >= 0)
                        OpenMaterialPreview(uint32_t(index));
                    else
                        Log("Open a scene that uses this material to preview its textures.");
                } else if (std::filesystem::path(e.abs).extension() == ".tourfx" ||
                           std::filesystem::path(e.abs).extension() == ".statemachine" ||
                           ClassifyBrowserInspector(e.abs) == BrowserInspectorKind::AnimationClip) {
                    if (!OpenWorkspaceAsset(e.abs))
                        Log("Could not switch asset. Save or discard the current graph first.");
                } else if (std::filesystem::path(e.abs).extension() == ".terrain" &&
                           m_workspace == Workspace::World) {
                    AttachTerrainAsset(e.abs);
                } else if (isOpenable(e.abs)) {
                    if (!m_cookRunning)
                        OpenAnySceneFile(e.abs);
                    else
                        Log("Assets: a cook is running - wait for it "
                            "to finish.");
                }
            }
        }
        // Drag-and-drop sources (mesh -> viewport adds a scene
        // reference; material -> the selection assigns it).
        // (The canon VIRTUAL FOLDERS never drag — chrome.)
        const bool dragSound = !e.dir && e.abs.ends_with(".wav");
        const bool dragTexture = !e.dir && e.abs.ends_with(".texture");
        if ((e.dragMesh || e.dragMaterial || dragSound || dragTexture) && e.vfilter < 0) {
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
                const char* payloadType = dragSound     ? "VT_ASSET_SOUND"
                                          : dragTexture ? "VT_ASSET_TEXTURE"
                                          : e.dragMesh  ? "VT_ASSET_MESH"
                                                        : "VT_ASSET_MAT";
                ImGui::SetDragDropPayload(
                    payloadType, e.abs.data(), e.abs.size() + 1, ImGuiCond_Once);

                ImGui::TextUnformatted(e.name.data());
                ImGui::Separator();

                ImGui::TextDisabled(dragSound     ? "Drop on a sound field"
                                    : dragTexture ? "Drop on a texture field"
                                    : e.dragMesh  ? "Drop on viewport to add scene reference"
                                                  : "Drop on viewport to assign material");

                ImGui::EndDragDropSource();
            }
        }
        if (hovered && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (e.vfilter >= 0) {
                ImGui::SetTooltip("View the %s collection.\n"
                                  "Double-click to open.",
                                  e.name.data());
            } else if (e.back) {
                ImGui::SetTooltip("Double-click to return.");
            } else {
                ImGui::SetTooltip("%s\n%s\n%s%s",
                                  e.name.data(),
                                  e.abs.data(),
                                  (registered != guidByAbs.end() && !registered->second.empty())
                                      ? registered->second.c_str()
                                      : "(no asset uuid)",
                                  changed ? "\nRecently updated on disk" : "");
            }
        }
        // Navigation chrome (back/collection) has no Delete menu.
        // Real assets use the same confirm dialog as the header.
        if (!e.back && e.vfilter < 0 && ImGui::BeginPopupContextItem("##assettile_ctx")) {
            // DCC link resolves manifest-derived tiles to their source.
            std::error_code dccEc;
            if (fs::is_regular_file(e.abs, dccEc) && !dccEc) {
                const std::string assetExt = fs::path(e.abs).extension().string();
                if (ImGui::MenuItem("Reimport",
                                    nullptr,
                                    false,
                                    !m_cookRunning &&
                                        (smvk::assets::IsMeshSourceFile(fs::path(e.abs)) ||
                                         assetExt == ".texture")))
                    ReimportAsset(e.abs);
                if (assetExt == ".terrain" &&
                    ImGui::MenuItem(
                        "Attach terrain to scene", nullptr, false, m_world && !m_cookRunning))
                    AttachTerrainAsset(e.abs);
                if (assetExt == ".tour") {
                    if (ImGui::MenuItem("Open prefab",
                                        nullptr,
                                        false,
                                        m_fullPrefabParentSnapshot.empty() && !m_prefab.dirty))
                        RequestOpenPrefab(e.abs);
                    if (ImGui::MenuItem("Open by the side"))
                        RequestPrefabBeside(e.abs);
                }
                if (ImGui::MenuItem("Open in DCC"))
                    OpenAssetInDcc(e.abs);
                if (ImGui::MenuItem("Link DCC source..."))
                    LinkAssetToDcc(e.abs);
                if (ImGui::MenuItem("Publish glTF", nullptr, false, !m_dccPublishRunning))
                    PublishAssetFromDcc(e.abs);
                if (ImGui::MenuItem("Unlink DCC source"))
                    UnlinkAssetFromDcc(e.abs);
                ImGui::Separator();
            }
            if (ImGui::MenuItem(
                    "Rename", nullptr, false, !m_cookRunning && m_assetsSelSet.size() <= 1))
                requestRename(e.abs);
            // MULTI-AWARE: deleting a tile that sits in a multi-
            // selection (>1) requests the WHOLE set (one confirm,
            // every plan executes); a single/unselected tile keeps
            // the single flow.
            const bool inSet = std::find(m_assetsSelSet.begin(), m_assetsSelSet.end(), e.abs) !=
                               m_assetsSelSet.end();
            if (ImGui::MenuItem(m_assetsSelSet.size() > 1 && inSet ? "Delete (selection)"
                                                                   : "Delete")) {
                m_assetsSel = e.abs;
                if (inSet && m_assetsSelSet.size() > 1)
                    tileDeleteMulti = true;
                else
                    tileDeleteRequested = e.abs;
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
        ImGui::PopID();
        ImGui::PopID();
        ImGui::PopID();
        ImGui::PopID();
    };
    const size_t visibleItems = grid.visible.size() - size_t(grid.hasBack);
    ImGui::TextDisabled("%zu item%s", visibleItems, visibleItems == 1 ? "" : "s");
    ImGuiListClipper rows;
    rows.Begin((int(grid.visible.size()) + cols - 1) / cols,
               tileH + ImGui::GetStyle().ItemSpacing.y);
    while (rows.Step()) {
        for (int row = rows.DisplayStart; row < rows.DisplayEnd; ++row) {
            for (int i = row * cols; i < (row + 1) * cols && i < int(grid.visible.size()); ++i) {
                if (i != row * cols)
                    ImGui::SameLine(0.0f, 4.0f);
                tile(*grid.visible[i], i);
            }
        }
    }
    if (grid.visible.empty())
        ImGui::TextDisabled(m_assetSearch.IsActive() ? "No matching assets" : "(empty folder)");
    ImGui::EndChild(); // ##assetgrid
    // MULTIDELETE on the Delete KEY while the grid holds the focus
    // (the key + the context menu are the two delete gestures).
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) &&
        ImGui::IsKeyPressed(ImGuiKey_F2) && m_assetsSelSet.size() == 1)
        requestRename(m_assetsSelSet.front());
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) &&
        ImGui::IsKeyPressed(ImGuiKey_Delete)) {
        if (m_assetsSelSet.size() > 1)
            tileDeleteMulti = true;
        else if (!m_assetsSel.empty())
            tileDeleteRequested = m_assetsSel;
    }
    // THE DEFERRED OPEN: the request records the plans + the flag
    // from the tile-menu / key paths (deeper or mid-close scopes);
    // the OPEN itself lives INSIDE DrawAssetDeleteModal, on the line
    // directly above the BeginPopupModal — the same function, the
    // same id stack BY CONSTRUCTION (no intervening statement can
    // ever shift the stack again).
    if (tileDeleteMulti && !m_assetsSelSet.empty())
        RequestAssetDelete(m_assetsSelSet.data(), m_assetsSelSet.size());
    else if (!tileDeleteRequested.empty())
        RequestAssetDelete(&tileDeleteRequested, 1);
    DrawAssetDeleteModal();
    // Popup is hosted at the same ID depth on every frame (outside
    // the grid child), including the context-menu request frame.
    if (openRename)
        ImGui::OpenPopup("Rename asset##browser");
    ui::PrepareSystemModal();
    if (ImGui::BeginPopupModal("Rename asset##browser",
                               nullptr,
                               ui::kSystemModalFlags | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ui::SystemModalCloseRequested())
            ImGui::CloseCurrentPopup();
        else {
            ImGui::TextDisabled("Renaming may break path-based references.");
            if (ImGui::IsWindowAppearing())
                ImGui::SetKeyboardFocusHere();
            const bool enter = ImGui::InputText(
                "Name", renameName, sizeof(renameName), ImGuiInputTextFlags_EnterReturnsTrue);
            if (enter || ImGui::Button("Rename")) {
                std::string result, err;
                if (RenameBrowserAsset(renameTarget, m_projectRoot, renameName, result, err)) {
                    const auto retarget = [&](std::string& path) {
                        if (path == renameTarget)
                            path = result;
                        else if (path.size() > renameTarget.size() &&
                                 path.compare(0, renameTarget.size(), renameTarget) == 0 &&
                                 path[renameTarget.size()] == '/')
                            path = result + path.substr(renameTarget.size());
                    };
                    retarget(m_assetsSel);
                    retarget(m_assetsAnchor);
                    retarget(m_assetsDir);
                    retarget(m_assetsExpandGltf);
                    for (auto& path : m_assetsSelSet)
                        retarget(path);
                    m_assetInspectPath.clear();
                    m_assetInspectMat.reset();
                    m_assetInspectMesh.reset();
                    m_assetInspectGiCook.reset();
                    m_assetInspectLmCook.reset();
                    if (m_assetDb.IsOpen()) {
                        smvk::cache::RescanStats stats;
                        std::string dbErr;
                        if (!m_assetDb.RescanProject(stats, dbErr))
                            Log("Rename: asset DB rescan failed: " + dbErr);
                    }
                    Log("Renamed asset to '" + result + "'.");
                    renameTarget.clear();
                    ImGui::CloseCurrentPopup();
                } else {
                    Log("Rename: " + err);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                renameTarget.clear();
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::EndChild(); // ##assets_root (non-scrolling header)
}

// THE delete request — ONE method, targets* + targetCount: the
// single delete is count 1; the multi passes the selection set. Each
// target validates (project containment, not the open scene,
// planable); the plans ride m_assetsDeletePending (a vector; a
// refused target logs + drops, the rest proceed) + the ONE confirm
// modal opens.

} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// A separate editable .tour definition is a separate WORLD, not a
// different namespace/selection mode in EditorApp's parent world.
// The host's ResourceManager and GPU device remain shared.
#include "editor_change_ui.h"
#include "editor_prefab_files.h"
#include "editor_prefab_sync.h"
#include "editor_secondary_view.h"
#include "editor_workshop.h"
#include "editor_world_session.h"
#include <Engine/Asset/tour.h>
#include <Engine/Scene/scene.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <glm/gtx/matrix_decompose.hpp>
#include <imgui_internal.h>
#include <source_import/asset_export.h>
#include <source_import/gltf.h>
#include <string>
#include <system_error>
#include <utility>

namespace editor {
namespace {
namespace fs = std::filesystem;
// Match the native ImGui close button's hit area without adding a content row.
// Title controls must be registered outside the window's scrolling clip rect.
bool TogglePreviewDock(bool docked, bool gallery, bool embedded) {
    auto* window = ImGui::GetCurrentWindow();
    auto title = window->TitleBarRect();
    if (embedded) {
        title.Min = ImGui::GetCursorScreenPos();
        title.Max = {title.Min.x + ImGui::GetContentRegionAvail().x,
                     title.Min.y + ImGui::GetFrameHeight()};
    }
    const float h = title.GetHeight();
    const auto center = ImVec2(title.Max.x - 1.5f * h, title.Min.y + .5f * h);
    const float r = .5f * h;
    const ImRect box(center.x - r, center.y - r, center.x + r, center.y + r);
    const auto id = window->GetID("##togglePreviewDock");
    ImGui::PushClipRect(title.Min, title.Max, false);
    bool hovered = false, held = false;
    bool pressed = ImGui::ItemAdd(box, id, nullptr, ImGuiItemFlags_NoNav) &&
                   ImGui::ButtonBehavior(box, id, &hovered, &held, ImGuiButtonFlags_NoNavFocus);
    auto* draw = window->DrawList;
    if (hovered) {
        draw->AddCircleFilled(
            center,
            r * .8f,
            ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered));
        ImGui::SetTooltip("%s",
                          docked    ? "Float pane"
                          : gallery ? "Return to exclusive view"
                                    : "Dock pane");
    }
    const auto color = ImGui::GetColorU32(ImGuiCol_Text);
    const auto at = [&](float x, float y) {
        return ImVec2(std::round(center.x + x * h), std::round(center.y + y * h));
    };
    if (docked) {
        draw->AddRect(at(-.23f, -.10f), at(.10f, .23f), color);
        draw->AddRectFilled(
            at(-.10f, -.23f), at(.23f, .10f), ImGui::GetColorU32(ImGuiCol_TitleBgActive));
        draw->AddRect(at(-.10f, -.23f), at(.23f, .10f), color);
    } else {
        draw->AddRect(at(-.25f, -.20f), at(.25f, .20f), color);
        draw->AddRectFilled(at(.03f, -.14f), at(.19f, .14f), color);
    }
    ImGui::PopClipRect();
    return pressed;
}
bool Finite(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
bool Near(const glm::mat4& a, const glm::mat4& b) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            if (std::abs(a[i][j] - b[i][j]) > 0.0005f)
                return false;
    return true;
}
bool DescendantOf(const ::tour::TransformHierarchy& scene, uint32_t n, uint32_t root) {
    for (size_t guard = 0; guard < scene.hierarchy.size(); ++guard) {
        if (n == root)
            return true;
        if (n >= scene.hierarchy.size())
            return false;
        const int p = scene.hierarchy[n].parent;
        if (p < 0)
            return false;
        n = uint32_t(p);
    }
    return false;
}
bool ReadTrs(const glm::mat4& mat, glm::vec3& t, glm::vec3& r, glm::vec3& s) {
    glm::vec3 skew;
    glm::vec4 perspective;
    glm::quat quaternion;
    if (!glm::decompose(mat, s, quaternion, t, skew, perspective))
        return false;
    r = glm::degrees(glm::eulerAngles(quaternion));
    return Finite(t) && Finite(r) && Finite(s);
}
bool SameSource(const std::string& a, const std::string& b) {
    std::error_code ec;
    const fs::path x = fs::weakly_canonical(fs::path(a), ec);
    if (ec)
        return fs::path(a).lexically_normal() == fs::path(b).lexically_normal();
    const fs::path y = fs::weakly_canonical(fs::path(b), ec);
    return !ec && x == y;
}
using prefab::FingerprintFile;
uint32_t PrefabSourceNode(const tour::World& world, uint32_t mergedNode) {
    if (world.pages.empty() || world.pageMergedNodes.empty())
        return UINT32_MAX;
    const auto& mapping = world.pageMergedNodes.front();
    const auto& source = world.pages.front()->m_hierarchy;
    for (uint32_t local = 0; local < mapping.size(); ++local)
        if (mapping[local] == mergedNode && ::tour::IsLiveSlot(source, local))
            return local;
    return UINT32_MAX;
}
} // namespace

// Entering full editor mode is deliberately a frame-boundary operation:
// the normal editor owns the entire scene toolset, viewport and history.
// A temporary .tour holds the PARENT's unsaved state without modifying it.
void EditorApp::RequestFullPrefabEdit(const std::string& path) {
    if (path.empty() || !m_fullPrefabParentSnapshot.empty())
        return;
    if (m_prefab.dirty) {
        m_prefab.error = "Save or Revert pane edits before full-scene editing.";
        return;
    }
    m_fullPrefabRequestedPath = path;
}

void EditorApp::RequestReturnFromPrefab(bool save) {
    if (m_fullPrefabParentSnapshot.empty())
        return;
    m_fullPrefabReturnRequested = true;
    m_fullPrefabReturnSave = save;
}

void EditorApp::ProcessFullPrefabNavigation() {
    if ((m_fullPrefabReturnRequested || !m_fullPrefabRequestedPath.empty()) &&
        !AllowHullReplacement()) {
        m_fullPrefabReturnRequested = false;
        m_fullPrefabRequestedPath.clear();
        return;
    }
    const auto restoreSelection = [&](uint32_t slot, std::vector<uint32_t> slots) {
        for (auto& id : slots)
            id = PageToWorld(id);
        const auto restored = editor::world_session::RestoreSelection(
            slot == UINT32_MAX ? slot : PageToWorld(slot),
            slots,
            m_world ? m_world->m_hierarchy.hierarchy.size() : 0);
        m_selected = restored.primary;
        m_selection = restored.nodes;
    };
    if (m_fullPrefabReturnRequested) {
        m_fullPrefabReturnRequested = false;
        if (m_fullPrefabParentSnapshot.empty())
            return;
        if (m_fullPrefabReturnSave && !SaveTour()) {
            Log("Prefab: save failed; staying in prefab edit mode.");
            return;
        }
        const std::string snapshot = m_fullPrefabParentSnapshot;
        const std::string target = m_fullPrefabParentTarget;
        const bool dirty = m_fullPrefabParentDirty;
        const std::vector<EditorCam> parentCameras = m_fullPrefabParentCameras;
        const std::vector<uint32_t> parentSelection = m_fullPrefabParentSelection;
        const uint32_t parentSelected = m_fullPrefabParentSelected;
        if (!OpenTourFile(snapshot, TourOpen::Snapshot)) {
            Log("Prefab: could not restore parent snapshot: " + snapshot);
            return;
        }
        m_tourPath = target;
        SetTourDirty(dirty);
        if (!parentCameras.empty())
            m_editorCams = parentCameras;
        restoreSelection(parentSelected, parentSelection);
        std::error_code ec;
        fs::remove(snapshot, ec);
        m_vpLayout = m_fullPrefabParentLayout;
        m_activeVp = m_fullPrefabParentViewport;
        std::snprintf(m_filterBuf, sizeof(m_filterBuf), "%s", m_fullPrefabParentFilter.c_str());
        m_outliner.invalidate();
        for (auto slot : m_fullPrefabParentExpanded)
            if (const auto node = PageToWorld(slot); node != UINT32_MAX)
                m_outliner.setOpen(m_world->m_hierarchy, node, true);
        m_revealNode = m_selected;
        m_fullPrefabParentExpanded.clear();
        m_fullPrefabParentReferences = {};
        m_fullPrefabParentSnapshot.clear();
        m_fullPrefabParentTarget.clear();
        m_fullPrefabParentCameras.clear();
        m_fullPrefabParentSelection.clear();
        m_fullPrefabParentSelected = UINT32_MAX;
        Log("Prefab: returned to parent scene (working edits restored).");
        return;
    }
    if (m_fullPrefabRequestedPath.empty())
        return;
    const std::string prefabPath = std::move(m_fullPrefabRequestedPath);
    m_fullPrefabRequestedPath.clear();
    if (m_cookRunning || m_bakeRunning || m_gizmoDragging || m_mapPainting || m_brushPressed ||
        m_transposeDrag || m_gameSession.Active()) {
        Log("Prefab: finish the active operation before opening a prefab.");
        return;
    }
    if (!InProjectDir(prefabPath)) {
        Log("Prefab: source must be inside the current project.");
        return;
    }
    if (!m_world || TourTarget().empty()) {
        if (!m_world && OpenTourFile(prefabPath)) {
            SetWorkspace(Workspace::World);
            m_filterBuf[0] = 0;
            m_focusPrefabTools = true;
        }
        return;
    }
    if (SameSource(prefabPath, TourTarget())) {
        Log("Prefab: this scene is already open in the main editor.");
        return;
    }
    if (m_prefab.dirty) {
        Log("Prefab: save/revert pending pane changes first.");
        return;
    }
    std::error_code ec;
    fs::path tmp = fs::temp_directory_path(ec);
    if (ec) {
        Log("Prefab: cannot obtain temporary directory.");
        return;
    }
    tmp /= "tourmaline_parent_" + tour::GenerateUuid() + ".tour";
    // Save a copy of the live document, preserving original path and
    // dirty flag. Never call CloseScene (which writes the parent file).
    const std::string previousTarget = TourTarget();
    const bool previousDirty = TourDirty();
    const std::vector<EditorCam> previousCameras = m_editorCams;
    // A reference unloaded in place can leave holes in the parent. Use
    // document slots across replays even if the rebuilt world is compact.
    std::vector<uint32_t> previousSelection;
    for (auto node : m_selection)
        if (const int slot = WorldToCluster(node); slot >= 0)
            previousSelection.push_back(uint32_t(slot));
    const uint32_t previousSelected = uint32_t(WorldToCluster(m_selected));
    if (!SaveTourTo(tmp.generic_string(), false, true)) {
        Log("Prefab: parent snapshot failed; nothing switched.");
        return;
    }
    m_fullPrefabParentLayout = m_vpLayout;
    m_fullPrefabParentViewport = m_activeVp;
    m_fullPrefabParentFilter = m_filterBuf;
    m_fullPrefabParentReferences = m_referenceLayout;
    m_fullPrefabParentExpanded.clear();
    m_outliner.forEachOpen(m_world->m_hierarchy, [&](uint32_t node) {
        if (const int slot = WorldToCluster(node); slot >= 0)
            m_fullPrefabParentExpanded.push_back(uint32_t(slot));
    });
    if (m_prefab.world)
        ClosePrefabWorld();
    m_showPrefabWindow = false;
    m_prefabRequestedPath.clear();
    if (!OpenTourFile(prefabPath)) {
        Log("Prefab: failed to open source; recovering parent snapshot.");
        // Do not silently discard the parent snapshot when recovery
        // fails: keep the file for manual recovery and report its path.
        if (!OpenTourFile(tmp.generic_string(), TourOpen::Snapshot)) {
            Log("Prefab: parent recovery failed; snapshot retained: " + tmp.generic_string());
            return;
        }
        m_tourPath = previousTarget;
        SetTourDirty(previousDirty);
        m_editorCams = previousCameras;
        restoreSelection(previousSelected, previousSelection);
        fs::remove(tmp, ec);
        return;
    }
    m_fullPrefabParentSnapshot = tmp.generic_string();
    m_fullPrefabParentTarget = previousTarget;
    m_fullPrefabParentDirty = previousDirty;
    m_fullPrefabParentCameras = previousCameras;
    m_fullPrefabParentSelection = previousSelection;
    m_fullPrefabParentSelected = previousSelected;
    SetWorkspace(Workspace::World);
    m_focusPrefabTools = true;
    m_vpLayout = 0;
    m_activeVp = 0;
    m_filterBuf[0] = 0;
    m_outliner.invalidate();
    ActivateTool(Tool::Select);
    m_selMode = SelMode::Mesh;
    const auto& scene = m_world->m_hierarchy;
    SetSelection(UINT32_MAX);
    for (uint32_t i = 0; i < scene.hierarchy.size(); ++i) {
        if (scene.hierarchy[i].parent >= 0 || !tour::IsLiveSlot(scene, i))
            continue;
        SetSelection(i);
        m_revealNode = i;
        m_outliner.setOpen(scene, i, true);
        break;
    }
    FrameAll();
    Log("Prefab: full editor mode for '" + prefabPath +
        "' (Save & Return or Discard & Return in File).");
}

// Average the joint cloud instead of assuming a particular DCC root or
// bone name. The armature can stay fixed while its pelvis travels.
static glm::vec3 PreviewCenterXZ(const tour::WorldPage& page) {
    const auto& transforms = page.m_hierarchy.globalTransform;
    glm::dvec3 sum(0);
    uint32_t count = 0;
    for (auto node : page.skeleton.joints) {
        if (node >= transforms.size())
            continue;
        const auto& p = transforms[node][3];
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            continue;
        sum += glm::dvec3(p);
        ++count;
    }
    if (!count)
        return {};
    glm::vec3 center(sum / double(count));
    // The draw applies the mesh instance transform after the skin palette.
    // In particular, imported models can carry a rotated or scaled basis.
    for (const auto& row : page.m_hierarchy.tables.meshes) {
        if (row.node < transforms.size() && row.mesh != UINT32_MAX &&
            page.GetMeshSkinStream(tour::WorldPageStaticMeshHandle::Mint(row.mesh))) {
            center = glm::vec3(transforms[row.node] * glm::vec4(center, 1));
            break;
        }
    }
    return {center.x, 0, center.z};
}

bool EditorApp::StartPrefabAnimation(const tour::Clip& clip, bool graph) {
    if (!m_prefab.world || !(clip.duration > 0) || !std::isfinite(clip.duration))
        return false;
    for (size_t i = 0; i < m_prefab.world->pages.size(); ++i) {
        auto& page = *m_prefab.world->pages[i];
        if (!page.hasSkeleton || !page.skeleton.Count())
            continue;
        StopPrefabAnimation();
        m_prefabAnimationClusterIndex = i;
        m_prefabAnimationRest = page.m_hierarchy.localTransform;
        m_previewBindCenter = PreviewCenterXZ(page);
        m_graphPose = graph;
        if (!graph) {
            m_prefabAnimationClip = clip;
            m_prefabAnimationSource = m_assetsSel;
            m_previewClipIndex = m_animationInspectClip;
            m_prefabTimeline = m_cueDraft;
            m_prefabTimeline.play(clip);
        }
        m_prefabAnimationPreview = true;
        m_showPrefabWindow = true;
        return true;
    }
    return false;
}

void EditorApp::RestorePreviewJoints() {
    if (!m_prefab.world || m_prefabAnimationClusterIndex >= m_prefab.world->pages.size())
        return;
    auto& h = m_prefab.world->pages[m_prefabAnimationClusterIndex]->m_hierarchy;
    if (h.localTransform.size() == m_prefabAnimationRest.size()) {
        for (auto joint : m_posedJoints)
            tour::SetLocalTransform(
                h, tour::MakeNodeHandle(h, joint), m_prefabAnimationRest[joint]);
        if (!m_posedJoints.empty())
            tour::recalculateGlobalTransforms(h);
    }
    m_posedJoints.clear();
}

void EditorApp::StopPrefabAnimation() {
    if (!m_prefabAnimationPreview)
        return;
    RestorePreviewJoints();
    m_graphPose = false;
    m_prefabAnimationPreview = false;
    m_prefabTimeline = {};
    m_prefabAnimationRest.clear();
    m_prefabAnimationSource.clear();
    m_prefabAnimationClip = {};
}

void EditorApp::SamplePrefabAnimation() {
    if (!m_prefabAnimationPreview || !m_prefab.world ||
        m_prefabAnimationClusterIndex >= m_prefab.world->pages.size())
        return;
    if (m_graphPose && !m_stateGraph.Player()) {
        StopPrefabAnimation();
        return;
    }
    auto& page = *m_prefab.world->pages[m_prefabAnimationClusterIndex];
    const auto* clip = m_graphPose ? m_stateGraph.PreviewClip() : &m_prefabAnimationClip;
    // A state may animate fewer joints than its predecessor, or none.
    // Restore only the last pose's targets. Leave unrelated edits intact.
    RestorePreviewJoints();
    if (!clip || page.m_hierarchy.localTransform.size() != m_prefabAnimationRest.size())
        return;
    for (const auto& track : clip->tracks)
        if (track.joint < m_prefabAnimationRest.size())
            m_posedJoints.push_back(track.joint);
    page.SampleAnimationAt(*clip,
                           m_graphPose ? m_stateGraph.Timeline().time : m_prefabTimeline.time);
}

void EditorApp::RequestOpenPrefab(const std::string& path) {
    RequestFullPrefabEdit(path);
}

void EditorApp::RequestPrefabBeside(const std::string& path) {
    if (path.empty())
        return;
    m_prefabDocked = true;
    m_showPrefabWindow = true;
    if (!m_prefab.path.empty() && SameSource(m_prefab.path, path))
        return;
    if (m_prefab.dirty) {
        m_prefab.error = "The current prefab has unsaved changes. "
                         "Save or Revert before opening another.";
        return;
    }
    ++m_tcpScene;
    m_prefabRequestedPath = path; // actual load at safe frame boundary
}

bool EditorApp::LoadPrefabWorld(const std::string& path) {
    std::error_code ec;
    const bool gallery = path == ":asset-gallery:";
    if (!gallery &&
        (fs::path(path).extension() != ".tour" || !fs::is_regular_file(fs::path(path), ec) || ec)) {
        m_prefab.error = "Prefab sources must be existing .tour files.";
        return false;
    }
    uint64_t sourceFingerprint = 0;
    if (!gallery && !FingerprintFile(path, sourceFingerprint)) {
        m_prefab.error = "Cannot read prefab source bytes.";
        return false;
    }
    tour::Doc doc;
    std::string err;
    std::vector<int> roots;
    if (gallery)
        doc = AuthorTools().gallery;
    else if (!tour::LoadTour(path, doc, err)) {
        m_prefab.error = "Cannot parse prefab: " + err;
        return false;
    }
    auto newWorld = tour::MakeProcess<tour::World>();
    tour::AllocateStaticVertexFmt(*m_context);
    tour::WorldPage& cluster = newWorld->LoadPage(*m_context);
    cluster.SetRetainUploads(true);
    addNode(cluster.m_hierarchy, -1, 0);
    std::vector<std::string> issues;
    smvk::MeshOptConfig opt{};
    smvk::MeshletConfig meshlets{};
    meshlets.enabled = true;
    (void)ApplySceneReferences(cluster,
                               doc,
                               gallery ? m_projectRoot
                                       : fs::path(path).parent_path().generic_string(),
                               m_context.get(),
                               nullptr,
                               nullptr,
                               opt,
                               meshlets,
                               0,
                               gallery ? &roots : nullptr,
                               &issues,
                               nullptr,
                               true,
                               nullptr,
                               m_texCacheAdapter.get(),
                               &m_guidResolver,
                               nullptr,
                               m_projectRoot);
    // Top-level .tour commands are separate from the recursively inlined
    // references. The same two-phase application is used by editor/cooker.
    std::string applyErr;
    if (!tour::ApplyTourToCluster(cluster, doc, &issues, &applyErr, false)) {
        m_prefab.error = "Prefab replay failed: " + applyErr;
        return false;
    }
    // The preview has its own texture pool. Gather the actual cookie
    // references after nested prefab and variant replay, once per URI.
    for (const auto& row : cluster.m_hierarchy.tables.lights) {
        const auto* light = cluster.lights.get(cluster.lights.getHandle(row.light));
        if (!light || light->cookieUri.empty() || cluster.FindTextureByUri(light->cookieUri))
            continue;
        const auto& uri = light->cookieUri;
        const auto file = (fs::path(m_projectRoot) / uri).lexically_normal();
        if (file.extension() != ".texture" || !InProjectDir(file.generic_string()))
            continue;
        std::string importError;
        if (smvk::assets::ImportTextureAssetToCluster(
                cluster, file, m_context.get(), importError, false, nullptr, uri)
                .empty())
            issues.push_back("Cannot preview light cookie " + uri + " " + importError);
    }
    for (const auto& issue : issues)
        Log("Prefab: " + issue, console::Level::Warning);
    if (gallery)
        ArrangeGallery(cluster, roots);
    m_context->FlushUploads();
    newWorld->ResolveAndFixup_pages();
    if (newWorld->m_hierarchy.hierarchy.empty()) {
        m_prefab.error = "Prefab has no drawable or editable scene nodes.";
        return false;
    }
    ClosePrefabWorld();
    m_galleryWorld = gallery;
    m_graphPose = false;
    m_posedJoints.clear();
    m_prefabAnimationPreview = false;
    m_prefabTimeline = {};
    m_prefabAnimationRest.clear();
    m_prefabAnimationSource.clear();
    m_prefab.path = path;
    m_prefab.sourceFingerprint = sourceFingerprint;
    m_prefab.document = doc;
    m_prefab.saved = doc;
    m_prefab.world = std::move(newWorld);
    m_prefab.savedLocals = m_prefab.world->m_hierarchy.localTransform;
    m_prefabPickBounds = {};
    m_prefab.selected = UINT32_MAX;
    for (uint32_t i = 0; i < m_prefab.world->m_hierarchy.hierarchy.size(); ++i)
        if (tour::IsLiveSlot(m_prefab.world->m_hierarchy, i)) {
            m_prefab.selected = i;
            break;
        }
    m_prefab.parentWitness = nullptr;
    m_prefab.parentOriginal.clear();
    m_prefab.parentApplied.clear();
    m_prefab.undo.clear();
    m_prefab.redo.clear();
    m_prefab.dirty = false;
    m_prefab.dragNode = UINT32_MAX;
    m_prefab.dragField = -1;
    m_prefab.error.clear();
    if (!issues.empty())
        m_prefab.error =
            std::to_string(issues.size()) + " load warning(s). See Console for details.";
    m_prefab.distance = 7.0f;
    m_prefab.orthographic = false;
    m_prefab.focus = glm::vec3(0.0f);
    // Fit the independent prefab camera to the source definition,
    // not to the parent world's overall bounds.
    const ::tour::Aabb bounds = m_prefab.world->ComputeSceneBounds();
    if (bounds.mx.x >= bounds.mn.x) {
        m_prefab.focus = (bounds.mn + bounds.mx) * 0.5f;
        m_prefab.distance = std::max(glm::length(bounds.mx - bounds.mn) * 1.35f, 1.5f);
        // Long weapons and the rest pose's arm span make the scene diagonal
        // a poor framing measure for an upright character.
        if (cluster.hasSkeleton && bounds.mx.y > bounds.mn.y) {
            const auto span = bounds.mx - bounds.mn;
            const auto extent = std::max(span.y, .6f * std::max(span.x, span.z));
            m_prefab.distance = std::max(extent * 1.72f, .25f);
            m_prefab.yaw = -.70f;
            m_prefab.pitch = .10f;
        }
    }
    if (gallery) {
        if (m_prefabDocked) {
            m_showViewportPanel = true;
            m_requestedPanel = "Viewport";
        }
        m_prefab.focus = {0, 1, 0};
        m_prefab.distance = 22;
        auto& t = AuthorTools();
        t.framing = t.available(t.pick) ? Workshop::Frame::Pick : Workshop::Frame::All;
        m_prefab.pitch = .52f;
        m_prefab.yaw = .1f;
        m_prefab.selected = UINT32_MAX;
    }
    m_showPrefabWindow = true;
    // The actual renderer is created by the boundary step, not by
    // DrawUI. A viewport never uploads/destroys GPU resources mid-record.
    return true;
}

void EditorApp::RestorePrefabPreview() {
    if (!m_world || m_prefab.parentWitness != m_world.get()) {
        m_prefab.parentOriginal.clear();
        m_prefab.parentApplied.clear();
        m_prefab.parentWitness = nullptr;
        return;
    }
    ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    bool changed = false;
    std::vector<uint32_t> nodes;
    nodes.reserve(m_prefab.parentOriginal.size());
    for (const auto& [node, original] : m_prefab.parentOriginal) {
        (void)original;
        nodes.push_back(node);
    }
    for (uint32_t node : nodes) {
        if (node >= scene.localTransform.size())
            continue;
        if (prefab_sync::RestoreOne(m_prefab.parentOriginal,
                                    m_prefab.parentApplied,
                                    node,
                                    scene.localTransform[node])) {
            ::tour::markAsChanged(scene, int(node));
            changed = true;
        }
    }
    if (changed)
        ::tour::recalculateGlobalTransforms(scene);
    m_prefab.parentOriginal.clear();
    m_prefab.parentApplied.clear();
    m_prefab.parentWitness = nullptr;
}
void EditorApp::ClosePrefabWorld() {
    m_galleryWorld = false;
    // Unsaved temporary source edits NEVER enter the parent .tour.
    RestorePrefabPreview();
    if (m_prefabTexture || m_retiredPrefabTexture)
        WaitForDeviceIdle();
    DropPrefabTexture(m_retiredPrefabTexture);
    DropPrefabTexture(m_prefabTexture);
    m_prefabRendererRenderable = false;
    if (!m_prefabComposeLogical.empty()) {
        m_rendergraph->FreeImageView(m_prefabComposeLogical);
        m_prefabComposeLogical = {};
        m_prefabComposePhysical = {};
    }
    if (m_prefabRenderer) {
        if (m_prefabRendererValid)
            m_prefabRenderer->onDetach();
        m_prefabRenderer.reset();
    }
    m_prefabRendererValid = false;
    m_graphPose = false;
    m_posedJoints.clear();
    m_prefabAnimationPreview = false;
    m_prefabTimeline = {};
    m_prefabAnimationRest.clear();
    m_prefabAnimationSource.clear();
    m_layerBrush = {};
    m_prefab.world.reset();
    m_prefab.path.clear();
    m_prefab.sourceFingerprint = 0;
    m_prefabRectFresh = false;
    m_prefabCanvasSize = ImVec2(0, 0);
    m_prefabRequestClose = false;
}

bool EditorApp::ParentHasTransformOverride(uint32_t node) const {
    for (size_t i = 0; i < m_historyCursor && i < m_history.size(); ++i) {
        const EditCmd& c = m_history[i];
        if (c.verb == EditVerb::TransformGesture &&
            std::any_of(c.transforms.begin(),
                        c.transforms.end(),
                        [node](const TransformChange& item) { return item.node == node; }))
            return true;
        if (c.node != node)
            continue;
        if (c.verb == EditVerb::Translate || c.verb == EditVerb::Rotate ||
            c.verb == EditVerb::Scale || c.verb == EditVerb::Parent)
            return true;
    }
    return false;
}

void EditorApp::SyncPrefabPreview() {
    if (!m_prefab.world || !m_world)
        return;
    ::tour::TransformHierarchy& parent = m_world->m_hierarchy;
    const ::tour::TransformHierarchy& source = m_prefab.world->m_hierarchy;
    if (!m_galleryWorld && m_prefab.parentWitness != m_world.get()) {
        m_prefab.parentWitness = m_world.get();
        m_prefab.parentOriginal.clear();
        m_prefab.parentApplied.clear();
    }
    // A clean preview has nothing to propagate. A revert is clean too,
    // but still owns temporary poses which must be restored.
    if (!m_prefab.dirty && m_prefab.parentApplied.empty())
        return;
    if (m_world->pageMergedNodes.empty())
        return;
    const auto& merged = m_world->pageMergedNodes.front();
    bool changed = false;
    // A name is a safe source->instance address only when it is unique.
    // Never guess between duplicate siblings: a future UUID remapper
    // can support that case without accidentally moving the wrong node.
    std::unordered_map<std::string, uint32_t> sourceCounts;
    std::unordered_map<std::string, uint32_t> sourceUuidCounts;
    for (uint32_t n = 0; n < source.hierarchy.size(); ++n) {
        if (!::tour::IsLiveSlot(source, n))
            continue;
        ++sourceCounts[::tour::getNodeName(source, int(n))];
        const std::string& uuid = GetNodeUuid(source, n);
        if (!uuid.empty())
            ++sourceUuidCounts[uuid];
    }
    for (size_t ri = 0; ri < m_references.size(); ++ri) {
        const auto& ref = m_references[ri];
        if (ref.root || !ref.enabled || m_referenceLayout.unloaded.contains(ri))
            continue;
        const auto* binding = m_referenceLayout.prefab(ri);
        if (!binding || !SameSource(PrefabSource(ri), m_prefab.path))
            continue;
        const uint32_t placeholder = RefPlaceholderNode(ri);
        if (placeholder == UINT32_MAX)
            continue;
        // The binding spans page-local nodes. Resolve that occurrence once,
        // never scan the whole parent hierarchy for every source transform.
        prefab_sync::UniqueNodes names, ids;
        for (uint32_t local = binding->firstNode; local < binding->nodeEnd && local < merged.size();
             ++local) {
            const uint32_t p = merged[local];
            if (p >= parent.hierarchy.size() || p >= parent.localTransform.size() ||
                !tour::IsLiveSlot(parent, p) || !DescendantOf(parent, p, placeholder))
                continue;
            names.add(tour::getNodeName(parent, int(p)), p);
            ids.add(GetNodeUuid(parent, p), p);
        }
        for (uint32_t n = 0; n < source.hierarchy.size(); ++n) {
            if (!::tour::IsLiveSlot(source, n) || n >= source.localTransform.size() ||
                n >= m_prefab.savedLocals.size())
                continue;
            const auto& wanted = source.localTransform[n];
            const auto& saved = m_prefab.savedLocals[n];
            const std::string sourceName = ::tour::getNodeName(source, int(n));
            const auto& sourceId = GetNodeUuid(source, n);
            const auto stableId = tour::PrefabNodeUuid(binding->scope, sourceId);
            // UUIDs survive node renames and are copied by World merge.
            // An ambiguous UUID within this occurrence MUST NOT fall back
            // to a name, which could silently update the wrong node.
            if (!stableId.empty() && sourceUuidCounts[sourceId] != 1)
                continue;
            const std::string expected =
                (ref.nameSpace.empty() ? ref.name : ref.nameSpace) + ":" + sourceName;
            const uint32_t byName =
                sourceCounts[sourceName] == 1 ? names.lookup(expected) : UINT32_MAX;
            uint32_t target = stableId.empty() ? byName : ids.lookup(stableId);
            // Only adopt a missing ID. A duplicate is ambiguous, and an
            // existing different identity must never be replaced.
            if (!stableId.empty() && !ids.contains(stableId) && byName != UINT32_MAX &&
                GetNodeUuid(parent, byName).empty()) {
                SetNodeUuidRaw(parent, byName, stableId);
                ids.add(stableId, byName);
                target = byName;
            }
            if (target == UINT32_MAX)
                continue;
            const uint32_t p = target;
            {
                if (prefab_sync::Apply(m_prefab.parentOriginal,
                                       m_prefab.parentApplied,
                                       p,
                                       saved,
                                       wanted,
                                       parent.localTransform[p],
                                       ParentHasTransformOverride(p))) {
                    ::tour::markAsChanged(parent, int(p));
                    changed = true;
                }
            }
        }
    }
    if (changed)
        ::tour::recalculateGlobalTransforms(parent);
}

void EditorApp::CapturePrefabUndo() {
    if (!m_prefab.world)
        return;
    if (m_prefab.undo.size() >= 96)
        m_prefab.undo.erase(m_prefab.undo.begin());
    m_prefab.undo.push_back({m_prefab.document, m_prefab.world->m_hierarchy.localTransform});
    m_prefab.redo.clear();
}
void EditorApp::PrefabUndo() {
    if (!m_prefab.world || m_prefab.undo.empty())
        return;
    m_prefab.redo.push_back({m_prefab.document, m_prefab.world->m_hierarchy.localTransform});
    auto previous = std::move(m_prefab.undo.back());
    m_prefab.undo.pop_back();
    m_prefab.document = std::move(previous.doc);
    RestorePrefabColors();
    m_prefab.world->m_hierarchy.localTransform = std::move(previous.locals);
    ::tour::MarkAllRootsChanged(m_prefab.world->m_hierarchy);
    ::tour::recalculateGlobalTransforms(m_prefab.world->m_hierarchy);
    m_prefab.dirty = true;
    SyncPrefabPreview();
}
void EditorApp::PrefabRedo() {
    if (!m_prefab.world || m_prefab.redo.empty())
        return;
    m_prefab.undo.push_back({m_prefab.document, m_prefab.world->m_hierarchy.localTransform});
    auto next = std::move(m_prefab.redo.back());
    m_prefab.redo.pop_back();
    m_prefab.document = std::move(next.doc);
    RestorePrefabColors();
    m_prefab.world->m_hierarchy.localTransform = std::move(next.locals);
    ::tour::MarkAllRootsChanged(m_prefab.world->m_hierarchy);
    ::tour::recalculateGlobalTransforms(m_prefab.world->m_hierarchy);
    m_prefab.dirty = true;
    SyncPrefabPreview();
}
void EditorApp::RevertPrefab() {
    if (!m_prefab.world)
        return;
    m_prefab.document = m_prefab.saved;
    RestorePrefabColors();
    m_prefab.world->m_hierarchy.localTransform = m_prefab.savedLocals;
    ::tour::MarkAllRootsChanged(m_prefab.world->m_hierarchy);
    ::tour::recalculateGlobalTransforms(m_prefab.world->m_hierarchy);
    m_prefab.undo.clear();
    m_prefab.redo.clear();
    m_prefab.dragNode = UINT32_MAX;
    m_prefab.dragField = -1;
    m_prefab.dirty = false;
    SyncPrefabPreview();
}

bool EditorApp::SavePrefab() {
    if (!m_prefab.world || m_prefab.path.empty())
        return false;
    uint64_t currentFingerprint = 0;
    if (m_prefab.sourceFingerprint == 0 || !FingerprintFile(m_prefab.path, currentFingerprint) ||
        currentFingerprint != m_prefab.sourceFingerprint) {
        m_prefab.error = "Prefab source changed on disk. Close and reopen it before saving.";
        return false;
    }
    std::string err;
    // Upgrade UUID-less legacy nodes only on an EXPLICIT successful Save.
    // Use the cluster-local -> merged map, never the fragile node-1
    // assumption: holes and recursive references may move merged IDs.
    tour::Doc candidate = m_prefab.document;
    struct MintedUuid {
        uint32_t clusterNode, mergedNode;
        std::string uuid;
    };
    std::vector<MintedUuid> minted;
    if (!m_prefab.world->pages.empty() && !m_prefab.world->pageMergedNodes.empty()) {
        const ::tour::TransformHierarchy& scene = m_prefab.world->m_hierarchy;
        const auto& mapping = m_prefab.world->pageMergedNodes[0];
        const auto missing = prefab_sync::LegacyIdentityCandidates(mapping, [&](uint32_t n) {
            return n != 0 && ::tour::IsLiveSlot(scene, n) && GetNodeUuid(scene, n).empty();
        });
        for (const auto& [local, merged] : missing) {
            const std::string id = tour::GenerateUuid();
            tour::Command command;
            command.verb = tour::Verb::SetUuid;
            command.node = local;
            command.uuid = id;
            command.name = ::tour::getNodeName(scene, int(merged));
            candidate.commands.push_back(std::move(command));
            minted.push_back({local, merged, id});
        }
    }
    const fs::path destination(m_prefab.path);
    if (!prefab::Publish(
            destination, candidate, {{m_prefab.path, m_prefab.sourceFingerprint}}, true, err)) {
        m_prefab.error = "Saving prefab. " + err;
        return false;
    }
    // The file replace succeeded: only now publish the newly authored
    // identities into both copies of this session's Scene metadata.
    if (!minted.empty()) {
        ::tour::TransformHierarchy& merged = m_prefab.world->m_hierarchy;
        ::tour::TransformHierarchy& local = m_prefab.world->pages[0]->m_hierarchy;
        for (const auto& id : minted) {
            SetNodeUuidRaw(merged, id.mergedNode, id.uuid);
            SetNodeUuidRaw(local, id.clusterNode, id.uuid);
        }
    }
    m_prefab.document = std::move(candidate);
    m_prefab.saved = m_prefab.document;
    m_prefab.savedLocals = m_prefab.world->m_hierarchy.localTransform;
    if (!FingerprintFile(destination, m_prefab.sourceFingerprint))
        m_prefab.sourceFingerprint = 0;
    NotifyAssetChanged(m_prefab.path,
                       AssetUpdates::Kind::Asset,
                       AssetUpdates::Source::Editor,
                       m_prefab.sourceFingerprint);
    // A successful source save means that preview poses are now the
    // durable source state. Future Revert must restore THIS version.
    prefab_sync::Commit(m_prefab.parentOriginal, m_prefab.parentApplied);
    m_prefab.dirty = false;
    m_prefab.error.clear();
    return true;
}
bool EditorApp::PrefabSetTRS(uint32_t node,
                             const glm::vec3& translation,
                             const glm::vec3& rotation,
                             const glm::vec3& scale) {
    if (!m_prefab.world || !Finite(translation) || !Finite(rotation) || !Finite(scale))
        return false;
    if (PrefabSourceNode(*m_prefab.world, node) == UINT32_MAX)
        return false;
    ::tour::TransformHierarchy& source = m_prefab.world->m_hierarchy;
    if (node >= source.localTransform.size() || !::tour::IsLiveSlot(source, node))
        return false;
    source.localTransform[node] = LocalMatrixFromTRS(translation, rotation, scale);
    ::tour::markAsChanged(source, int(node));
    ::tour::recalculateGlobalTransforms(source);
    m_prefab.dirty = true;
    SyncPrefabPreview();
    return true;
}
void EditorApp::UpdatePrefabBoundary(float dt) {
    ProcessFullPrefabNavigation();
    m_prefabRendererRenderable = false;
    if (m_prefabRequestClose) {
        if (m_prefab.dirty) {
            m_prefab.error = "Save or Revert unsaved prefab changes before closing.";
            m_showPrefabWindow = true;
            m_prefabRequestClose = false;
        } else {
            ClosePrefabWorld();
            return;
        }
    }
    if (!m_prefabRequestedPath.empty()) {
        const std::string path = std::move(m_prefabRequestedPath);
        m_prefabRequestedPath.clear();
        if (!m_prefab.dirty)
            (void)LoadPrefabWorld(path);
    }
    if (!m_prefab.world || !m_showPrefabWindow)
        return;
    if (!m_prefabRenderer) {
        auto renderer = tour::MakeProcess<tour::WorldRenderer>(*this);
        tour::WorldRendererConfig cfg = tour::WorldRendererConfig::All();
        cfg.ui = false;
        renderer->Configure(cfg, m_runConfig);
        renderer->SetBorrowedWorld(m_prefab.world.get());
        renderer->SetInlineOutput(true);
        if (!renderer->onAttach()) {
            m_prefab.error = "Prefab viewport renderer attach failed.";
            return;
        }
        m_prefabRenderer = std::move(renderer);
        m_prefabRendererValid = true;
        m_prefabMsaa = m_prefabRenderer->Passes().msaa;
        m_prefabSmaa = m_prefabRenderer->Passes().smaa;
        const auto& scene = m_prefab.world->m_hierarchy;
        if (m_galleryWorld ||
            (scene.tables.lights.empty() &&
             std::any_of(m_prefab.world->pages.begin(),
                         m_prefab.world->pages.end(),
                         [](const auto& page) { return page && page->hasSkeleton; }))) {
            // Neutral inspection of a bare rig. Preserve authored scene lights.
            auto look = scene.renderSettings;
            look.autoExposure = false;
            if (m_galleryWorld)
                look.manualExposure = .00018f;
            else
                look.manualExposure *= .42f;
            look.bloomEnabled = false;
            look.motionBlurEnabled = false;
            look.dofEnabled = false;
            m_prefabRenderer->PushPostfxEnv(look, scene.environment);
            // The neutral rig preset seeds AA too. Reapply explicit launch
            // settings, then enforce the secondary renderer's RT restrictions.
            m_prefabRenderer->ApplyHeadlessPostfxOverrides();
        }
        m_prefabRenderer->PushRenderQuality(SecondaryQuality(m_renderQuality));
    }
    auto& passes = m_prefabRenderer->Passes();
    if (passes.msaa != (m_prefabMsaa && m_litPreview.aa) ||
        passes.smaa != (m_prefabSmaa && m_litPreview.aa)) {
        passes.msaa = m_prefabMsaa && m_litPreview.aa;
        passes.smaa = m_prefabSmaa && m_litPreview.aa;
        m_prefabRenderer->NotifyCameraCut();
    }
    // TRS, undo, redo and revert already sync their changes. Only a
    // rebound parent needs a second application at the frame boundary.
    if (m_prefab.parentWitness != m_world.get())
        SyncPrefabPreview();
    const glm::vec3 offset(std::cos(m_prefab.pitch) * std::sin(m_prefab.yaw),
                           std::sin(m_prefab.pitch),
                           std::cos(m_prefab.pitch) * std::cos(m_prefab.yaw));
    glm::vec3 focus = m_prefab.focus;
    m_prefabRenderer->SetSceneFovY(45.0f);
    m_prefabRenderer->SetOrthoHalfHeight(
        m_prefab.orthographic ? m_prefab.distance * std::tan(glm::radians(22.5f)) : 0.f);
    m_prefabRenderer->SetSelectedNode(m_prefab.selected);
    if (m_prefabAnimationPreview && m_prefabAnimationClusterIndex < m_prefab.world->pages.size()) {
        if (!m_graphPose)
            m_prefabTimeline.advance(m_prefabAnimationClip, dt);
        SamplePrefabAnimation();
        // Derive the target from this sample, never the previous camera.
        // Backward seeks and loop wraps must frame the same pose identically.
        if (m_prefabAnimationPreview && m_followPreviewMotion)
            focus += PreviewCenterXZ(*m_prefab.world->pages[m_prefabAnimationClusterIndex]) -
                     m_previewBindCenter;
        // The renderer performs skinning with the already evaluated pose.
        // Zero dt keeps the shader clock from advancing a second time (the
        // clip is sampled manually above; world timing is application-owned
        // since the #423 refactor).
        tour::WorldRenderTiming timing{};
        timing.shaderTimeSeconds = m_prefabShaderTime;
        m_prefabRenderer->SetNextRenderTiming(timing);
    } else {
        m_prefabShaderTime += dt;
        tour::WorldRenderTiming timing{};
        timing.shaderTimeSeconds = m_prefabShaderTime;
        timing.shaderDeltaSeconds = dt;
        timing.presentationDeltaSeconds = dt;
        m_prefabRenderer->SetNextRenderTiming(timing);
    }
    const glm::vec3 eye = focus + offset * std::max(m_prefab.distance, 0.15f);
    m_prefabRenderer->CameraPositioner().lookAt(eye, focus, glm::vec3(0, 1, 0));
    const float width = m_prefabRectMax.x - m_prefabRectMin.x;
    const float height = m_prefabRectMax.y - m_prefabRectMin.y;
    if (width < 48 || height < 48)
        return;
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        if (m_prefabCanvasSize.x < 8 || std::abs(width - m_prefabCanvasSize.x) > 16 ||
            std::abs(height - m_prefabCanvasSize.y) > 16)
            m_prefabCanvasSize = ImVec2(width, height);
    }
    const auto before = m_prefabRenderer->InlineTargetExtent();
    const auto swap = m_swapchain->GetExtent();
    const smvk::Extent2D target{
        std::min(std::max(uint32_t(m_prefabCanvasSize.x), 64u), std::max(64u, swap.width)),
        std::min(std::max(uint32_t(m_prefabCanvasSize.y), 64u), std::max(64u, swap.height))};
    if (!m_prefabRenderer->EnsureInlineExtent(target))
        return;
    const auto after = m_prefabRenderer->InlineTargetExtent();
    if (before.width != after.width || before.height != after.height)
        m_wysiwygBoundaryQuiesce = true; // after-present safety gate
    m_prefabRendererRenderable = true;
}

void EditorApp::RenderPrefabLayer(smvk::Framebuffer& fb, smvk::Extent2D extent) {
    if (!m_prefabRendererRenderable || !m_prefabRectFresh || !m_prefabRendererValid ||
        !m_prefabRenderer)
        return;
    tour::ElementFrame frame{};
    frame.fb = &fb;
    frame.swapExtent = extent;
    frame.layer = tour::LayerRect::Full();
    m_prefabRenderer->RenderLayerInto(frame);
}

// Draw in the child window so the brush ring, popups and detached windows
// all stack above the image. Publish the layout before the ImGui pass.
void EditorApp::DrawPrefabImage(ImVec2 origin, ImVec2 size) {
    if (!m_prefabRendererRenderable || !m_prefabRenderer || !m_prefabRendererValid ||
        !m_prefabRectFresh)
        return;
    const auto view = m_prefabRenderer->InlineTargetView();
    if (view.empty())
        return;
    if (view != m_prefabComposePhysical) {
        // Old UI descriptors can still be in flight. Retire on the
        // existing resize boundary after presentation, never per stroke.
        if (m_prefabTexture) {
            m_retiredPrefabTexture = std::exchange(m_prefabTexture, ImTextureID{});
            m_wysiwygBoundaryQuiesce = true;
        }
        if (!m_prefabComposeLogical.empty())
            m_rendergraph->FreeImageView(m_prefabComposeLogical);
        m_prefabComposeLogical = m_rendergraph->AddExternalImageView(
            view, m_prefabRenderer->InlineTargetFormat(), "prefabInlineSource");
        m_prefabComposePhysical = view;
    }
    if (m_prefabComposeLogical.empty())
        return;
    if (!m_prefabTexture)
        m_prefabTexture = RegisterPreviewImage(view);
    if (!m_prefabTexture)
        return;
    smvk::ImageSyncRequest read{};
    read.layout = smvk::ImageLayout::ShaderReadOnlyOptimal;
    read.barrierMasks.stageMask = smvk::PipelineStageBit_Fragment;
    read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
    m_rendergraph->AddComputePass("PrefabPreviewRelease")
        .AddImageHint(m_prefabComposeLogical, read)
        .SetRecordFn(&smvk::RecordNoop);
    ImGui::GetWindowDrawList()->AddImage(
        m_prefabTexture, origin, ImVec2(origin.x + size.x, origin.y + size.y));
}

void EditorApp::DrawPrefabWindow() {
    if (!m_showPrefabWindow) {
        m_prefabRectFresh = false;
        return;
    }
    // Default to a real two-world side-by-side authoring layout.
    // Floating mode remains available (e.g. when editing on 2 monitors
    // or when the host is showing a quad world viewport).
    // Dock-era stage: the dock Viewport window's rect IS the free
    // central stage between the docked panels (the manual
    // m_outlinerW/m_inspectorW members died with the dockable rework;
    // panels hidden simply leaves the dock viewport covering more).
    const float stageX = m_dockViewportRect.x;
    const float stageW = m_dockViewportRect.w;
    const auto* main = ImGui::GetMainViewport();
    const float assetWidth = m_workspace != Workspace::World && m_prefabDocked
                                 ? AssetPreviewWidth(main->WorkSize.x)
                                 : 0.f;
    const bool dock = assetWidth > 0 || (m_workspace == Workspace::World && m_prefabDocked &&
                                         m_vpLayout == 0 && stageW >= 600.f);
    const bool exclusive = m_galleryWorld && m_prefabDocked;
    if (!exclusive && assetWidth > 0) {
        ImGui::SetNextWindowViewport(main->ID);
        ImGui::SetNextWindowPos({main->WorkPos.x + main->WorkSize.x - assetWidth, main->WorkPos.y},
                                ImGuiCond_Always);
        ImGui::SetNextWindowSize({assetWidth, main->WorkSize.y}, ImGuiCond_Always);
    } else if (!exclusive && dock) {
        const float offset = std::floor(stageW * .5f);
        ImGui::SetNextWindowPos(ImVec2(stageX + offset, m_dockViewportRect.y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(stageW - offset, m_dockViewportRect.h), ImGuiCond_Always);
    } else if (!exclusive)
        ImGui::SetNextWindowSize(ImVec2(960, 575), ImGuiCond_FirstUseEver);
    bool showing = m_showPrefabWindow;
    const bool animationView = m_workspace == Workspace::Animation ||
                               m_workspace == Workspace::Graph || m_prefabAnimationPreview;
    const auto title = std::string(m_galleryWorld  ? "Asset gallery"
                                   : animationView ? "Animation preview"
                                                   : "Prefab World") +
                       (m_galleryWorld || m_prefab.path.empty()
                            ? ""
                            : " - " + fs::path(m_prefab.path).filename().string()) +
                       (!animationView && m_prefab.dirty ? " *" : "") +
                       (exclusive        ? "###galleryExclusive"
                        : m_galleryWorld ? "###galleryFloat"
                                         : "###prefabWorld");
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse;
    if (dock || exclusive)
        flags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
    if (exclusive)
        flags |= ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;
    if (exclusive) {
        if (!ImGui::BeginChild("##galleryStage",
                               {},
                               ImGuiChildFlags_None,
                               ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImGui::EndChild();
            return;
        }
        const auto start = ImGui::GetCursorScreenPos();
        const auto pad = ImGui::GetStyle().FramePadding;
        if (ImGui::CloseButton(
                ImGui::GetID("##closeGallery"),
                {start.x + ImGui::GetContentRegionAvail().x - ImGui::GetFontSize() - pad.x,
                 start.y + pad.y}))
            showing = false;
    } else if (!ImGui::Begin(title.c_str(), &showing, flags)) {
        ImGui::End();
        m_showPrefabWindow = showing;
        m_prefabRectFresh = false;
        if (!showing) {
            if (m_prefab.dirty) {
                m_prefab.error = "Save or Revert unsaved prefab changes before closing.";
                m_showPrefabWindow = true;
            } else
                m_prefabRequestClose = true;
        }
        return;
    }
    m_showPrefabWindow = showing;
    if (!showing) {
        if (m_prefab.dirty) {
            m_showPrefabWindow = true;
            m_prefab.error = "Save or Revert unsaved prefab changes before closing.";
        } else
            m_prefabRequestClose = true;
    }
    if (m_prefab.world) {
        if (TogglePreviewDock(m_prefabDocked, m_galleryWorld, exclusive)) {
            m_prefabDocked = !m_prefabDocked;
            if (m_galleryWorld && m_prefabDocked) {
                m_showViewportPanel = true;
                m_requestedPanel = "Viewport";
            }
        }
        if (m_galleryWorld)
            DrawGalleryStrip();
        else if (!animationView) {
            {
                ui::PendingChange marker(m_prefab.dirty);
                ImGui::TextUnformatted(
                    marker.label(fs::path(m_prefab.path).filename().string()).c_str());
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", m_prefab.path.c_str());
            if (ImGui::Button("Edit in main editor")) {
                RequestFullPrefabEdit(m_prefab.path);
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Use the full outliner, inspector, gizmos and scene tools. "
                                  "The current scene is snapshotted; File > Save prefab & return "
                                  "restores it without losing pending changes.");
            ImGui::SameLine();
            if (ui::SaveChanges(m_prefab.dirty, "Save prefab"))
                SavePrefab();
            ImGui::SameLine();
            ImGui::BeginDisabled(m_prefab.undo.empty());
            if (ImGui::Button("Undo"))
                PrefabUndo();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(m_prefab.redo.empty());
            if (ImGui::Button("Redo"))
                PrefabRedo();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!m_prefab.dirty);
            if (ImGui::Button("Revert unsaved"))
                RevertPrefab();
            ImGui::EndDisabled();
            ImGui::Separator();
            DrawLayerBrush();
        }
        const auto available = ImGui::GetContentRegionAvail();
        const bool stacked = assetWidth > 0 || available.x < 660.f || available.y > available.x;
        if (m_prefabAnimationPreview &&
            (m_workspace == Workspace::Animation || m_workspace == Workspace::Graph)) {
            if (ImGui::Button("Stop preview##pose"))
                StopPrefabAnimation();
            ImGui::SameLine();
            ImGui::Checkbox("Follow motion", &m_followPreviewMotion);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Track horizontal travel. Turn off to inspect movement against the ground.");
        } else if (m_graphPose) {
            ImGui::TextDisabled("Pose follows the state graph timeline.");
            if (ImGui::Button("Stop graph preview"))
                StopPrefabAnimation();
        } else if (m_prefabAnimationPreview) {
            ImGui::SeparatorText("Animation preview");
            ImGui::TextWrapped("%s", m_prefabAnimationClip.name.c_str());
            ImGui::TextDisabled("Preview only - changes are not saved to the prefab");
            ImGui::PushID("prefabTransport");
            m_prefabTimeline.draw(m_prefabAnimationClip);
            if (ImGui::Button("Stop preview"))
                StopPrefabAnimation();
            ImGui::PopID();
        } else if (animationView) {
            ImGui::TextDisabled("Select a clip to preview");
        }
        ImGui::Separator();
        if (m_galleryWorld && m_showGallery) {
            const float width = std::min(ImGui::GetFontSize() * 20.f, available.x * .34f);
            if (ImGui::BeginChild("##galleryList", {width, 0}, true))
                DrawGallery();
            ImGui::EndChild();
            ImGui::SameLine();
        }
        const float side = std::clamp(ImGui::GetContentRegionAvail().x * 0.42f, 175.0f, 360.0f);
        const float panelH = std::max(140.0f, ImGui::GetContentRegionAvail().y);
        ImGui::BeginChild("##prefabView",
                          ImVec2(animationView || m_galleryWorld || stacked ? 0.f : -side - 6.0f,
                                 !m_galleryWorld && !animationView && stacked
                                     ? std::max(135.f, panelH * .66f)
                                     : panelH),
                          true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 size = ImGui::GetContentRegionAvail();
        if (size.x > 8 && size.y > 8) {
            m_prefabRectMin = origin;
            m_prefabRectMax = ImVec2(origin.x + size.x, origin.y + size.y);
            m_prefabRectFresh = true;
        } else
            m_prefabRectFresh = false;
        DrawPrefabImage(origin, size);
        ImGui::InvisibleButton("##prefabOrbit",
                               ImVec2(std::max(1.0f, size.x), std::max(1.0f, size.y)));
        const bool hovered = ImGui::IsItemHovered();
        const bool compass = DrawCameraCompass(orientation::Target::Prefab, 0, origin, size);
        bool revealPick = false;
        if (!compass && hovered) {
            if (!animationView && !ImGui::GetIO().KeyAlt && m_prefabRendererRenderable &&
                m_prefabRenderer && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && size.x > 8 &&
                size.y > 8) {
                const auto mouse = ImGui::GetMousePos();
                glm::vec3 eye{};
                const auto dir = MouseRay(mouse.x - origin.x,
                                          mouse.y - origin.y,
                                          {uint32_t(size.x), uint32_t(size.y)},
                                          m_prefabRenderer->OverlayViewProjection(),
                                          eye);
                auto& world = *m_prefab.world;
                const auto hit =
                    PickWorldRay(world, PickCandidatesFor(world, m_prefabPickBounds), eye, dir);
                m_prefab.selected = hit ? hit->node : UINT32_MAX;
                if (m_galleryWorld) {
                    SelectGalleryNode(hit ? PrefabSourceNode(world, hit->node) : UINT32_MAX);
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        AuthorTools().framing = Workshop::Frame::Pick;
                }
                revealPick = hit.has_value();
                if (revealPick)
                    m_prefab.filter[0] = 0;
            }
            if (!m_galleryWorld && ImGui::IsMouseDragging(ImGuiMouseButton_Right)) {
                const auto& io = ImGui::GetIO();
                if (io.KeyCtrl)
                    m_prefab.distance *= DragScale(io.MouseDelta.y);
                else {
                    m_prefab.yaw -= io.MouseDelta.x * .008f;
                    m_prefab.pitch =
                        std::clamp(m_prefab.pitch + io.MouseDelta.y * .008f, -1.4f, 1.4f);
                }
            }
            if (!m_galleryWorld)
                m_prefab.distance = std::clamp(
                    m_prefab.distance * std::pow(0.88f, ImGui::GetIO().MouseWheel), .25f, 500.0f);
        }
        if (m_galleryWorld && m_prefabRectFresh)
            AuthorTools().camera(*this, size, hovered && !compass);
        if (!m_galleryWorld && !animationView && !compass)
            DrawLayerCursor(origin, size);
        ImGui::EndChild();
        if (animationView || m_galleryWorld) {
            if (!m_prefab.error.empty())
                ImGui::TextWrapped("%s", m_prefab.error.c_str());
            if (exclusive)
                ImGui::EndChild();
            else
                ImGui::End();
            return;
        }
        if (!stacked)
            ImGui::SameLine();
        ImGui::BeginChild("##prefabInspector", ImVec2(-1, stacked ? 0.f : panelH), true);
        ImGui::TextDisabled("Prefab Outliner");
        const ::tour::TransformHierarchy& source = m_prefab.world->m_hierarchy;
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint(
            "##prefabFilter", "Filter prefab nodes...", m_prefab.filter, sizeof(m_prefab.filter));
        if (ImGui::BeginChild("##prefabTree", ImVec2(-1, 190), true)) {
            // Match the main Outliner's parent/child structure, expand
            // arrows, selection highlighting and filtered flat results.
            // Nodes keep their own prefab-local selection identity.
            const auto drawNode = [&](auto&& self, uint32_t i) -> void {
                if (i >= source.hierarchy.size() || !::tour::IsLiveSlot(source, i))
                    return;
                ImGui::PushID(int(i));
                std::string name = ::tour::getNodeName(source, int(i));
                if (name.empty())
                    name = "(node)";
                bool hasChildren = false;
                for (int child = source.hierarchy[i].firstChild; child >= 0;
                     child = source.hierarchy[child].nextSibling) {
                    if (::tour::IsLiveSlot(source, uint32_t(child))) {
                        hasChildren = true;
                        break;
                    }
                }
                ImGuiTreeNodeFlags flags =
                    ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick;
                if (m_prefab.selected == i)
                    flags |= ImGuiTreeNodeFlags_Selected;
                if (!hasChildren)
                    flags |= ImGuiTreeNodeFlags_Leaf;
                if (hasChildren && revealPick && DescendantOf(source, m_prefab.selected, i))
                    ImGui::SetNextItemOpen(true);
                if (hasChildren && source.hierarchy[i].parent == -1)
                    flags |= ImGuiTreeNodeFlags_DefaultOpen;
                const bool opened = ImGui::TreeNodeEx((name + "###prefabNode").c_str(), flags);
                if (revealPick && m_prefab.selected == i)
                    ImGui::SetScrollHereY();
                if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                    m_prefab.selected = i;
                if (opened) {
                    for (int child = source.hierarchy[i].firstChild; child >= 0;
                         child = source.hierarchy[child].nextSibling)
                        self(self, uint32_t(child));
                    ImGui::TreePop();
                }
                ImGui::PopID();
            };
            if (m_prefab.filter[0]) {
                for (uint32_t i = 0; i < source.hierarchy.size(); ++i) {
                    if (!::tour::IsLiveSlot(source, i))
                        continue;
                    std::string name = ::tour::getNodeName(source, int(i));
                    if (name.find(m_prefab.filter) == std::string::npos)
                        continue;
                    ImGui::PushID(int(i));
                    if (ImGui::Selectable((name.empty() ? "(node)" : name).c_str(),
                                          m_prefab.selected == i))
                        m_prefab.selected = i;
                    ImGui::PopID();
                }
            } else {
                // FLAT SCENE: top level = every live ROOT (parent == -1),
                // not the children of node 0 (the synthetic world root is
                // gone; node 0 is regular content and renders itself).
                for (uint32_t n = 0; n < uint32_t(source.hierarchy.size()); ++n) {
                    if (source.hierarchy[n].parent != -1 || !::tour::IsLiveSlot(source, n))
                        continue;
                    drawNode(drawNode, n);
                }
            }
        }
        ImGui::EndChild();
        const uint32_t node = m_prefab.selected;
        const uint32_t sourceNode = PrefabSourceNode(*m_prefab.world, node);
        if (node < source.localTransform.size() && ::tour::IsLiveSlot(source, node) &&
            sourceNode != UINT32_MAX) {
            glm::vec3 t, r, sc;
            if (ReadTrs(source.localTransform[node], t, r, sc)) {
                ImGui::TextWrapped("%s  %s",
                                   FindMesh(source, node) ? "Mesh" : "Transform",
                                   tour::getNodeName(source, int(node)).c_str());
                glm::vec3 saved[3]{};
                const bool compare =
                    m_prefab.dirty && node < m_prefab.savedLocals.size() &&
                    ReadTrs(m_prefab.savedLocals[node], saved[0], saved[1], saved[2]);
                auto editField = [&](int field, const char* label, glm::vec3& value, float speed) {
                    float data[3] = {value.x, value.y, value.z};
                    const bool changed = ImGui::DragFloat3(label, data, speed);
                    ui::PendingBar(compare && glm::any(glm::greaterThan(
                                                  glm::abs(glm::vec3(data[0], data[1], data[2]) -
                                                           saved[field]),
                                                  glm::vec3(1.e-4f))));
                    if (changed) {
                        if (m_prefab.dragNode != node || m_prefab.dragField != field) {
                            CapturePrefabUndo();
                            m_prefab.dragNode = node;
                            m_prefab.dragField = field;
                        }
                        const glm::vec3 next(data[0], data[1], data[2]);
                        if (field == 0)
                            t = next;
                        if (field == 1)
                            r = next;
                        if (field == 2)
                            sc = next;
                        PrefabSetTRS(node, t, r, sc);
                    }
                    if (ImGui::IsItemDeactivatedAfterEdit() && m_prefab.dragNode == node &&
                        m_prefab.dragField == field) {
                        tour::Command cmd;
                        cmd.node = sourceNode;
                        cmd.name = ::tour::getNodeName(source, int(node));
                        cmd.uuid = GetNodeUuid(source, node); // persist stable target identity
                        cmd.verb = field == 0   ? tour::Verb::SetTranslate
                                   : field == 1 ? tour::Verb::SetRotate
                                                : tour::Verb::SetScale;
                        glm::vec3 curT, curR, curS;
                        if (ReadTrs(source.localTransform[node], curT, curR, curS)) {
                            cmd.vec = field == 0 ? curT : field == 1 ? curR : curS;
                            m_prefab.document.commands.push_back(std::move(cmd));
                        }
                        m_prefab.dragField = -1;
                        m_prefab.dragNode = UINT32_MAX;
                    }
                };
                editField(0, "Translate", t, .04f);
                editField(1, "Rotate", r, .6f);
                editField(2, "Scale", sc, .012f);
            }
        } else if (node < source.localTransform.size() && ::tour::IsLiveSlot(source, node))
            ImGui::TextDisabled("Nested reference content is read-only here.\n"
                                "Open it as its own prefab to edit its source.");
        else
            ImGui::TextDisabled("Select a node to edit.");
        ImGui::Separator();
        ImGui::TextWrapped("Right drag orbits. Ctrl + right drag or wheel zooms. "
                           "Edits preview live in the parent world. "
                           "Parent instance overrides take precedence.");
        ImGui::EndChild();
    } else {
        m_prefabRectFresh = false;
        ImGui::TextDisabled("Choose a .tour scene in the Reference editor,"
                            " then click Edit prefab...");
    }
    if (!m_prefab.error.empty())
        ImGui::TextColored(ImVec4(1, .45f, .4f, 1), "%s", m_prefab.error.c_str());
    ImGui::End();
}
} // namespace editor

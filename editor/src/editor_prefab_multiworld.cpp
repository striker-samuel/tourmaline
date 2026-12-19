// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// A separate editable .tour definition is a separate WORLD, not a
// different namespace/selection mode in EditorApp's parent world.
// The host's ResourceManager and GPU device remain shared.
#include "editor_app.h"
#include "editor_controls.h"
#include "editor_prefab_sync.h"
#include "editor_secondary_view.h"
#include "editor_world_session.h"
#include <Engine/Asset/tour.h>
#include <Engine/Scene/scene.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <glm/gtx/matrix_decompose.hpp>
#include <source_import/gltf.h>
#include <string>
#include <system_error>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace editor {
namespace {
namespace fs = std::filesystem;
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
bool FingerprintFile(const fs::path& path, uint64_t& fingerprint) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return false;
    uint64_t hash = 14695981039346656037ull;
    char bytes[65536];
    while (input) {
        input.read(bytes, sizeof(bytes));
        const std::streamsize count = input.gcount();
        for (std::streamsize i = 0; i < count; ++i) {
            hash ^= static_cast<uint8_t>(bytes[i]);
            hash *= 1099511628211ull;
        }
    }
    if (!input.eof())
        return false;
    fingerprint = hash;
    return true;
}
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
        if (!OpenTourFile(snapshot)) {
            Log("Prefab: could not restore parent snapshot: " + snapshot);
            return;
        }
        m_tourPath = target;
        m_tourDirty = dirty;
        if (!parentCameras.empty())
            m_editorCams = parentCameras;
        const auto restored = editor::world_session::RestoreSelection(
            parentSelected, parentSelection, m_world ? m_world->m_hierarchy.hierarchy.size() : 0);
        m_selected = restored.primary;
        m_selection = restored.nodes;
        std::error_code ec;
        fs::remove(snapshot, ec);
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
    if (!m_world || TourTarget().empty() || m_cookRunning) {
        Log("Prefab: open a scene and finish cooking before editing a prefab.");
        return;
    }
    if (!InProjectDir(prefabPath)) {
        Log("Prefab: source must be inside the current project.");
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
    const bool previousDirty = m_tourDirty;
    const std::vector<EditorCam> previousCameras = m_editorCams;
    const std::vector<uint32_t> previousSelection = m_selection;
    const uint32_t previousSelected = m_selected;
    if (!SaveTourTo(tmp.generic_string(), false, true)) {
        Log("Prefab: parent snapshot failed; nothing switched.");
        return;
    }
    if (m_prefab.world)
        ClosePrefabWorld();
    m_showPrefabWindow = false;
    m_prefabRequestedPath.clear();
    if (!OpenTourFile(prefabPath)) {
        Log("Prefab: failed to open source; recovering parent snapshot.");
        // Do not silently discard the parent snapshot when recovery
        // fails: keep the file for manual recovery and report its path.
        if (!OpenTourFile(tmp.generic_string())) {
            Log("Prefab: parent recovery failed; snapshot retained: " + tmp.generic_string());
            return;
        }
        m_tourPath = previousTarget;
        m_tourDirty = previousDirty;
        m_editorCams = previousCameras;
        const auto restored = editor::world_session::RestoreSelection(
            previousSelected,
            previousSelection,
            m_world ? m_world->m_hierarchy.hierarchy.size() : 0);
        m_selected = restored.primary;
        m_selection = restored.nodes;
        fs::remove(tmp, ec);
        return;
    }
    m_fullPrefabParentSnapshot = tmp.generic_string();
    m_fullPrefabParentTarget = previousTarget;
    m_fullPrefabParentDirty = previousDirty;
    m_fullPrefabParentCameras = previousCameras;
    m_fullPrefabParentSelection = previousSelection;
    m_fullPrefabParentSelected = previousSelected;
    Log("Prefab: full editor mode for '" + prefabPath +
        "' (Save & Return or Discard & Return in File).");
}

void EditorApp::RequestOpenPrefab(const std::string& path) {
    if (path.empty())
        return;
    m_showPrefabWindow = true;
    if (!m_prefab.path.empty() && SameSource(m_prefab.path, path))
        return;
    if (m_prefab.dirty) {
        m_prefab.error = "The current prefab has unsaved changes. "
                         "Save or Revert before opening another.";
        return;
    }
    m_prefabRequestedPath = path; // actual load at safe frame boundary
}

bool EditorApp::LoadPrefabWorld(const std::string& path) {
    std::error_code ec;
    if (fs::path(path).extension() != ".tour" || !fs::is_regular_file(fs::path(path), ec) || ec) {
        m_prefab.error = "Prefab sources must be existing .tour files.";
        return false;
    }
    uint64_t sourceFingerprint = 0;
    if (!FingerprintFile(path, sourceFingerprint)) {
        m_prefab.error = "Cannot read prefab source bytes.";
        return false;
    }
    tour::Doc doc;
    std::string err;
    if (!tour::LoadTour(path, doc, err)) {
        m_prefab.error = "Cannot parse prefab: " + err;
        return false;
    }
    auto newWorld = tour::MakeProcess<tour::World>();
    tour::WorldPage& cluster = newWorld->LoadPage(*m_context);
    cluster.SetRetainUploads(true);
    addNode(cluster.m_hierarchy, -1, 0);
    std::vector<std::string> issues;
    smvk::MeshOptConfig opt{};
    smvk::MeshletConfig meshlets{};
    meshlets.enabled = true;
    (void)ApplySceneReferences(cluster,
                               doc,
                               fs::path(path).parent_path().generic_string(),
                               m_context.get(),
                               nullptr,
                               nullptr,
                               opt,
                               meshlets,
                               0,
                               nullptr,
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
    m_context->FlushUploads();
    newWorld->ResolveAndFixup_pages();
    if (newWorld->m_hierarchy.hierarchy.size() < 2) {
        m_prefab.error = "Prefab has no drawable or editable scene nodes.";
        return false;
    }
    ClosePrefabWorld();
    m_prefabAnimationPreview = false;
    m_prefabAnimationPlaying = false;
    m_prefabAnimationTime = 0.0f;
    m_prefabAnimationRest.clear();
    m_prefabAnimationSource.clear();
    m_prefab.path = path;
    m_prefab.sourceFingerprint = sourceFingerprint;
    m_prefab.document = doc;
    m_prefab.saved = doc;
    m_prefab.world = std::move(newWorld);
    m_prefab.savedLocals = m_prefab.world->m_hierarchy.localTransform;
    m_prefab.selected = UINT32_MAX;
    m_prefab.parentWitness = nullptr;
    m_prefab.parentOriginal.clear();
    m_prefab.parentApplied.clear();
    m_prefab.undo.clear();
    m_prefab.redo.clear();
    m_prefab.dirty = false;
    m_prefab.dragNode = UINT32_MAX;
    m_prefab.dragField = -1;
    m_prefab.error.clear();
    m_prefab.distance = 7.0f;
    m_prefab.focus = glm::vec3(0.0f);
    // Fit the independent prefab camera to the source definition,
    // not to the parent world's overall bounds.
    const ::tour::Aabb bounds = m_prefab.world->ComputeSceneBounds();
    if (bounds.mx.x >= bounds.mn.x) {
        m_prefab.focus = (bounds.mn + bounds.mx) * 0.5f;
        m_prefab.distance = std::max(glm::length(bounds.mx - bounds.mn) * 1.35f, 1.5f);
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
void EditorApp::DetachSecondaryRenderer() {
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

    m_labRendered = false;
}
void EditorApp::ClosePrefabWorld() {
    // Unsaved temporary source edits NEVER enter the parent .tour.
    RestorePrefabPreview();
    DetachSecondaryRenderer();
    m_prefabAnimationPreview = false;
    m_prefabAnimationPlaying = false;
    m_prefabAnimationTime = 0.0f;
    m_prefabAnimationRest.clear();
    m_prefabAnimationSource.clear();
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
    if (m_prefab.parentWitness != m_world.get()) {
        m_prefab.parentWitness = m_world.get();
        m_prefab.parentOriginal.clear();
        m_prefab.parentApplied.clear();
    }
    bool changed = false;
    // A name is a safe source->instance address only when it is unique.
    // Never guess between duplicate siblings: a future UUID remapper
    // can support that case without accidentally moving the wrong node.
    std::unordered_map<std::string, uint32_t> sourceCounts;
    std::unordered_map<std::string, uint32_t> sourceUuidCounts;
    for (uint32_t n = 1; n < source.hierarchy.size(); ++n) {
        if (!::tour::IsLiveSlot(source, n))
            continue;
        ++sourceCounts[::tour::getNodeName(source, int(n))];
        const std::string& uuid = GetNodeUuid(source, n);
        if (!uuid.empty())
            ++sourceUuidCounts[uuid];
    }
    for (size_t ri = 0; ri < m_references.size(); ++ri) {
        const auto& ref = m_references[ri];
        if (ref.root || !ref.enabled)
            continue;
        const std::string resolved = ri < m_refResolved.size() && !m_refResolved[ri].empty()
                                         ? m_refResolved[ri]
                                         : (fs::path(m_projectRoot) / ref.source).string();
        if (!SameSource(resolved, m_prefab.path))
            continue;
        const uint32_t placeholder = RefPlaceholderNode(ri);
        if (placeholder == UINT32_MAX)
            continue;
        std::unordered_map<std::string, uint32_t> parentCounts;
        for (uint32_t p = 0; p < parent.hierarchy.size(); ++p)
            if (::tour::IsLiveSlot(parent, p) && DescendantOf(parent, p, placeholder))
                ++parentCounts[::tour::getNodeName(parent, int(p))];
        for (uint32_t n = 1; n < source.hierarchy.size(); ++n) {
            if (!::tour::IsLiveSlot(source, n) || n >= source.localTransform.size() ||
                n >= m_prefab.savedLocals.size())
                continue;
            const auto& wanted = source.localTransform[n];
            const auto& saved = m_prefab.savedLocals[n];
            const std::string sourceName = ::tour::getNodeName(source, int(n));
            const std::string& stableId = GetNodeUuid(source, n);
            // UUIDs survive node renames and are copied by World merge.
            // An ambiguous UUID within this occurrence MUST NOT fall back
            // to a name, which could silently update the wrong node.
            if (!stableId.empty() && sourceUuidCounts[stableId] != 1)
                continue;
            const std::string expected = ref.name + ":" + sourceName;
            if (stableId.empty() && (sourceCounts[sourceName] != 1 || parentCounts[expected] != 1))
                continue; // legacy unique-name compatibility
            uint32_t target =
                prefab_sync::ResolveUnique(uint32_t(parent.hierarchy.size()), [&](uint32_t p) {
                    if (!::tour::IsLiveSlot(parent, p) || p >= parent.localTransform.size() ||
                        !DescendantOf(parent, p, placeholder))
                        return false;
                    return stableId.empty() ? ::tour::getNodeName(parent, int(p)) == expected
                                            : GetNodeUuid(parent, p) == stableId;
                });
            // Parent Worlds opened before UUID migration may have the
            // previous UUID-less generation in memory. Adopt the saved
            // source identity only for an unambiguous, UUID-less target;
            // never override a different nonempty identity.
            if (target == UINT32_MAX && !stableId.empty() && sourceCounts[sourceName] == 1 &&
                parentCounts[expected] == 1) {
                target =
                    prefab_sync::ResolveUnique(uint32_t(parent.hierarchy.size()), [&](uint32_t p) {
                        return ::tour::IsLiveSlot(parent, p) && p < parent.localTransform.size() &&
                               DescendantOf(parent, p, placeholder) &&
                               GetNodeUuid(parent, p).empty() &&
                               ::tour::getNodeName(parent, int(p)) == expected;
                    });
                if (target != UINT32_MAX)
                    SetNodeUuidRaw(parent, target, stableId);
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
    // Never truncate an authored .tour on an interrupted save.
    // The same-directory staging file makes replacement atomic.
    const fs::path destination(m_prefab.path);
    fs::path staging = destination;
    staging += std::string(".prefab-save-") +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    if (!tour::SaveTour(staging.string(), candidate, err)) {
        std::error_code cleanup;
        fs::remove(staging, cleanup);
        m_prefab.error = "Saving prefab: " + err;
        return false;
    }
    uint64_t beforeReplaceFingerprint = 0;
    if (!FingerprintFile(destination, beforeReplaceFingerprint) ||
        beforeReplaceFingerprint != m_prefab.sourceFingerprint) {
        std::error_code cleanup;
        fs::remove(staging, cleanup);
        m_prefab.error = "Prefab source changed while saving. Reopen it before retrying.";
        return false;
    }
    std::error_code replaceError;
#ifdef _WIN32
    if (!::MoveFileExW(staging.c_str(),
                       destination.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        replaceError = std::make_error_code(std::errc::io_error);
#else
    fs::rename(staging, destination, replaceError);
#endif
    if (replaceError) {
        std::error_code cleanup;
        fs::remove(staging, cleanup);
        m_prefab.error = "Replacing prefab source failed: " + replaceError.message();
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
    if (node == 0 || node >= source.localTransform.size() || !::tour::IsLiveSlot(source, node))
        return false;
    source.localTransform[node] = LocalMatrixFromTRS(translation, rotation, scale);
    ::tour::markAsChanged(source, int(node));
    ::tour::recalculateGlobalTransforms(source);
    m_prefab.dirty = true;
    SyncPrefabPreview();
    return true;
}
void EditorApp::UpdatePrefabBoundary(float dt) {
    if (!m_prefabRequestedPath.empty() || m_prefabRequestClose ||
        !m_fullPrefabRequestedPath.empty())
        SetParticleLab(false);
    if (!m_desktop.control.lab && m_labWorld) {
        DetachSecondaryRenderer();
        m_labWorld.reset();
        m_prefabRectFresh = false;
        m_prefabCanvasSize = {};
    }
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
    if (m_desktop.control.lab) {
        UpdateLabBoundary(dt);
        return;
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
        m_prefabRenderer->PushRenderQuality(SecondaryQuality(m_renderQuality));
    }
    SyncPrefabPreview(); // recovers after the parent world was rebound
    const glm::vec3 offset(std::cos(m_prefab.pitch) * std::sin(m_prefab.yaw),
                           std::sin(m_prefab.pitch),
                           std::cos(m_prefab.pitch) * std::cos(m_prefab.yaw));
    const glm::vec3 eye = m_prefab.focus + offset * std::max(m_prefab.distance, 0.15f);
    m_prefabRenderer->CameraPositioner().lookAt(eye, m_prefab.focus, glm::vec3(0, 1, 0));
    m_prefabRenderer->SetSceneFovY(45.0f);
    m_prefabRenderer->SetSelectedNode(m_prefab.selected);
    if (m_prefabAnimationPreview && m_prefabAnimationClusterIndex < m_prefab.world->pages.size()) {
        auto& cluster = *m_prefab.world->pages[m_prefabAnimationClusterIndex];
        const float duration = float(std::max(0.0, m_prefabAnimationClip.duration));
        if (m_prefabAnimationPlaying && duration > 0.0f) {
            m_prefabAnimationTime += std::max(0.0f, dt) * m_prefabAnimationSpeed;
            if (m_prefabAnimationLoop) {
                m_prefabAnimationTime = std::fmod(m_prefabAnimationTime, duration);
            } else if (m_prefabAnimationTime >= duration) {
                m_prefabAnimationTime = duration;
                m_prefabAnimationPlaying = false;
            }
        }
        // Resample from the original pose, never from the previous
        // frame's pose: untracked channels must remain at bind pose.
        if (cluster.m_hierarchy.localTransform.size() == m_prefabAnimationRest.size()) {
            cluster.m_hierarchy.localTransform = m_prefabAnimationRest;
            cluster.SetAnimClip(m_prefabAnimationClip);
            std::vector<glm::mat4> palette;
            cluster.SampleAnimation(m_prefabAnimationTime, palette);
        }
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
    SizeSecondaryView();
}
void EditorApp::SizeSecondaryView() {
    const float width = m_prefabRectMax.x - m_prefabRectMin.x;
    const float height = m_prefabRectMax.y - m_prefabRectMin.y;
    if (width < 48 || height < 48)
        return;
    if (!m_input.isMouseButtonHeld(tour::MouseButton::Left) &&
        !m_input.isMouseButtonHeld(tour::MouseButton::Right)) {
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
    m_labRendered = m_labWorld != nullptr;
}

void EditorApp::RecordPrefabComposePass(smvk::LogicalImageViewHandle swapView) {
    if (!m_prefabRendererRenderable || (m_labWorld && !m_labRendered) || !m_prefabRenderer ||
        !m_prefabRendererValid || m_prefabRenderer->InlineTargetView().empty() ||
        !m_prefabRectFresh)
        return;
    auto fb = m_swapchain->GetExtent();
    const float x0 = std::clamp(m_prefabRectMin.x, 0.0f, float(fb.width));
    const float y0 = std::clamp(m_prefabRectMin.y, 0.0f, float(fb.height));
    const float x1 = std::clamp(m_prefabRectMax.x, 0.0f, float(fb.width));
    const float y1 = std::clamp(m_prefabRectMax.y, 0.0f, float(fb.height));
    if (x1 - x0 < 8 || y1 - y0 < 8)
        return;
    if (!m_prefabComposite.Ensure(*m_context))
        return;
    if (m_prefabComposePhysical != m_prefabRenderer->InlineTargetView()) {
        if (!m_prefabComposeLogical.empty())
            m_rendergraph->FreeImageView(m_prefabComposeLogical);
        m_prefabComposeLogical =
            m_rendergraph->AddExternalImageView(m_prefabRenderer->InlineTargetView(),
                                                m_prefabRenderer->InlineTargetFormat(),
                                                "prefabInlineSource");
        m_prefabComposePhysical = m_prefabRenderer->InlineTargetView();
    }
    if (m_prefabComposeLogical.empty())
        return;
    const smvk::LogicalImageViewHandle prefabSwapViews[] = {swapView};
    m_prefabComposite.AddCompositePass(*m_rendergraph,
                                       m_prefabComposeLogical,
                                       m_prefabRenderer->InlineTargetBindlessIndex(),
                                       0,
                                       prefabSwapViews,
                                       smvk::Extent2D{uint32_t(x1 - x0), uint32_t(y1 - y0)},
                                       false,
                                       "PrefabWorldCompose",
                                       uint32_t(x0),
                                       uint32_t(y0),
                                       true);
}

void EditorApp::DrawPrefabWindow() {
    if (m_desktop.control.lab || m_labWorld)
        return;
    if (!m_showPrefabWindow) {
        m_prefabRectFresh = false;
        return;
    }
#ifdef EDITOR_NATIVE_TOOLS
    bool showing = m_showPrefabWindow;
    if (!controls::Start("Prefab World", &showing, 390, 715)) {
#else
    // Default to a real two-world side-by-side authoring layout.
    // Floating mode remains available (e.g. when editing on 2 monitors
    // or when the host is showing a quad world viewport).
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    // Dock-era stage: the dock Viewport window's rect IS the free
    // central stage between the docked panels (the manual
    // m_outlinerW/m_inspectorW members died with the dockable rework;
    // panels hidden simply leaves the dock viewport covering more).
    const float stageX = m_dockViewportRect.x;
    const float stageW = m_dockViewportRect.w;
    const bool dock = m_prefabDocked && m_vpLayout == 0 && stageW >= 800.0f;
    if (dock) {
        const float offset = stageW * .54f;
        ImGui::SetNextWindowPos(ImVec2(stageX + offset, m_dockViewportRect.y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(stageW - offset, m_dockViewportRect.h), ImGuiCond_Always);
    } else
        ImGui::SetNextWindowSize(ImVec2(960, 575), ImGuiCond_FirstUseEver);
    bool showing = m_showPrefabWindow;
    const std::string title = m_prefab.path.empty()
                                  ? "Prefab World"
                                  : "Prefab World - " + fs::path(m_prefab.path).filename().string();
    if (!ImGui::Begin(title.c_str(),
                      &showing,
                      dock ? (ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                              ImGuiWindowFlags_NoCollapse)
                           : 0)) {
        ImGui::End();
#endif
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
#ifdef EDITOR_NATIVE_TOOLS

        if (controls::Button(m_prefabDocked ? "Hide preview" : "Show preview"))
            m_prefabDocked = !m_prefabDocked;
        if (m_prefabDocked && m_vpLayout != 0)
            controls::Note("Switch to a single viewport to see the isolated prefab.");

#else
        if (ImGui::SmallButton(m_prefabDocked ? "Float pane" : "Dock pane"))
            m_prefabDocked = !m_prefabDocked;
        ImGui::SameLine();
#endif
        controls::Note("%s", fs::path(m_prefab.path).filename().string().c_str());
        controls::Hint("Editing source: %s", m_prefab.path.c_str());
        if (m_prefab.dirty) {
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::SameLine();
#endif
            controls::Note("UNSAVED");
        }
        if (controls::Button("Edit in main editor")) {
            RequestFullPrefabEdit(m_prefab.path);
        }
        controls::Hint("Use the full outliner, inspector, gizmos and scene tools. "
                       "The current scene is snapshotted; File > Save prefab & return "
                       "restores it without losing pending changes.");
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        controls::Disable(!m_prefab.dirty);
        if (controls::Button("Save prefab"))
            SavePrefab();
        controls::Enable();
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        controls::Disable(m_prefab.undo.empty());
        if (controls::Button("Undo"))
            PrefabUndo();
        controls::Enable();
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        controls::Disable(m_prefab.redo.empty());
        if (controls::Button("Redo"))
            PrefabRedo();
        controls::Enable();
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        controls::Disable(!m_prefab.dirty);
        if (controls::Button("Revert unsaved"))
            RevertPrefab();
        controls::Enable();
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        if (m_prefabAnimationPreview) {
            controls::Heading("Animation preview");
            controls::Note("%s", m_prefabAnimationClip.name.c_str());
            controls::Note("Preview only - changes are not saved to the prefab");
            if (controls::Button(m_prefabAnimationPlaying ? "Pause##anim" : "Play##anim"))
                m_prefabAnimationPlaying = !m_prefabAnimationPlaying;
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::SameLine();
#endif
            if (controls::Button("Restart##anim")) {
                m_prefabAnimationTime = 0.0f;
                m_prefabAnimationPlaying = true;
            }
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::SameLine();
#endif
            if (controls::Button("Stop preview##anim")) {
                if (m_prefabAnimationClusterIndex < m_prefab.world->pages.size()) {
                    auto& cluster = *m_prefab.world->pages.front();
                    if (cluster.m_hierarchy.localTransform.size() == m_prefabAnimationRest.size()) {
                        cluster.m_hierarchy.localTransform = m_prefabAnimationRest;
                        ::tour::recalculateGlobalTransforms(cluster.m_hierarchy);
                    }
                    cluster.SetAnimClip(tour::Clip{});
                }
                m_prefabAnimationPreview = false;
                m_prefabAnimationPlaying = false;
                m_prefabAnimationRest.clear();
                m_prefabAnimationSource.clear();
            }
            if (m_prefabAnimationPreview) {
#ifndef EDITOR_NATIVE_TOOLS
                ImGui::SameLine();
#endif
                controls::Check("Loop##anim", &m_prefabAnimationLoop);
#ifndef EDITOR_NATIVE_TOOLS
                ImGui::SetNextItemWidth(120);
#endif
                controls::Float("Speed##anim", &m_prefabAnimationSpeed, .01f, 0.1f, 3.0f);
                const float end = float(std::max(0.0, m_prefabAnimationClip.duration));
                if (controls::Float(
                        "Time##anim", &m_prefabAnimationTime, .01f, 0.0f, std::max(end, 0.001f)))
                    m_prefabAnimationPlaying = false;
            }
        }
#ifdef EDITOR_NATIVE_TOOLS

        controls::Heading("Prefab nodes");
        const auto& source = m_prefab.world->m_hierarchy;
        auto& form = controls::Form();
        form.Filter("Filter prefab nodes", m_prefab.filter, sizeof(m_prefab.filter));
        std::vector<native::Row> rows;
        for (uint32_t n = 0; n < source.hierarchy.size(); ++n) {
            if (!::tour::IsLiveSlot(source, n))
                continue;
            auto name = ::tour::getNodeName(source, int(n));
            if (m_prefab.filter[0] && name.find(m_prefab.filter) == std::string::npos)
                continue;
            int parent = source.hierarchy[n].parent;
            rows.push_back({std::to_string(n),
                            {name.empty() ? "(node)" : name,
                             parent < 0 ? "" : tour::getNodeName(source, parent)}});
        }
        auto pick = form.List("Nodes",
                              {{"Node", 175}, {"Parent", 130}},
                              std::move(rows),
                              8,
                              false,
                              std::to_string(m_prefab.selected));
        if (pick.changed)
            m_prefab.selected = uint32_t(std::stoul(pick.key));
        controls::Push(int(m_prefab.selected));

#else
        ImGui::Separator();
        const float side = std::clamp(ImGui::GetContentRegionAvail().x * 0.42f, 175.0f, 360.0f);
        const float panelH = std::max(140.0f, ImGui::GetContentRegionAvail().y);
        ImGui::BeginChild("##prefabView",
                          ImVec2(-side - 6.0f, panelH),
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
        ImGui::InvisibleButton("##prefabOrbit",
                               ImVec2(std::max(1.0f, size.x), std::max(1.0f, size.y)));
        if (ImGui::IsItemHovered()) {
            if (ImGui::IsMouseDragging(ImGuiMouseButton_Right)) {
                m_prefab.yaw -= ImGui::GetIO().MouseDelta.x * .008f;
                m_prefab.pitch =
                    std::clamp(m_prefab.pitch + ImGui::GetIO().MouseDelta.y * .008f, -1.4f, 1.4f);
            }
            m_prefab.distance = std::clamp(
                m_prefab.distance * std::pow(0.88f, ImGui::GetIO().MouseWheel), .25f, 500.0f);
        }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##prefabInspector", ImVec2(-1, panelH), true);
        ImGui::TextDisabled("Prefab nodes (not parent instances)");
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
                const bool opened = ImGui::TreeNodeEx((name + "###prefabNode").c_str(), flags);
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
                for (uint32_t i = 1; i < source.hierarchy.size(); ++i) {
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
#endif
        const uint32_t node = m_prefab.selected;
        const uint32_t sourceNode = PrefabSourceNode(*m_prefab.world, node);
        if (node < source.localTransform.size() && ::tour::IsLiveSlot(source, node) &&
            sourceNode != UINT32_MAX) {
            glm::vec3 t, r, sc;
            if (ReadTrs(source.localTransform[node], t, r, sc)) {
                controls::Note("Node %u", node);
                auto editField = [&](int field, const char* label, glm::vec3& value, float speed) {
                    float data[3] = {value.x, value.y, value.z};
                    const bool changed = controls::Vector(label, data, 3, speed);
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
                    if (controls::Committed() && m_prefab.dragNode == node &&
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
            controls::Note("Nested reference content is read-only here.\n"
                           "Open it as its own prefab to edit its source.");
        else
            controls::Note("Select a node to edit.");
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        controls::Note("RMB drag: orbit | wheel: zoom. "
                       "Edits preview live in the parent world. "
                       "Parent instance overrides take precedence.");
#ifdef EDITOR_NATIVE_TOOLS
        controls::Pop();
#else
        ImGui::EndChild();
#endif
    } else {
        m_prefabRectFresh = false;
        controls::Note("Choose a .tour scene in the Reference editor,"
                       " then click Edit prefab...");
    }
    if (!m_prefab.error.empty())
        controls::Note("%s", m_prefab.error.c_str());
    controls::End();
}
} // namespace editor

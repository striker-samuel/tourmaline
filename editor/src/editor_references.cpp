// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Editor-side nested scene references (Clarisse-style) + the Maya-style
// Reference Editor panel: the master scene's reference list is scene
// DEFINITION — bound at import by source_import's ApplySceneReferences
// (placeholder group node + the referenced source's subtree, recursing
// through each source's own .tour). Adding/removing/replacing a
// reference persists the list and rebinds by reloading the scene (the
// import is the deterministic id contract). Sources may be .gltf (raw
// geometry) or .tour (the authored scene: its source gltf is imported,
// then its tour commands replay with id offsets).

#include "editor_app.h"
#include <Engine/Asset/prefab_reference.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include <imgui.h>

namespace editor {

namespace {

// Subtree node count below root (excluding the placeholder itself).
int RefSubtreeSize(const ::tour::TransformHierarchy& scene, uint32_t root) {
    if (root >= scene.hierarchy.size())
        return 0;
    int n = 0;
    std::vector<uint32_t> stack;
    for (int c = scene.hierarchy[root].firstChild; c >= 0;
         c = scene.hierarchy[size_t(c)].nextSibling)
        stack.push_back(uint32_t(c));
    while (!stack.empty()) {
        const uint32_t v = stack.back();
        stack.pop_back();
        ++n;
        for (int c = scene.hierarchy[v].firstChild; c >= 0;
             c = scene.hierarchy[size_t(c)].nextSibling)
            stack.push_back(uint32_t(c));
    }
    return n;
}

// The flat source page owns mesh allocations. Detach a plain mesh occurrence
// from both hierarchies without touching sibling assets or the terrain. The
// backing pools remain page-owned until the next rebind. A Load still rereads
// the source. Never convert edits on absent nodes into ordinary Delete edits.
static bool PlainMeshRange(const tour::TransformHierarchy& scene,
                           uint32_t root,
                           uint32_t first,
                           uint32_t end) {
    if (first >= end || root >= scene.hierarchy.size() || end > scene.hierarchy.size() ||
        end > scene.rowsForNode.size() || !tour::IsLiveSlot(scene, root))
        return false;
    // The subtree must match the imported range exactly. A parented editor
    // object or a nested reference must go through document replay.
    for (uint32_t slot = first; slot < end; ++slot) {
        if (!tour::IsLiveSlot(scene, slot))
            return false;
        const auto parent = uint32_t(scene.hierarchy[slot].parent);
        if (parent != root && (parent < first || parent >= slot))
            return false;
        const auto& r = scene.rowsForNode[slot];
        constexpr auto none = tour::InvalidRow;
        if (r.light != none || r.camera != none || r.decal != none || r.giVolume != none ||
            r.cubemap != none || r.env != none || r.envVolume != none || r.audioSource != none ||
            r.audioRoom != none || r.triggerVolume != none || r.schemaAssoc != none ||
            r.body != none)
            return false;
    }
    return size_t(RefSubtreeSize(scene, root)) == end - first;
}

// Lowercased extension without the dot ("" when none).
std::string RefExt(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos)
        return {};
    std::string e = path.substr(dot + 1);
    for (char& c : e)
        c = char(std::tolower((unsigned char)c));
    return e;
}

} // namespace

bool EditorApp::IsRefPlaceholder(uint32_t node) const {
    if (node == UINT32_MAX)
        return false;
    const auto it = std::find(m_refPlaceholders.begin(), m_refPlaceholders.end(), node);
    const auto index = size_t(it - m_refPlaceholders.begin());
    return it != m_refPlaceholders.end() && index < m_references.size() &&
           !m_references[index].local;
}

namespace {

// Displacement placeholder names: "REFPH_<ref>_<origParentWorldId>".
// One placeholder per (reference, original parent): every displaced
// created child that shared the parent gathers under it. The name
// carries the restore mapping, so toggling survives save/load with no
// extra persistence (the createTransform + parent commands replay).
std::string RefPlaceholderName(const std::string& ref, uint32_t parent) {
    return "REFPH_" + ref + "_" + std::to_string(parent);
}
bool ParseRefPlaceholder(const std::string& ref, const std::string& name, uint32_t& parentOut) {
    const std::string prefix = "REFPH_" + ref + "_";
    if (name.rfind(prefix, 0) != 0)
        return false;
    const std::string tail = name.substr(prefix.size());
    if (tail.empty())
        return false;
    try {
        const size_t pos = tail.find_first_not_of("0123456789");
        if (pos != std::string::npos)
            return false;
        parentOut = uint32_t(std::stoull(tail));
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

void EditorApp::DisplaceCreatedUnderRef(size_t refIdx) {
    // A created node (light, terrain group) parented under a reference
    // that gets DISABLED would inherit the hidden subtree. Move each
    // affected node under a placeholder transform at ROOT carrying the
    // original parent's local TRS values instead. Re-enable restores
    // the original parenting and deletes the placeholder
    // (RestoreRefPlaceholders).
    if (!m_world || refIdx >= m_references.size())
        return;
    const uint32_t ph = RefPlaceholderNode(refIdx);
    if (ph == UINT32_MAX)
        return;
    auto underRef = [&](uint32_t n) {
        for (int a = (n < m_world->m_hierarchy.hierarchy.size())
                         ? m_world->m_hierarchy.hierarchy[n].parent
                         : -1;
             a >= 0 && size_t(a) < m_world->m_hierarchy.hierarchy.size();
             a = m_world->m_hierarchy.hierarchy[size_t(a)].parent)
            if (uint32_t(a) == ph)
                return true;
        return false;
    };
    // Created lights, GI volumes + terrain groups under this reference's
    // subtree. (Displacement placeholders themselves always live at
    // root, so they never qualify.)
    std::vector<uint32_t> displaced;
    for (const ::tour::LightRow& _row : m_world->m_hierarchy.tables.lights) {
        const ::tour::NodeId n = _row.node;
        const auto& li = _row.light;
        (void)li;
        if (CreatedLightIndex(n) >= 0 && underRef(n))
            displaced.push_back(n);
    }
    for (const ::tour::GiVolumeRow& _row : m_world->m_hierarchy.tables.giVolumes) {
        const ::tour::NodeId n = _row.node;
        const auto& cv = _row.volume;
        (void)cv;
        if (CreatedGiVolumeIndex(n) >= 0 && underRef(n))
            displaced.push_back(n);
    }
    for (const CubemapRow& _row : m_world->m_hierarchy.tables.cubemaps) {
        const ::tour::NodeId n = _row.node;
        const auto& cm = _row.cubemap;
        (void)cm;
        if (CreatedCubemapIndex(n) >= 0 && underRef(n))
            displaced.push_back(n);
    }
    for (const auto& [g, tg] : m_terrainGroups) {
        (void)tg;
        if (underRef(g))
            displaced.push_back(g);
    }
    if (displaced.empty())
        return;
    // Group by original direct parent: one placeholder each.
    std::map<uint32_t, std::vector<uint32_t>> byParent;
    for (uint32_t n : displaced)
        byParent[uint32_t(m_world->m_hierarchy.hierarchy[n].parent)].push_back(n);
    const std::string& refName = m_references[refIdx].name;
    for (auto& [parent, nodes] : byParent) {
        // Always mint a fresh placeholder (deterministic replay: the
        // name may duplicate an older tombstoned one — harmless, the
        // restore pass handles each independently).
        glm::vec3 t, rDeg, s;
        ReadLocalTRS(parent, t, rDeg, s);
        EditCmd c{};
        c.verb = EditVerb::CreateTransform;
        c.node = UINT32_MAX; // assigned at forward execution
        c.node2 = 0;         // world root
        c.afterText = RefPlaceholderName(refName, parent);
        c.afterVec = t;
        c.vec4 = glm::vec4(rDeg, 0.0f);
        c.svec = s;
        Do(c);
        const uint32_t holder = c.node;
        for (uint32_t n : nodes) {
            EditCmd p{};
            p.verb = EditVerb::Parent;
            p.node = n;
            p.node2 = holder;
            p.beforeParent = parent;
            Do(p);
        }
    }
    Log("Reference '" + refName + "': " + std::to_string(displaced.size()) +
        " created node(s) moved under placeholder(s) at root.");
}

void EditorApp::RestoreRefPlaceholders(size_t refIdx) {
    // Inverse of DisplaceCreatedUnderRef: every "REFPH_<ref>_<parent>"
    // placeholder's children move back under <parent>; the placeholder
    // itself deletes (tombstone — its createTransform stays silent in
    // the file while deleted). Runs BEFORE the unhide so nothing pops.
    if (!m_world || refIdx >= m_references.size())
        return;
    const std::string& refName = m_references[refIdx].name;
    bool any = false;
    for (uint32_t n = 0; n < uint32_t(m_world->m_hierarchy.hierarchy.size()); ++n) {
        uint32_t origParent = UINT32_MAX;
        if (!ParseRefPlaceholder(
                refName, ::tour::getNodeName(m_world->m_hierarchy, int(n)), origParent))
            continue;
        if (origParent >= m_world->m_hierarchy.hierarchy.size()) {
            Log("Reference '" + refName + "': placeholder #" + std::to_string(n) +
                " names a gone parent (skipped).");
            continue;
        }
        std::vector<uint32_t> kids;
        for (int c = m_world->m_hierarchy.hierarchy[n].firstChild; c >= 0;
             c = m_world->m_hierarchy.hierarchy[size_t(c)].nextSibling)
            kids.push_back(uint32_t(c));
        for (uint32_t k : kids) {
            if (m_deletedNodes.contains(k))
                continue; // deleted while displaced: stays deleted
            EditCmd p{};
            p.verb = EditVerb::Parent;
            p.node = k;
            p.node2 = origParent;
            p.beforeParent = n;
            Do(p);
        }
        if (!m_deletedNodes.contains(n)) {
            EditCmd d{};
            d.verb = EditVerb::Delete;
            d.node = n;
            Do(d);
        }
        any = true;
    }
    if (any)
        Log("Reference '" + refName + "': placeholder(s) gone, original parenting restored.");
}

void EditorApp::RebuildDisabledRefHides() {
    m_outliner.invalidate();
    m_disabledRefRoots.clear();
    if (!m_world)
        return;
    for (size_t i = 0; i < m_references.size(); ++i) {
        const uint32_t ph = RefPlaceholderNode(i);
        if (ph == UINT32_MAX || ph >= m_world->m_hierarchy.hierarchy.size()) {
            if (m_world)
                Log("Reference '" + m_references[i].source +
                    "': placeholder not bound — "
                    "checkbox toggles land on rebind.");
            continue;
        }
        // The checkbox flag is the AUTHORITY for a reference
        // placeholder's visibility — it runs AFTER the tour replay, so
        // a stale/legacy visibility command on the placeholder can
        // never outvote it. Disabled: hidden subtree on the RESOLVED
        // world (the nodes stay — ids stable; the per-pass visibility
        // filters stop drawing/picking and the outliner drops the
        // tree; the runtime draw-list build is untouched). Enabled:
        // clear any inherited hidden state.
        if (m_references[i].enabled) {
            ::tour::ClearHidden(m_world->m_hierarchy, int(ph));
            continue;
        }
        ::tour::MarkHidden(m_world->m_hierarchy, int(ph));
        m_disabledRefRoots.insert(ph);
    }
}

namespace {
// Recorded-path existence probe: as-is, then beside the master scene.
static bool RefSourceExists(const std::string& gltfHostPath, const std::string& source) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::exists(fs::path(source), ec))
        return true;
    if (!gltfHostPath.empty() && fs::exists(fs::path(gltfHostPath).parent_path() / source, ec))
        return true;
    return false;
}
} // namespace

void EditorApp::ResolvePrefabIds(std::vector<tour::ReferenceCmd>& refs) {
    for (auto& ref : refs) {
        if (!tour::PrefabById(ref))
            continue;
        const auto path = m_guidResolver.PathForGuid(ref.guid);
        // Keep a display path only while the registry vouches for it.
        ref.source = RefExt(path) == "tour" ? ProjectRelativePath(path) : std::string{};
    }
}

bool EditorApp::RefSourceResolves(const std::string& source, const std::string& guid) {
    if (!guid.empty() && m_assetDb.IsOpen()) {
        std::string byGuid;
        if (m_assetDb.PathForGuid(guid, byGuid) && !byGuid.empty()) {
            if (RefExt(byGuid) != "tour")
                return !source.empty() && RefExt(source) != "tour";
            std::string actual, error;
            return smvk::cache::ReadAssetMeta(byGuid, actual, error) && actual == guid;
        }
    }
    if (source.empty() || (!guid.empty() && RefExt(source) == "tour"))
        return false;
    std::error_code ec;
    if (!m_projectRoot.empty() &&
        std::filesystem::is_regular_file(std::filesystem::path(m_projectRoot) / source, ec))
        return true;
    return RefSourceExists(m_gltfHostPath.empty() ? TourTarget() : m_gltfHostPath, source);
}

bool EditorApp::ResolveReferenceAsset(const std::string& input,
                                      std::string& outAbs,
                                      std::string& outRel,
                                      std::string& outGuid) {
    // PANEL gate (the References panel adds SCENE references): .tour only
    // — the viewport drop uses the asset-bind path instead
    // (ResolveReferenceAsset with allowGeometryAsset, see the drop
    // handler + AddSceneReference).
    return ResolveReferenceAssetEx(input, false, outAbs, outRel, outGuid);
}

bool EditorApp::ResolveReferenceAssetEx(const std::string& input,
                                        bool allowGeometryAsset,
                                        std::string& outAbs,
                                        std::string& outRel,
                                        std::string& outGuid) {
    outAbs.clear();
    outRel.clear();
    outGuid.clear();
    if (m_projectRoot.empty()) {
        Log("References: open a project first — references bind by "
            "asset UUID (File > New / Open Project...).");
        return false;
    }
    if (!m_assetDb.IsOpen()) {
        Log("References: asset directory unavailable — cannot resolve "
            "asset identity.");
        return false;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string abs;
    if (smvk::cache::IsValidAssetGuid(input)) {
        abs = m_guidResolver.PathForGuid(input);
        if (abs.empty() || !fs::is_regular_file(abs, ec)) {
            Log("References: unknown asset UUID '" + input + "'.");
            return false;
        }
    } else {
        // Path input: as-is, then beside the master scene (like the
        // loader will, so the dialog feedback is honest).
        fs::path hp(input);
        if (!fs::exists(hp, ec)) {
            hp = fs::path(m_gltfHostPath).parent_path() / input;
            if (!fs::exists(hp, ec)) {
                Log("References: cannot resolve '" + input + "'.");
                return false;
            }
        }
        abs = hp.generic_string();
    }
    // Kind gate: the REFERENCE system only takes .tour SCENES — content
    // (glTFs, the .geometry data blobs, paks) enters scenes as ASSETS
    // (import a glTF: it derives its .geometry + .material set; place
    // meshes from the asset browser), never as references. Paks are
    // cooked blobs besides. EXCEPTION — the viewport DROP path
    // (allowGeometryAsset): dragging a derived .geometry blob onto a
    // viewport places its content through the ASSET-BIND mechanism (the
    // tour's source machinery binds the blob by its manifest GUID —
    // the transition path until the .mesh HIGHER-asset instances land
    // (the drag-drop placement flow: geometry + material per mesh,
    // placed as scene instances). Legacy ".mesh" blobs (pre-10/6
    // derivations) bind the same way until the next re-import derives
    // ".geometry").
    std::string ext = fs::path(abs).extension().string();
    for (char& c : ext)
        c = char(std::tolower((unsigned char)c));
    const bool isGeometry = ext == ".geometry" || ext == ".mesh";
    if (ext != ".tour" && !(allowGeometryAsset && isGeometry)) {
        if (HasPakExtension(abs))
            Log("References: sources must be .tour scenes (paks are "
                "cooked, not referenceable).");
        else if (smvk::assets::IsMeshSourceExtension(ext))
            Log("References: mesh sources are ASSETS, not references — "
                "import one (it derives its .geometry set) and place "
                "meshes from the asset browser.");
        else if (isGeometry && !allowGeometryAsset)
            Log("References: data blobs are not references — place "
                "meshes from the asset browser (drag onto a viewport).");
        else
            Log("References: sources must be .tour scenes: '" + abs + "'.");
        return false;
    }
    std::string guid;
    if (!isGeometry) {
        // Out-of-project .tour sources are refused — bring the scene into
        // <project>/content/scenes/ first (its own sources bind by UUID
        // once adopted there).
        if (!InProjectDir(abs)) {
            Log("References: '" + abs +
                "' is outside the project — "
                "copy the scene into '" +
                m_projectRoot + "/content/scenes/' first.");
            return false;
        }
        // A .tour source adopts as a scene.
        AdoptProjectAsset(abs, "scene");
        if (!m_assetDb.GuidForPath(abs, guid) || guid.empty()) {
            Log("References: cannot adopt '" + abs + "' (asset GUID unavailable).");
            return false;
        }
    } else {
        // The derived data blob binds BY ITS MANIFEST GUID (the glTF
        // manifest is the identity source — the blob never gets its own
        // .meta sidecar). Out-of-project blobs are refused — import the
        // source glTF first (it derives the blob next to itself).
        if (!InProjectDir(abs)) {
            Log("References: '" + abs +
                "' is outside the project — "
                "import the source glTF first (it derives the asset).");
            return false;
        }
        // Native assets can be registered directly without an importer sibling.
        // Confirm both directions before accepting a project identity.
        std::string registered;
        if (!m_assetDb.GuidForPath(abs, guid) || !m_assetDb.PathForGuid(guid, registered) ||
            !fs::equivalent(abs, registered, ec) || ec)
            guid = DerivedAssetGuid(abs);
        if (guid.empty()) {
            Log("References: no manifest GUID for '" + abs + "' (reimport the source glTF).");
            return false;
        }
    }
    const std::string rel = ProjectRelativePath(abs);
    if (rel.empty()) { // defensive: adopted in-project above
        Log("References: '" + abs + "' is outside the project.");
        return false;
    }
    outAbs = abs;
    outRel = rel;
    outGuid = guid;
    return true;
}

bool EditorApp::AddSceneReference(const std::string& source,
                                  const std::string& name,
                                  bool allowGeometryAsset) {
    // A loaded .tour scene can have a live world and save target without
    // a glTF source. An open tour may only contain references.
    if (!m_world || (m_gltfPath.empty() && TourTarget().empty())) {
        Log("References: cannot add asset — no scene loaded.");
        return false;
    }
    if (source.empty()) {
        Log("References: cannot add asset — empty reference path.");
        return false;
    }
    if (m_cookRunning) {
        Log("References: a cook is running — wait for it to finish.");
        return false;
    }
    // Project-bound assets only (UUID or path input): the tour records the
    // project-relative source + the asset UUID — never an absolute path.
    // allowGeometryAsset: the viewport DROP path (dragging a derived
    // .geometry blob onto a viewport places its content through the
    // asset-bind mechanism — the transition path until the .mesh
    // higher-asset instances land); the References PANEL adds .tour
    // scenes only.
    std::string abs, rel, guid;
    if (!ResolveReferenceAssetEx(source, allowGeometryAsset, abs, rel, guid))
        return false; // logged
    tour::ReferenceCmd r{};
    // Parent: the primary selection (cluster space), else cluster root.
    r.parent = (m_selected != UINT32_MAX && m_selected < UINT32_MAX)
                   ? uint32_t(std::max(WorldToCluster(m_selected), 0))
                   : 0;
    if (WorldToCluster(m_selected) < 0)
        r.parent = 0;
    r.source = rel;
    r.guid = guid;
    r.name = name.empty() ? std::filesystem::path(abs).stem().string() : name;
    // VERB SPLIT (the tour format): mesh assets record as SOURCED
    // assets (`source -n ... -p "<blob>"`); `reference` is for .tour
    // scenes only. The resolved path's extension decides — the same
    // classification the tour parser applies to legacy lines.
    {
        std::string ext = std::filesystem::path(abs).extension().string();
        for (char& c : ext)
            c = char(std::tolower((unsigned char)c));
        r.asset = (ext == ".geometry" || ext == ".mesh");
    }
    m_references.push_back(std::move(r));
    SaveTour(); // persist the reference list
    Log("Reference added: '" + rel + "' (uuid " + guid + ") under cluster node " +
        std::to_string(r.parent) + " — reloading to bind.");
    return QueueReference();
}

bool EditorApp::RemoveSceneReference(uint32_t refWorldNode) {
    auto it = std::find(m_refPlaceholders.begin(), m_refPlaceholders.end(), refWorldNode);
    if (it == m_refPlaceholders.end())
        return false;
    return RemoveSceneReferenceAt(size_t(std::distance(m_refPlaceholders.begin(), it)));
}

bool EditorApp::RemoveSceneReferenceAt(size_t idx) {
    if (idx >= m_references.size())
        return false;
    if (m_references[idx].root) {
        Log("Remove: reference '" + m_references[idx].name +
            "' is the scene source — the scene IS it (open a"
            " different scene instead).");
        return false;
    }
    const std::string src = m_references[idx].source;
    m_references.erase(m_references.begin() + ptrdiff_t(idx));
    SaveTour();
    Log("Reference removed: '" + src + "' — reloading to rebind.");
    return QueueReference();
}

bool EditorApp::RemoveSceneReferencesAt(std::vector<size_t> idxs) {
    // Dedupe, drop out-of-range + the root entry (the scene source is
    // not removable — same guard as the single path above).
    std::sort(idxs.begin(), idxs.end());
    idxs.erase(std::unique(idxs.begin(), idxs.end()), idxs.end());
    std::vector<size_t> doomed;
    for (size_t idx : idxs) {
        if (idx >= m_references.size())
            continue;
        if (m_references[idx].root) {
            Log("Remove: reference '" + m_references[idx].name +
                "' is the scene source — the scene IS it (open a"
                " different scene instead).");
            continue;
        }
        doomed.push_back(idx);
    }
    if (doomed.empty())
        return false;
    // Erase descending so earlier indices stay valid.
    std::sort(doomed.begin(), doomed.end(), std::greater<size_t>());
    std::vector<std::string> srcs;
    for (size_t idx : doomed) {
        srcs.push_back(m_references[idx].source);
        m_references.erase(m_references.begin() + ptrdiff_t(idx));
    }
    SaveTour();
    for (const std::string& src : srcs)
        Log("Reference removed: '" + src + "' — reloading to rebind.");
    return QueueReference();
}

bool EditorApp::SetSceneReferenceEnabled(size_t idx, bool enabled) {
    if (idx >= m_references.size())
        return false;
    if (m_references[idx].root) {
        Log("The scene source is the scene — it cannot be"
            " disabled (that would hide the entire scene).");
        return false;
    }
    if (m_references[idx].enabled == enabled)
        return true;
    // Keep-in-scene toggle: DISABLE NEVER REMOVES the reference's nodes
    // — it hides the placeholder subtree. No re-import happens at all,
    // so every cluster id (and therefore every edit made on top of the
    // referenced nodes, master included) stays exactly where it was.
    // The flag persists for the next import (ApplySceneReferences inlines
    // disabled references too and marks the subtree hidden); the runtime
    // state rides the ordinary undoable visibility command.
    m_references[idx].enabled = enabled;
    const uint32_t ph = RefPlaceholderNode(idx);
    if (!enabled) {
        // Displace FIRST (subtree still addressable): created content
        // under the reference moves to root placeholders so it never
        // inherits the hidden subtree; then the visibility command.
        DisplaceCreatedUnderRef(idx);
    } else {
        // Restore FIRST (still hidden, no visual pop): placeholders go
        // away and original parenting returns; then the unhide.
        RestoreRefPlaceholders(idx);
    }
    if (m_world && ph != UINT32_MAX) {
        // The ENABLED flag (the reference line's bool attr) is the
        // single source of truth — deliberately NOT a SetVisibility
        // command (those belong to user-authored visibility edits and
        // would fight the flag on every toggle/reload). Apply the
        // hide/show straight onto the scene instead.
        if (enabled)
            ::tour::ClearHidden(m_world->m_hierarchy, int(ph));
        else
            ::tour::MarkHidden(m_world->m_hierarchy, int(ph));
        AutosaveTour(); // the flag rides the same doc
        Log(std::string("Reference ") + (enabled ? "shown" : "hidden") + ": '" +
            m_references[idx].source + "' (placeholder #" + std::to_string(ph) +
            ", kept in the scene).");
    } else {
        AutosaveTour();
        Log(std::string("Reference ") + (enabled ? "shown" : "hidden") + ": '" +
            m_references[idx].source + "' (placeholder not bound — enable/hide lands on rebind).");
    }
    // Outliner + world hide state follow the flag immediately.
    RebuildDisabledRefHides();
    return true;
}

uint32_t EditorApp::RefPlaceholderNode(size_t idx) const {
    if (!m_world || idx >= m_references.size())
        return UINT32_MAX;
    // Root references (the scene source) carry no placeholder by
    // design — their sentinel entry maps to UINT32_MAX.
    if (m_references[idx].root)
        return UINT32_MAX;
    return idx < m_refPlaceholders.size() ? m_refPlaceholders[idx] : UINT32_MAX;
}

size_t EditorApp::ReferenceForNode(uint32_t node) const {
    if (!m_world)
        return SIZE_MAX;
    const auto& links = m_world->m_hierarchy.hierarchy;
    while (node < links.size()) {
        const auto it = std::find(m_refPlaceholders.begin(), m_refPlaceholders.end(), node);
        if (it != m_refPlaceholders.end()) {
            const size_t index = size_t(it - m_refPlaceholders.begin());
            return index < m_references.size() && !m_references[index].local ? index : SIZE_MAX;
        }
        node = uint32_t(links[node].parent);
    }
    return SIZE_MAX;
}

// A binding's resolved artifact is the underlying .geometry. Open the
// outermost authored .tour so edits land on the selected layer.
std::string EditorApp::PrefabSource(size_t index) const {
    if (const auto* binding = m_referenceLayout.prefab(index); binding && !binding->layers.empty())
        return binding->layers.front().path;
    if (index >= m_references.size())
        return {};
    if (m_references[index].source.empty())
        return {};
    return (std::filesystem::path(m_projectRoot) / m_references[index].source).string();
}

bool EditorApp::IsPrefabReference(size_t index) const {
    return index < m_references.size() && !m_references[index].root &&
           (m_referenceLayout.prefab(index) ||
            std::filesystem::path(m_references[index].source).extension() == ".tour");
}

struct ReferenceImport {
    size_t index{};
    tour::ReferenceCmd original, local;
    tour::PrefabBinding binding;
    bool defaultName{};
};

bool EditorApp::CanImportReference(size_t index) const {
    return m_world && !m_pendingReference && !m_cookRunning && m_pendingGltf.empty() &&
           index < m_references.size() && !m_references[index].root &&
           !m_references[index].instance && m_references[index].enabled &&
           !m_references[index].local && !m_referenceLayout.unloaded.contains(index) &&
           RefPlaceholderNode(index) != UINT32_MAX && m_referenceLayout.prefab(index) &&
           index < m_refResolved.size() && !m_refResolved[index].empty();
}

bool EditorApp::ImportSceneReference(size_t index) {
    if (!CanImportReference(index))
        return false;
    const auto& resolved = m_refResolved[index];
    const auto path = ProjectRelativePath(resolved);
    if (path.empty() || RefExt(path) == "tour") {
        Log("The loaded geometry must belong to this project.", console::Level::Warning);
        return false;
    }
    auto edit = std::make_shared<ReferenceImport>();
    edit->index = index;
    edit->binding = *m_referenceLayout.prefab(index);
    edit->original = m_references[index];
    edit->defaultName = ::tour::getNodeName(m_world->m_hierarchy, int(RefPlaceholderNode(index))) ==
                        "REF " + edit->original.name;
    auto& local = edit->local;
    local = edit->original;
    local.asset = local.local = true;
    local.source = path;
    local.guid.clear();
    m_assetDb.GuidForPath(resolved, local.guid);
    local.localRoot = edit->binding.firstLocalNode != 0;
    local.localEdits = edit->binding.localEdits;
    // A nested path relative to the old prefab would otherwise resolve
    // relative to the parent scene after import. IDs already stand alone.
    if (!local.localEdits.empty() && !edit->binding.layers.empty()) {
        tour::Doc body;
        std::string error;
        if (!tour::LoadTourFromString(local.localEdits, body, error)) {
            Log(error, console::Level::Error);
            return false;
        }
        const auto owner = std::filesystem::path(edit->binding.layers.back().path).parent_path();
        bool changed = false;
        for (auto& nested : body.references) {
            if (tour::PrefabById(nested) || nested.source.empty())
                continue;
            std::error_code ec;
            if (std::filesystem::is_regular_file(
                    std::filesystem::path(m_projectRoot) / nested.source, ec))
                continue;
            const auto absolute = owner / nested.source;
            const auto relative = ProjectRelativePath(absolute.generic_string());
            if (relative.empty() || !std::filesystem::is_regular_file(absolute, ec)) {
                Log("Resolve the nested asset before importing: " + nested.source,
                    console::Level::Error);
                return false;
            }
            nested.source = relative;
            changed = true;
        }
        if (changed)
            local.localEdits = tour::LocalSourceEdits(body);
    }
    EditCmd command{};
    command.verb = EditVerb::ImportReference;
    command.node = RefPlaceholderNode(index);
    command.referenceImport = std::move(edit);
    Do(std::move(command));
    return true;
}

void EditorApp::ApplyReferenceImport(const ReferenceImport& edit, bool forward) {
    if (edit.index >= m_references.size())
        return;
    // Keep the occurrence's slot, node range and material pool intact. A
    // rebuild would disturb selection and sibling overrides for no gain.
    m_references[edit.index] = forward ? edit.local : edit.original;
    const auto anchor = RefPlaceholderNode(edit.index);
    if (edit.defaultName && anchor != UINT32_MAX)
        ::tour::setNodeName(m_world->m_hierarchy,
                            int(anchor),
                            forward ? edit.local.name : "REF " + edit.original.name,
                            false);
    if (forward)
        m_referenceLayout.prefabs.erase(edit.index);
    else
        m_referenceLayout.prefabs[edit.index] = edit.binding;
    m_outliner.invalidate();
}

bool EditorApp::OpenReferencePrefab(size_t index, bool full) {
    if (!IsPrefabReference(index) || m_pendingReference || m_cookRunning ||
        !m_prefabRequestedPath.empty() || !m_fullPrefabRequestedPath.empty() ||
        (full && !m_fullPrefabParentSnapshot.empty()))
        return false;
    if (m_prefab.dirty) {
        Log("Save or revert the open prefab first.", console::Level::Warning);
        return false;
    }
    const auto& ref = m_references[index];
    const auto path =
        tour::PrefabById(ref) ? m_guidResolver.PathForGuid(ref.guid) : PrefabSource(index);
    if (path.empty() || RefExt(path) != "tour")
        return false;
    if (full)
        RequestFullPrefabEdit(path);
    else
        RequestPrefabBeside(path);
    return true;
}

bool EditorApp::QueueReference(size_t index, RefAction action) {
    if (!m_world || m_cookRunning || !m_pendingGltf.empty() || m_pendingReference ||
        (m_gltfPath.empty() && TourTarget().empty()))
        return false;
    if (action != RefAction::Rebind) {
        if (index >= m_references.size() || m_references[index].local ||
            (m_references[index].root && action != RefAction::Layer))
            return false;
        const bool unloaded = m_referenceLayout.unloaded.contains(index);
        if (unloaded != (action == RefAction::Load))
            return false;
        if (action != RefAction::Unload &&
            !RefSourceResolves(m_references[index].source, m_references[index].guid)) {
            Log("Cannot load reference: " + m_references[index].source, console::Level::Warning);
            return false;
        }
    }
    m_pendingReference = RefRequest{m_tcpScene, index, action};
    return true;
}

void EditorApp::ProcessReferenceRequest() {
    if (!m_pendingReference)
        return;
    // The placement is already saved. Let an active client acknowledge
    // and finish its work unit before the expensive scene rebind.
    if (m_galleryWorld && m_tcpOwner && m_pendingReference->action == RefAction::Rebind)
        return;
    auto request = std::move(*m_pendingReference);
    m_pendingReference.reset();
    if (request.scene != m_tcpScene || !m_world || m_cookRunning || !AllowHullReplacement())
        return;
    if (request.action == RefAction::Unload && !request.working && !TourDirty() &&
        !m_prefab.world && !m_playActive.document && !m_isolateVisibility.active() &&
        !m_gizmoDragging && !m_transposeDrag && !m_brushPressed && m_world->pages.size() == 1 &&
        m_world->pageMergedNodes.size() == 1 && m_historyCursor == m_history.size() &&
        m_deletedNodes.empty() && m_referenceLayout.unloaded.empty() &&
        request.index < m_references.size()) {
        const auto start = std::chrono::steady_clock::now();
        const auto* binding = m_referenceLayout.prefab(request.index);
        if (binding) {
            auto& w = *m_world;
            auto& scene = w.m_hierarchy;
            auto& page = w.pages.front()->m_hierarchy;
            auto& merged = w.pageMergedNodes.front();
            const auto first = binding->firstNode, end = binding->nodeEnd;
            const auto anchor = RefPlaceholderNode(request.index);
            const auto owns = [=](uint32_t slot) { return slot >= first && slot < end; };
            // Only take the identity-mapped, flat editor page. Check every
            // joint before mutation, including the authored placeholder.
            const auto mappedInPlace = [&] {
                if (!first || first >= end || anchor != first - 1 || end > merged.size() ||
                    end > m_sourceSlots.size())
                    return false;
                for (uint32_t slot = anchor; slot < end; ++slot)
                    if (merged[slot] != slot || m_sourceSlots[slot] != slot)
                        return false;
                return true;
            };
            // Capture local TRS overrides while their names and slots still exist.
            // These commands now belong to the absent reference, just as on a full
            // replay. Keeping them in live undo would address retired node slots.
            std::vector<tour::Command> pending;
            const auto preserveHistory = [&] {
                for (const auto& edit : m_history) {
                    if (edit.verb == EditVerb::CreateCubemap ||
                        edit.verb == EditVerb::CreateExportSettings)
                        continue;
                    if (edit.verb != EditVerb::Translate && edit.verb != EditVerb::Rotate &&
                        edit.verb != EditVerb::Scale)
                        return false;
                    if (!owns(edit.node))
                        continue;
                    auto& row = pending.emplace_back();
                    if (!m_orphanTourCmds.empty() || !CmdToTour(*this, edit, row) ||
                        row.node != edit.node || row.name.empty() || !row.uuid.empty() ||
                        (row.verb != tour::Verb::SetTranslate &&
                         row.verb != tour::Verb::SetRotate && row.verb != tour::Verb::SetScale))
                        return false;
                }
                return true;
            };
            if (mappedInPlace() && PlainMeshRange(scene, anchor, first, end) &&
                PlainMeshRange(page, anchor, first, end) && preserveHistory()) {
                const auto preserved = pending.size();
                if (preserved) {
                    m_orphanTourCmds = std::move(pending);
                    std::erase_if(m_history, [&](const EditCmd& edit) {
                        return owns(edit.node) &&
                               (edit.verb == EditVerb::Translate || edit.verb == EditVerb::Rotate ||
                                edit.verb == EditVerb::Scale);
                    });
                    m_historyCursor = m_history.size();
                    SetTourDirty(false);
                }
                if (owns(m_selected) || std::any_of(m_selection.begin(), m_selection.end(), owns))
                    SetSelection(anchor);
                // All descendants go away together. Sever the two parent
                // links once, avoiding a sibling scan for every retired row.
                scene.hierarchy[anchor].firstChild = -1;
                page.hierarchy[anchor].firstChild = -1;
                for (uint32_t slot = end; slot-- > first;) {
                    tour::RetireNodeSlot(scene, slot);
                    tour::RetireNodeSlot(page, slot);
                    merged[slot] = UINT32_MAX;
                    m_sourceSlots[slot] = UINT32_MAX;
                    if (slot < w.flags.size())
                        w.flags[slot] = tour::IteratorFlagBit_None;
                }
                const auto before = w.drawItems.size();
                std::erase_if(w.drawItems, [&](const auto& item) { return owns(item.node); });
                w.RebuildDrawOrder();
                w.InvalidateLodCache();
                w.InvalidateStaticBvh();
                w.dirtyCull = true;
                ++w.gpuSceneTopologyRevision;
                ++m_sceneChangeRevision;
                ++m_tcpScene;
                m_referenceLayout.unloaded.insert(request.index);
                m_referenceLayout.prefabs.erase(request.index);
                if (request.index < m_refResolved.size())
                    m_refResolved[request.index].clear();
                if (m_prefabInspector.index == request.index)
                    m_prefabInspector = {};
                m_outliner.invalidate();
                m_revealNode = anchor;
                m_pickBounds = {};
                m_textureDemand = {};
                m_multiPivot = {};
                if (m_wysiwyg)
                    m_wysiwyg->NotifyCameraCut();
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start);
                Log("Unloaded " + m_references[request.index].name + " in place (" +
                    std::to_string(end - first) + " nodes, " +
                    std::to_string(before - w.drawItems.size()) + " draws, " +
                    std::to_string(preserved) + " retained overrides, " +
                    std::to_string(elapsed.count()) + " ms).");
                return;
            }
        }
    }
    // Serialize the same working definition as Save without a disk round trip.
    // Keep source-relative resolution, unsaved edits and the real save target.
    tour::Doc doc;
    const bool layering = bool(request.working);
    if (layering)
        doc = std::move(*request.working);
    else if (!BuildTourDoc(doc)) {
        Log("Cannot snapshot the working scene for reference reload.", console::Level::Error);
        return;
    }
    const auto cams = m_editorCams;
    const auto target = m_tourPath;
    const bool dirty = layering || TourDirty();
    const auto selected = WorldToCluster(m_selected);
    const auto owner = ReferenceForNode(m_selected);
    std::vector<uint32_t> expanded;
    m_outliner.forEachOpen(m_world->m_hierarchy, [&](uint32_t node) {
        if (const int slot = WorldToCluster(node); slot >= 0)
            expanded.push_back(uint32_t(slot));
    });
    std::vector<uint32_t> selection;
    for (auto node : m_selection)
        if (const int slot = WorldToCluster(node); slot >= 0)
            selection.push_back(uint32_t(slot));

    // The full binding defines document addresses. For a structural edit
    // rebuild that baseline rather than applying stale ordinals to new assets.
    const bool sameList = request.action != RefAction::Rebind;
    if (request.action == RefAction::Unload)
        m_referenceLayout.unloaded.insert(request.index);
    else if (request.action == RefAction::Load)
        m_referenceLayout.unloaded.erase(request.index);

    const bool ok = LoadGltfIntoWorld({}, target, &doc, sameList);
    m_tourPath = target;
    SetTourDirty(dirty);
    if (!cams.empty())
        m_editorCams = cams;
    if (!ok || !m_world) {
        Log("Reference reload failed.", console::Level::Error);
        return;
    }
    if (sameList) {
        for (auto slot : expanded)
            if (const auto node = PageToWorld(slot); node != UINT32_MAX)
                m_outliner.setOpen(m_world->m_hierarchy, node, true);
        for (auto slot : selection)
            if (const auto node = PageToWorld(slot); node != UINT32_MAX)
                m_selection.push_back(node);
        m_selected = PageToWorld(uint32_t(selected));
        if (m_selected == UINT32_MAX && !m_selection.empty())
            m_selected = m_selection.back();
        if (m_selected == UINT32_MAX && owner < m_references.size())
            SetSelection(RefPlaceholderNode(owner));
        m_revealNode = m_selected == UINT32_MAX ? RefPlaceholderNode(request.index) : m_selected;
    }
    if (layering && m_prefabInspector.index == request.index)
        ShowPrefabOverrides(request.index);
    Log("Rebound scene references (" + std::to_string(m_referenceLayout.unloaded.size()) +
        " unloaded in this session).");
}

void EditorApp::DrawReferencesPanel() {
    if (!m_showReferencesPanel)
        return;
    ImGui::SetNextWindowSize(ImVec2(870, 470), ImGuiCond_FirstUseEver);
    m_panelWindows.prepare("Reference editor");
    if (!ImGui::Begin("Reference editor", &m_showReferencesPanel)) {
        ImGui::End();
        return;
    }
    // Add = a file browser (a .tour pick — mesh sources are refused as
    // references; the name defaults to the path stem — Maya-style
    // namespaces apply at bind time).
    if (ImGui::Button("Add reference...")) {
        std::string picked;
        if (NativeOpenFile(picked) && !picked.empty())
            AddSceneReference(picked, {});
    }
    ImGui::SameLine();
    ImGui::TextDisabled(
        "%zu reference(s)%s", m_references.size(), !m_world ? " (no scene open)" : "");
    ImGui::SameLine();
    ImGui::TextDisabled("read-only trees; edits layer ON TOP (visibility/"
                        "TRS/attrs) — root namespace = this tour");
    // Mutating actions rebind the world (reload): never inside the row
    // loop — collect and apply after the table.
    int pendingRemove = -1;
    int pendingToggle = -1;
    bool pendingToggleVal = false;
    int pendingReplace = -1;
    if (ImGui::BeginTable("##refed",
                          6,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                              ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY)) {
        ImGui::TableSetupColumn("Visible", ImGuiTableColumnFlags_WidthFixed, 58.0f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 74.0f);
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Source");
        ImGui::TableSetupColumn("Nodes", ImGuiTableColumnFlags_WidthFixed, 52.0f);
        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 295.0f);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < m_references.size(); ++i) {
            const tour::ReferenceCmd& r = m_references[i];
            if (r.local)
                continue;
            const bool isRoot = r.root; // the scene's own source
            const uint32_t ph = RefPlaceholderNode(i);
            const bool bound = ph != UINT32_MAX;
            const bool unloaded = m_referenceLayout.unloaded.contains(i);
            // GUID-first existence (moves heal through the asset db),
            // recorded path second.
            const bool fileOk = RefSourceResolves(r.source, r.guid);
            const bool isTour = tour::PrefabById(r) || RefExt(r.source) == "tour";
            // Canonical RESOLVED source (bind-time): what the raw
            // tour string actually bound to — path-solver/symlink
            // users verify here. Empty = it did not resolve.
            const std::string resolved = isTour && m_referenceLayout.prefab(i) ? PrefabSource(i)
                                         : (i < m_refResolved.size())          ? m_refResolved[i]
                                                                               : std::string();
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::PushID(int(i));
            if (isRoot) {
                // The root reference IS the scene — no toggle.
                ImGui::TextDisabled("(root)");
            } else {
                bool en = r.enabled;
                if (ImGui::Checkbox("##en", &en)) {
                    pendingToggle = int(i);
                    pendingToggleVal = en;
                }
            }
            ImGui::TableSetColumnIndex(1);
            if (isRoot)
                ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "source");
            else if (unloaded)
                ImGui::TextDisabled("unloaded");
            else if (!r.enabled)
                ImGui::TextDisabled("hidden");
            else if (!fileOk)
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f), "missing");
            else if (!bound)
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "unbound");
            else
                ImGui::TextColored(ImVec4(0.45f, 0.9f, 0.45f, 1.0f), "loaded");
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%s", r.name.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("[%s]", isTour ? "tour" : "gltf");
            ImGui::TableSetColumnIndex(3);
            ImGui::TextDisabled("%s", r.source.c_str());
            // Asset UUID identity (the .meta GUID; moves/renames heal
            // through the project asset directory + rescan).
            ImGui::TextDisabled("uuid %s", r.guid.empty() ? "(none)" : r.guid.c_str());
            if (resolved.empty())
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f), "(unresolved)");
            else if (resolved != r.source)
                ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "-> %s", resolved.c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%d", (bound && m_world) ? RefSubtreeSize(m_world->m_hierarchy, ph) : 0);
            ImGui::TableSetColumnIndex(5);
            if (!isRoot) {
                if (m_referenceLayout.prefab(i)) {
                    if (ImGui::SmallButton("Overrides..."))
                        ShowPrefabOverrides(i);
                    ImGui::SameLine();
                }
                if (isTour && fileOk && ImGui::SmallButton("Edit prefab")) {
                    RequestOpenPrefab(PrefabSource(i));
                }
                if (isTour && fileOk)
                    ImGui::SameLine();
                if (bound && ImGui::SmallButton("Select"))
                    SetSelection(ph);
                ImGui::SameLine();
                if (ImGui::SmallButton(unloaded ? "Load" : "Unload"))
                    QueueReference(i, unloaded ? RefAction::Load : RefAction::Unload);
                if (!unloaded) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Reload"))
                        QueueReference(i, RefAction::Reload);
                }
                if (ImGui::SmallButton("Replace..."))
                    pendingReplace = int(i);
                ImGui::SameLine();
                if (ImGui::SmallButton("Remove"))
                    pendingRemove = int(i);
            } else {
                ImGui::TextDisabled("the scene itself");
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (pendingRemove >= 0)
        RemoveSceneReferenceAt(size_t(pendingRemove));
    if (pendingToggle >= 0)
        SetSceneReferenceEnabled(size_t(pendingToggle), pendingToggleVal);
    if (pendingReplace >= 0) {
        std::string picked;
        if (NativeOpenFile(picked) && !picked.empty() &&
            size_t(pendingReplace) < m_references.size()) {
            if (m_cookRunning) {
                Log("References: a cook is running — wait for it to "
                    "finish.");
            } else {
                // Same project-bound resolution as Add (auto-imports
                // out-of-project .gltf).
                std::string abs, rel, guid;
                if (ResolveReferenceAsset(picked, abs, rel, guid)) {
                    m_references[size_t(pendingReplace)].source = rel;
                    // A new source means new identity: never keep the
                    // old GUID.
                    m_references[size_t(pendingReplace)].guid = guid;
                    SaveTour();
                    Log("Reference replaced: '" + rel + "' (uuid " + guid +
                        ") — reloading to rebind.");
                    QueueReference();
                }
            }
        }
    }
    // Failed reference commands (from the last bind): a partially-
    // broken reference must never take the scene down — it lands here.
    if (!m_refIssues.empty()) {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                           "%zu reference issue(s) from the last bind:",
                           m_refIssues.size());
        ImGui::BeginChild("##refissues", ImVec2(0, 120), true);
        for (const std::string& issue : m_refIssues)
            ImGui::BulletText("%s", issue.c_str());
        ImGui::EndChild();
    }
    ImGui::End();
}

void EditorApp::DrawReferenceSection(uint32_t node) {
    // Only on reference placeholder nodes (the Inspector's general
    // transform/override blocks apply too — a reference is a node).
    if (!IsRefPlaceholder(node))
        return;
    auto it = std::find(m_refPlaceholders.begin(), m_refPlaceholders.end(), node);
    const size_t idx = size_t(std::distance(m_refPlaceholders.begin(), it));
    ImGui::Separator();
    ImGui::Text("Scene reference");
    if (idx < m_references.size()) {
        const tour::ReferenceCmd& r = m_references[idx];
        ImGui::TextDisabled("source: %s", r.source.c_str());
        ImGui::TextDisabled("uuid: %s", r.guid.empty() ? "(none)" : r.guid.c_str());
        if (RefExt(r.source) == "tour" && !r.root) {
            if (ImGui::Button("Open prefab"))
                RequestOpenPrefab(PrefabSource(idx));
        }

        ImGui::TextDisabled("[%s] %s",
                            RefExt(r.source) == "tour" ? "tour" : "gltf",
                            r.enabled ? "shown" : "hidden (kept in the scene)");
        ImGui::TextDisabled("read-only tree; edits layer on top (visibility/TRS/attrs); "
                            "toggling never removes nodes (stable ids, edits survive)");
        if (ImGui::Button("Remove reference (reload)"))
            RemoveSceneReference(node);
        ImGui::SameLine();
        if (ImGui::Button(r.enabled ? "Hide (keep)" : "Show"))
            SetSceneReferenceEnabled(idx, !r.enabled);
    }
    ImGui::TextDisabled("Add more: File > Add scene reference... (parent = selection)");
}

} // namespace editor

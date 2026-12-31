// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// World -> GPU scene database bridge. No raster or GPU cull consumers yet.
// Source keys refer to cluster registrations and cluster-LOCAL nodes, not
// the unstable merged World ::tour::NodeId or material-sorted drawItems index.

#include <Engine/App/world.h>
#include <Engine/Memory/arena.h>
#include <Engine/Renderer/gpu_scene_hierarchy.h>
#include <Engine/Renderer/gpu_scene_leaf.h>
#include <Engine/Renderer/gpu_scene_scene_prototype.h>
#include <Engine/Renderer/gpu_scene_upload.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tour::gpu_scene {

struct SourceKey {
    uint64_t registration = 0;
    uint32_t slot = InvalidIndex;
    uint32_t generation = 0;
    bool operator==(const SourceKey&) const = default;
};
struct SourceKeyHash {
    size_t operator()(const SourceKey& k) const noexcept {
        uint64_t h = k.registration ^ (uint64_t(k.slot) << 17) ^ (uint64_t(k.generation) << 39);
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        return size_t(h ^ (h >> 31));
    }
};
struct SourceRecord {
    SourceKey instance{};
    SourceKey mesh{};
    // Preserve authoritative double translation at the CPU -> GPU boundary.
    // The current World synchronizer can still supply glm::mat4 (converted
    // explicitly), but callers with doubles never round before splitting.
    glm::dmat4 globalModel{1.0};
    glm::vec4 localSphere{0.0f};
    uint32_t material = InvalidIndex;
    uint32_t flags = 0;
    // Resolved material-instance userData (World::ResolvedItemUserData): the
    // per-instance override when a material instance is bound, else the base
    // material default. Forwarded to the lit FS location-9 input.
    uint32_t userData = 0;
    uint32_t blockOrder = InvalidIndex;
    // Transient index for returning the binding to the current topology.
    // Persistent identity is still the registration + source slot + generation.
    uint32_t worldNode = InvalidIndex;
};
// Flattened root nodes in draw order within each movable block. Bind once
// per topology. The ordinary transform journal remains the CPU authority.
using InstanceBlocks = std::vector<std::vector<uint32_t>>;
struct LevelSource {
    float simplifyError = 0.0f;
    // Per-surface transient geometry registrations, in authored surface
    // order. A non-resident or unregistered surface slot is InvalidIndex.
    // surfaceCount is the AUTHORED surface count (1..kMaxSubmeshesPerLod);
    // it stays stable across residency so Lod.firstSubmesh/submeshCount and
    // the per-surface Submesh rows never reshuffle on streaming.
    std::array<uint32_t, kMaxSubmeshesPerLod> geometry{};
    uint32_t surfaceCount = 1u;
    bool resident = false;    // physical payload is in GPU memory
    bool boundsKnown = false; // including deferred metadata
    bool shadowOnly = false;  // skip in the lit view (AABB shadow proxy)
};

struct SyncStats {
    uint32_t created = 0, updated = 0, retired = 0;
    uint32_t meshesCreated = 0, meshesRetired = 0;
    bool leafPublicationOk = true;
    bool topologyReconciled = false;
    bool geometryRefreshed = false;
    uint32_t geometryMeshesVisited = 0;
    uint32_t userDataUpdated = 0;
};

// Conservative readiness gate for *future* draw consumers. An alive
// instance alone is not enough: topology, bounds and a physically resident
// filterable submesh must also be published. This does NOT activate the
// experimental GPU-scene draw path; existing renderer fallback is unchanged.
// Row generations are checked for instance->mesh; LOD/submesh rows are
// currently addressed by contiguous slot only, so this is not yet an
// end-to-end generation/flight publication proof.
[[nodiscard]] inline bool InstanceDrawReady(const RenderDatabase& db, Handle<Instance> id) {
    const Instance* instance = db.instances.Get(id);
    if (!instance)
        return false;
    const Handle<Mesh> meshId{instance->refs.x, instance->refs.y};
    const Mesh* mesh = db.meshes.Get(meshId);
    if (!mesh || !(mesh->flags & MeshFlagCompleteBounds) || mesh->lodCount == 0 ||
        mesh->lodCount > 16 || mesh->firstLod >= db.lods.Size() ||
        mesh->lodCount > db.lods.Size() - mesh->firstLod)
        return false;
    bool ready = false;
    for (uint32_t level = 0; level < mesh->lodCount; ++level) {
        const auto& lodRow = db.lods.Rows()[mesh->firstLod + level];
        if (lodRow.identity.y != 1 || !(lodRow.value.flags & LodFlagBoundsKnown))
            return false;
        const bool resident = (mesh->residentMask & (1u << level)) != 0;
        if (resident != ((lodRow.value.flags & LodFlagResident) != 0))
            return false;
        if (!resident)
            continue;
        // All-or-nothing: every surface of a resident LOD must be filterable
        // (a nonzero geometryId) for the LOD to be drawable. Never admit a
        // multi-surface LOD that would silently skip a primitive.
        if (!(lodRow.value.flags & LodFlagFilterable) || lodRow.value.submeshCount == 0u ||
            lodRow.value.submeshCount > kMaxSubmeshesPerLod ||
            lodRow.value.firstSubmesh >= db.submeshes.Size() ||
            lodRow.value.submeshCount > db.submeshes.Size() - lodRow.value.firstSubmesh)
            return false;
        for (uint32_t s = 0; s < lodRow.value.submeshCount; ++s) {
            const auto& sub = db.submeshes.Rows()[lodRow.value.firstSubmesh + s];
            if (sub.identity.y != 1 || sub.value.geometryId == InvalidIndex)
                return false;
        }
        ready = true;
    }
    return ready;
}

// Pure CPU reconciler; exposed independently so lifetime/dirty semantics
// can be tested without constructing a Vulkan renderer or a cooked pak.
class SceneRegistry {
  public:
    using InstanceId = Handle<Instance>;
    [[nodiscard]] InstanceId Find(SourceKey key) const {
        auto it = instances_.find(key);
        return it == instances_.end() ? InstanceId{} : it->second;
    }
    [[nodiscard]] uint32_t LiveCount() const {
        return static_cast<uint32_t>(instances_.size());
    }
    // Return delta batches in the order "retire old identities, upsert
    // live identities"; the same slot may reappear with a new generation.
    struct Deltas {
        std::vector<InstanceId> changed;
        std::vector<InstanceId> retired;
    };
    [[nodiscard]] Deltas TakeDeltas() {
        Deltas result{};
        result.changed.swap(changed_);
        result.retired.swap(retired_);
        return result;
    }
    void Clear(RenderDatabase& db) {
        for (const auto& kv : instances_) {
            retired_.push_back(kv.second);
            (void)db.instances.Erase(kv.second);
        }
        for (auto& kv : meshes_)
            EraseMesh(kv.second, db);
        instances_.clear();
        hints_.clear();
        meshes_.clear();
    }

    [[nodiscard]] Handle<Mesh> FindMesh(SourceKey key) const {
        const auto it = meshes_.find(key);
        return it == meshes_.end() ? Handle<Mesh>{} : it->second.id;
    }

    // Stable mesh slot, contiguous LOD span, and one submesh per LOD.
    // Publishing a streamed LOD changes residency/geometry fields IN PLACE;
    // chain reshaping replaces the dependent rows but retains mesh identity.
    // Returns false on invalid metadata / allocation failure. No GPU reader
    // can use these rows until the standard per-flight uploader completes.
    [[nodiscard]] bool PublishMesh(SourceKey key,
                                   std::span<const LevelSource> levels,
                                   bool allBoundsKnown,
                                   RenderDatabase& db) {
        auto it = meshes_.find(key);
        if (it == meshes_.end() || levels.empty() || levels.size() > 16) {
            if (it == meshes_.end()) {
                const char* e = std::getenv("TOURMALINE_PHYSICAL_DIAG");
                if (e && std::atoi(e) != 0)
                    std::fprintf(stderr,
                                 "[GeoDiag] PublishMesh: mesh source "
                                 "reg=%llu slot=%u gen=%u NOT in registry\n",
                                 (unsigned long long)key.registration,
                                 key.slot,
                                 key.generation);
            }
            return false;
        }
        MeshState& state = it->second;
        const size_t count = levels.size();
        // Validate surface counts and compute the contiguous submesh span.
        uint32_t totalSubmeshes = 0;
        for (size_t i = 0; i < count; ++i) {
            if (levels[i].surfaceCount == 0u || levels[i].surfaceCount > kMaxSubmeshesPerLod) {
                const char* e = std::getenv("TOURMALINE_PHYSICAL_DIAG");
                if (e && std::atoi(e) != 0)
                    std::fprintf(stderr,
                                 "[GeoDiag] PublishMesh: bad surfaceCount=%u at LOD %zu\n",
                                 levels[i].surfaceCount,
                                 i);
                return false;
            }
            totalSubmeshes += levels[i].surfaceCount;
        }
        // Reshape the child rows when the LOD count OR any per-LOD surface
        // count changed. Surface count is authored and stable across
        // streaming, so the common path never reshuffles submesh identity.
        bool reshape = state.count != count;
        if (!reshape) {
            for (size_t i = 0; i < count; ++i)
                if (state.surfaceCounts[i] != levels[i].surfaceCount) {
                    reshape = true;
                    break;
                }
        }
        if (reshape) {
            // Max LOD chain is 16, max surfaces per LOD is 16, so the
            // payloads and handles fit in a fixed stack array. No heap
            // vector or per-update allocation.
            std::array<Submesh, 16 * kMaxSubmeshesPerLod> subValues{};
            std::array<Lod, 16> lodValues{};
            std::array<Handle<Submesh>, 16 * kMaxSubmeshesPerLod> subs{};
            std::array<Handle<Lod>, 16> lods{};
            if (!db.submeshes.InsertContiguous(subValues.data(), totalSubmeshes, subs.data()))
                return false;
            if (!db.lods.InsertContiguous(lodValues.data(), count, lods.data())) {
                for (size_t i = 0; i < totalSubmeshes; ++i)
                    (void)db.submeshes.Erase(subs[i]);
                return false;
            }
            for (size_t i = 0; i < state.count; ++i) {
                (void)db.lods.Erase(state.lods[i]);
                for (uint32_t s = 0; s < state.surfaceCounts[i]; ++s)
                    (void)db.submeshes.Erase(state.submeshes[i][s]);
            }
            state.lods = lods;
            for (uint32_t lvl = 0, slot = 0; lvl < count; ++lvl) {
                for (uint32_t s = 0; s < levels[lvl].surfaceCount; ++s, ++slot)
                    state.submeshes[lvl][s] = subs[slot];
                state.surfaceCounts[lvl] = levels[lvl].surfaceCount;
            }
            for (size_t i = count; i < 16; ++i)
                state.surfaceCounts[i] = 0u;
            state.count = static_cast<uint32_t>(count);
        }
        uint32_t residentMask = 0;
        for (uint32_t level = 0; level < count; ++level) {
            const LevelSource& src = levels[level];
            // All-or-nothing filterability: a resident LOD is only filterable
            // when EVERY authored surface has a registered geometry.
            bool filterable = src.resident;
            if (filterable) {
                for (uint32_t s = 0; s < src.surfaceCount; ++s)
                    if (src.geometry[s] == InvalidIndex) {
                        filterable = false;
                        break;
                    }
            }
            if (src.resident)
                residentMask |= 1u << level;
            for (uint32_t s = 0; s < src.surfaceCount; ++s) {
                const Submesh sub{
                    filterable ? src.geometry[s] : InvalidIndex, InvalidIndex, InvalidIndex, 0u};
                const Submesh* prevSub = db.submeshes.Get(state.submeshes[level][s]);
                if ((!prevSub || std::memcmp(prevSub, &sub, sizeof(sub)) != 0) &&
                    !db.submeshes.Update(state.submeshes[level][s], sub))
                    return false;
            }
            const Lod lod{state.submeshes[level][0].slot,
                          src.surfaceCount,
                          src.simplifyError,
                          (src.resident ? LodFlagResident : 0u) |
                              (src.boundsKnown ? LodFlagBoundsKnown : 0u) |
                              (filterable ? LodFlagFilterable : 0u) |
                              (src.shadowOnly ? LodFlagShadowOnly : 0u)};
            const Lod* prevLod = db.lods.Get(state.lods[level]);
            if ((!prevLod || std::memcmp(prevLod, &lod, sizeof(lod)) != 0) &&
                !db.lods.Update(state.lods[level], lod))
                return false;
        }
        const Mesh desc{state.lods.front().slot,
                        uint32_t(count),
                        residentMask,
                        allBoundsKnown ? MeshFlagCompleteBounds : 0u};
        const Mesh* old = db.meshes.Get(state.id);
        if ((!old || std::memcmp(old, &desc, sizeof(desc)) != 0) &&
            !db.meshes.Update(state.id, desc))
            return false;
        return true;
    }

    static void SetTransform(Instance& out, const glm::dmat4& model) {
        // The translation stays double until SplitDoubleFloat; only the
        // affine basis is rounded. Never convert the entire dmat4 to mat4.
        out.worldPosition = tour::SplitDoubleFloat(glm::dvec3(model[3]));
        out.basisX = glm::vec4(glm::vec3(model[0]), 0.0f);
        out.basisY = glm::vec4(glm::vec3(model[1]), 0.0f);
        out.basisZ = glm::vec4(glm::vec3(model[2]), 0.0f);
    }

    [[nodiscard]] bool UpdateGlobal(SourceKey key, const glm::dmat4& model, RenderDatabase& db) {
        auto it = instances_.find(key);
        if (it == instances_.end())
            return false;
        return UpdateBound(it->second, model, db);
    }

    [[nodiscard]] bool UpdateBound(InstanceId id, const glm::dmat4& model, RenderDatabase& db) {
        if (!UpdateRow(id, model, db))
            return false;
        changed_.push_back(id);
        return true;
    }

    // Cached block handles keep their membership. The caller schedules
    // one bounds refit per changed chunk instead of reclassifying each row.
    [[nodiscard]] static bool UpdateRow(InstanceId id,
                                        const glm::dmat4& model,
                                        RenderDatabase& db) {
        const Instance* existing = db.instances.Get(id);
        if (!existing)
            return false;
        Instance next = *existing;
        SetTransform(next, model);
        if (std::memcmp(existing, &next, sizeof(Instance)) == 0)
            return false;
        return db.instances.Update(id, next);
    }

    // Current Scene journals still publish float matrices. This adapter
    // is deliberate and isolated; the dmat4 overload is authoritative
    // when a double transform source is available.
    [[nodiscard]] bool UpdateGlobal(SourceKey key, const glm::mat4& model, RenderDatabase& db) {
        return UpdateGlobal(key, glm::dmat4(model), db);
    }

    SyncStats Reconcile(std::span<const SourceRecord> sources,
                        RenderDatabase& db,
                        std::span<InstanceId> bindings = {},
                        bool cacheBindings = false) {
        std::fill(bindings.begin(), bindings.end(), InstanceId{});
        // Only streaming worlds retain hints between topology changes.
        // Neither the merged node nor the previous draw order owns an ID.
        hints_.resize(cacheBindings ? bindings.size() : 0);
        seen_.assign(db.instances.Size(), 0);
        size_t distinct = 0;
        SyncStats stats{};
        // A district change can leave hundreds of thousands of instances
        // untouched. Mark their existing records instead of building two
        // temporary hash sets and allocating a node per instance.
        for (const SourceRecord& r : sources) {
            if (!r.instance.registration || !r.mesh.registration)
                continue;
            // The merged node is only a locality hint. Verify both the
            // source lifetime and the database generation before reuse.
            auto* hint = r.worldNode < hints_.size() ? &hints_[r.worldNode] : nullptr;
            const auto prior = hint && hint->key == r.instance && db.instances.Contains(hint->id)
                                   ? hint->id
                                   : Find(r.instance);
            if (prior && (prior.slot >= seen_.size() || seen_[prior.slot] == prior.generation))
                continue;
            auto mesh = meshes_.find(r.mesh);
            if (mesh == meshes_.end()) {
                // Placeholder deliberately advertises NO resident LOD.
                // Geometry and LOD tables are populated in a later PR.
                auto handle = db.meshes.Insert(Mesh{});
                if (!handle)
                    continue;
                mesh = meshes_.emplace(r.mesh, MeshState{handle, {}, {}, 0}).first;
                ++stats.meshesCreated;
            }
            mesh->second.seen = true;
            Instance data{};
            SetTransform(data, r.globalModel);
            data.localSphere = r.localSphere; // LOD0 sphere only
            data.refs =
                glm::uvec4(mesh->second.id.slot, mesh->second.id.generation, r.material, r.flags);
            data.userData = r.userData;
            auto id = prior;
            if (!id) {
                id = db.instances.Insert(data);
                if (!id)
                    continue;
                instances_.emplace(r.instance, id);
                changed_.push_back(id);
                ++stats.created;
                if (id.slot >= seen_.size())
                    seen_.resize(size_t(id.slot) + 1);
            } else {
                const Instance* old = db.instances.Get(id);
                if (old && std::memcmp(old, &data, sizeof(data)) != 0 &&
                    db.instances.Update(id, data)) {
                    changed_.push_back(id);
                    ++stats.updated;
                }
            }
            seen_[id.slot] = id.generation;
            ++distinct;
            if (r.worldNode < bindings.size())
                bindings[r.worldNode] = id;
            if (hint)
                *hint = {r.instance, id};
        }
        // Pure additions do not need a sweep of the full registry.
        if (distinct != instances_.size()) {
            for (auto it = instances_.begin(); it != instances_.end();) {
                const auto id = it->second;
                if (id.slot < seen_.size() && seen_[id.slot] == id.generation) {
                    ++it;
                    continue;
                }
                retired_.push_back(id);
                (void)db.instances.Erase(id);
                it = instances_.erase(it);
                ++stats.retired;
            }
        }
        for (auto it = meshes_.begin(); it != meshes_.end();) {
            if (!it->second.seen) {
                EraseMesh(it->second, db);
                it = meshes_.erase(it);
                ++stats.meshesRetired;
            } else {
                it->second.seen = false;
                ++it;
            }
        }
        return stats;
    }

  private:
    struct Hint {
        SourceKey key;
        InstanceId id;
    };
    std::vector<Hint> hints_;
    std::vector<uint32_t> seen_;
    struct MeshState {
        Handle<Mesh> id{};
        std::array<Handle<Lod>, 16> lods{};
        std::array<std::array<Handle<Submesh>, kMaxSubmeshesPerLod>, 16> submeshes{};
        std::array<uint32_t, 16> surfaceCounts{}; // authored surface count per LOD
        uint32_t count = 0;
        bool seen = false;
    };
    static void EraseMesh(MeshState& state, RenderDatabase& db) {
        for (uint32_t i = 0; i < state.count; ++i) {
            (void)db.lods.Erase(state.lods[i]);
            for (uint32_t s = 0; s < state.surfaceCounts[i]; ++s)
                (void)db.submeshes.Erase(state.submeshes[i][s]);
        }
        (void)db.meshes.Erase(state.id);
        state.count = 0;
    }
    std::vector<InstanceId> changed_;
    std::vector<InstanceId> retired_;
    std::unordered_map<SourceKey, InstanceId, SourceKeyHash> instances_;
    std::unordered_map<SourceKey, MeshState, SourceKeyHash> meshes_;
};

// Per-renderer adapter: one O(renderables + source nodes) pass per topology
// revision, then O(changed nodes) in steady state. Scene's change journal is
// consumed after global transform recalculation, not before.
class WorldSynchronizer {
  public:
    // A provider can be replaced without editing the world's topology.
    void InvalidateBlockLayout() {
        revision_ = ~uint64_t(0);
    }
    // Resolves the per-surface transient geometry registrations for a LOD
    // (worldMesh, lod). Returns one ID per authored surface (1..16) in
    // surface order; a non-resident/unregistered surface is InvalidIndex. An
    // empty span means the LOD has no surfaces (never filterable). The span
    // is caller-owned and only valid for the duration of the Synchronize call.
    using GeometryLookup = std::function<std::span<const uint32_t>(uint32_t, uint32_t)>;
    SyncStats Synchronize(World& world,
                          RenderDatabase& db,
                          uint64_t geometryRevision = 0,
                          const GeometryLookup& geometryLookup = {},
                          const InstanceBlocks& blocks = {}) {
        if (world_ != &world) {
            Reset(db);
            world_ = &world;
        }
        SyncStats stats{};
        if (revision_ != world.gpuSceneTopologyRevision || blocks.empty() != blockNodes_.empty()) {
            // Persistent source identity mapping: AppArena, not a heap vector.
            const size_t nodeCount = world.m_hierarchy.hierarchy.size();
            const bool rebuildLeaves = !blockNodes_.empty() || !blocks.empty();
            blockNodes_.clear();
            if (!blocks.empty()) {
                blockNodes_.resize(nodeCount);
                uint32_t order = 0, chunk = 0;
                for (const auto& block : blocks) {
                    for (size_t i = 0; i < block.size(); ++i) {
                        // One fused-cull lane walks a whole leaf serially.
                        if (i % 64 == 0)
                            ++chunk;
                        if (block[i] >= nodeCount || blockNodes_[block[i]].chunk)
                            throw std::invalid_argument("Invalid or duplicate instance block node");
                        blockNodes_[block[i]] = {chunk, order++};
                    }
                }
            }
            if (nodeCount > nodeKeyCapacity_) {
                // AppArena is monotonic. Reserve room for small district
                // arrivals instead of copying the island into it each time.
                const size_t capacity =
                    world.PageStreamer() ? nodeCount + nodeCount / 8 : nodeCount;
                nodeKeys_ = static_cast<SourceKey*>(
                    smvk::AppArena().Allocate(capacity * sizeof(SourceKey), alignof(SourceKey)));
                std::uninitialized_value_construct_n(nodeKeys_, capacity);
                using Id = SceneRegistry::InstanceId;
                nodeInstances_ =
                    static_cast<Id*>(smvk::AppArena().Allocate(capacity * sizeof(Id), alignof(Id)));
                std::uninitialized_value_construct_n(nodeInstances_, capacity);
                nodeKeyCapacity_ = capacity;
            }
            nodeKeyCount_ = nodeCount;
            if (nodeKeyCount_)
                std::fill_n(nodeKeys_, nodeKeyCount_, SourceKey{});
            for (size_t i = 0; i < world.pages.size() && i < world.pageMergedNodes.size(); ++i) {
                const WorldPage* c = world.pages[i].get();
                if (!c)
                    continue;
                const auto owner = world.gpuScenePageIds.find(c);
                if (owner == world.gpuScenePageIds.end())
                    continue;
                const auto& nodes = world.pageMergedNodes[i];
                for (uint32_t local = 0; local < nodes.size(); ++local) {
                    const uint32_t merged = nodes[local];
                    if (merged == InvalidIndex || merged >= nodeKeyCount_)
                        continue;
                    const uint32_t gen =
                        local < c->m_hierarchy.nodeGeneration.size()
                            ? (c->m_hierarchy.nodeGeneration[local] & ::tour::kNodeGenMask)
                            : 0;
                    nodeKeys_[merged] = {owner->second, local, gen};
                }
            }
            // Direct gameplay nodes are World-owned, not WorldPage-local. Give them
            // a distinct registration allocated from the same namespace as
            // WorldPage registrations; the generational node handle prevents ABA
            // when a removed gameplay slot is reused. The mesh below still
            // resolves through its actual WorldPage-backed resource owner.
            for (::tour::NodeHandle handle : world.gameNodes_) {
                if (!world.IsGameNode(handle))
                    continue;
                const uint32_t slot = ::tour::NodeHandleSlot(handle);
                if (slot < nodeKeyCount_ && !nodeKeys_[slot].registration)
                    nodeKeys_[slot] = {world.gpuSceneGameNodeRegistration,
                                       slot,
                                       ::tour::NodeGenerationOf(world.m_hierarchy, slot)};
            }
            // The source-record list is only consumed by Reconcile below.
            // Allocate it from the current FrameArena; no persistent heap vector.
            const size_t maxRecords = world.drawItems.size();
            auto* records = maxRecords
                                ? static_cast<SourceRecord*>(smvk::FrameArena().Allocate(
                                      maxRecords * sizeof(SourceRecord), alignof(SourceRecord)))
                                : nullptr;
            // Register the original prototype meshes once. The expansion shader
            // skips those flat rows when emitting the placed copies.
            std::vector<uint8_t> isCellNode;
            for (size_t i = 0; i < world.pages.size() && i < world.pageMergedNodes.size(); ++i) {
                const auto* page = world.pages[i].get();
                if (!page || page->hierarchyInstances.empty())
                    continue;
                if (isCellNode.empty())
                    isCellNode.resize(nodeCount);
                const auto& nodes = world.pageMergedNodes[i];
                std::unordered_set<uint64_t> marked;
                for (const auto& rec : page->hierarchyInstances) {
                    const uint64_t key = (uint64_t(rec.hierarchyStart) << 32) | rec.hierarchyCount;
                    if (!marked.insert(key).second || !ValidPrototype(nodes, rec, nodeCount))
                        continue;
                    for (uint32_t k = 0; k < rec.hierarchyCount; ++k)
                        isCellNode[nodes[rec.hierarchyStart + k]] = 1;
                }
            }
            // The same mesh often appears in thousands of draw items.
            // Collect once per live world slot before sorting by source.
            const size_t maxMeshes = std::min<size_t>(world.meshLocations.size(), maxRecords);
            std::vector<uint8_t> collected(world.meshLocations.size());
            auto* scratchMeshes =
                maxMeshes ? static_cast<MeshSourceEntry*>(smvk::FrameArena().Allocate(
                                maxMeshes * sizeof(MeshSourceEntry), alignof(MeshSourceEntry)))
                          : nullptr;
            size_t recordCount = 0;
            userDataBindings_.clear();
            hasVegetation_ = false;
            size_t meshCount = 0;
            // Diagnostic (TOURMALINE_PHYSICAL_DIAG=1): count the draw items whose
            // mesh source is skipped, so a "held" instance can be traced to its
            // exact residency gap (stale index vs missing key vs null cluster).
            static const bool s_diag = [] {
                const char* e = std::getenv("TOURMALINE_PHYSICAL_DIAG");
                return e && std::atoi(e) != 0;
            }();
            uint32_t skipStaleIndex = 0, skipNoKey = 0, skipNoCluster = 0, skipNoOwner = 0;
            for (const World::RenderItem& item : world.drawItems) {
                if (item.node >= nodeKeyCount_ ||
                    item.node >= world.m_hierarchy.globalTransform.size() ||
                    item.mesh >= world.meshLocations.size()) {
                    if (s_diag)
                        ++skipStaleIndex;
                    continue;
                }
                const SourceKey key = nodeKeys_[item.node];
                if (!key.registration) {
                    if (s_diag)
                        ++skipNoKey;
                    continue;
                }
                const World::MeshLocation& loc = world.meshLocations[item.mesh];
                if (!loc.cluster || !loc.handle.valid()) {
                    if (s_diag)
                        ++skipNoCluster;
                    continue;
                }
                const auto owner = world.gpuScenePageIds.find(loc.cluster);
                if (owner == world.gpuScenePageIds.end()) {
                    if (s_diag)
                        ++skipNoOwner;
                    continue;
                }
                SourceRecord record{};
                record.worldNode = item.node;
                if (!blockNodes_.empty())
                    record.blockOrder = blockNodes_[item.node].order;
                record.instance = key;
                record.mesh = {owner->second, loc.handle.index(), loc.handle.gen()};
                if (!collected[item.mesh]) {
                    collected[item.mesh] = 1;
                    std::construct_at(scratchMeshes + meshCount++,
                                      MeshSourceEntry{record.mesh, item.mesh});
                }
                record.globalModel = tour::GlobalTransformDouble(world.m_hierarchy, item.node);
                record.material = item.material; // interim World index
                record.userData = world.ResolvedItemUserData(item);
                if (item.materialInstance != 0)
                    userDataBindings_.push_back({item.materialInstance, item.node, item.material});
                // Closeup fades need a discarding MASK depth pass, even if the
                // authored material is opaque. The FS applies the distance
                // factor every frame, so no per-camera CPU publication is
                // required for the fade band.
                record.flags = static_cast<uint32_t>(item.flags);
                if (tour::IsDitherCloseupNode(world.m_hierarchy, int(item.node)))
                    record.flags |= kDitherCloseupFlags;
                // Per-instance pipeline classification, independent of
                // mesh sharing. Keep legacy admission until both raster
                // and depth PSO bins are wired end-to-end.
                if (const auto* material = world.GetMaterial(item.material)) {
                    if (material->doubleSided)
                        record.flags |= InstanceFlagDoubleSided;
                    if (MaterialFlagsFromWord(material->values.emissiveFactor.w) &
                        kMaterialFlagVegetation) {
                        record.flags |= InstanceFlagVegetation;
                        hasVegetation_ = true;
                    }
                }
                // Material shader family is a BASE-MATERIAL property; bake
                // it into the instance flags so the GPU work selector can
                // bin ProjectLit draws into their own pipeline classes
                // without a per-instance material-table fetch.
                if (world.ShaderFamilyOf(item.material) == tour::MaterialShaderFamily::ProjectLit)
                    record.flags |= InstanceFlagProjectLit;
                // Skinned meshes are GPU-admitted now: mark the instance so
                // the raster/mesh legs fetch the deformed heap and the cull
                // stages treat its bind-pose bounds as unsafe.
                if (const StaticMesh* base = world.GetMesh(item.mesh); base && base->skinned)
                    record.flags |= InstanceFlagSkinned;
                // Union the bounds of EVERY cooked LOD, including payloads
                // that are currently deferred. Bounds must not shrink on
                // eviction or the GPU would cull geometry after promotion.
                if (item.mesh < world.lodChains.size()) {
                    const auto& levels = world.lodChains[item.mesh].levels;
                    bool anyBounds = false;
                    glm::vec3 bmin(0.0f), bmax(0.0f);
                    for (const auto& level : levels) {
                        if (!level.boundsKnown)
                            continue;
                        if (!anyBounds) {
                            bmin = level.boundsMin;
                            bmax = level.boundsMax;
                            anyBounds = true;
                        } else {
                            bmin = glm::min(bmin, level.boundsMin);
                            bmax = glm::max(bmax, level.boundsMax);
                        }
                    }
                    if (anyBounds) {
                        const glm::vec3 center = bmin + (bmax - bmin) * 0.5f;
                        // Conservative across float32 rounding: the sphere
                        // must contain every AABB corner, including after
                        // the center was rounded to float32. Round the
                        // resulting radius up rather than letting streamed
                        // LOD admission spuriously fail by one ULP.
                        const glm::dvec3 c(center);
                        const glm::dvec3 lo(bmin), hi(bmax);
                        const glm::dvec3 reach = glm::max(glm::abs(lo - c), glm::abs(hi - c));
                        const float radius = std::nextafter(static_cast<float>(glm::length(reach)),
                                                            std::numeric_limits<float>::infinity());
                        record.localSphere = glm::vec4(center, radius);
                    }
                }
                // Local displacement is clamped in vegetation_wind.hlsli.
                if ((record.flags & InstanceFlagVegetation) && record.localSphere.w > 0.0f)
                    record.localSphere.w += 0.25f;
                if (!isCellNode.empty() && isCellNode[item.node])
                    record.flags |= InstanceFlagHierarchyPrototype;
                new (records + recordCount++) SourceRecord(record);
            }
            if (s_diag)
                std::fprintf(stderr,
                             "[SyncDiag] drawItems=%zu skipped: staleIndex=%u noKey=%u "
                             "noCluster=%u noOwner=%u (records=%zu)\n",
                             world.drawItems.size(),
                             skipStaleIndex,
                             skipNoKey,
                             skipNoCluster,
                             skipNoOwner,
                             recordCount);
            // New slots are sequential. Group each block's payloads into a
            // single upload span while preserving existing generational IDs.
            if (!blocks.empty() && recordCount)
                std::stable_sort(records, records + recordCount, [](const auto& a, const auto& b) {
                    return a.blockOrder < b.blockOrder;
                });
            stats = registry_.Reconcile(std::span<const SourceRecord>(records, recordCount),
                                        db,
                                        {nodeInstances_, nodeKeyCount_},
                                        world.PageStreamer() != nullptr);
            std::destroy_n(records, recordCount);
            stats.topologyReconciled = true;
            std::sort(userDataBindings_.begin(),
                      userDataBindings_.end(),
                      [](const auto& a, const auto& b) { return a.handle < b.handle; });
            // Read-only hierarchical-instancing diagnostic (TOURMALINE_GRID_DIAG=1):
            // report the repeated-subtree (grid cell) reduction, no DB mutation.
            if (const char* e = std::getenv("TOURMALINE_GRID_DIAG"); e && std::atoi(e) != 0) {
                const tour::gpu_scene::hierarchy::GridDetection det = DiagnoseGrid();
                std::unordered_set<uint32_t> mats;
                size_t nonRoot = 0;
                for (size_t i = 0; i < world.m_hierarchy.hierarchy.size(); ++i)
                    if (world.m_hierarchy.hierarchy[i].parent >= 0)
                        ++nonRoot;
                for (const auto& item : world.drawItems)
                    mats.insert(item.material);
                size_t hierarchyRecords = 0;
                for (const auto& page : world.pages)
                    if (page)
                        hierarchyRecords += page->hierarchyInstances.size();
                std::fprintf(stderr,
                             "[GridDiag] detected=%d cells=%u prototypes=%u meshesPerCell=%u "
                             "flatInstances=%u distinctMaterials=%zu hierarchyRecords=%zu "
                             "nodes=%zu nonRoot=%zu emittedInstances=%u hierarchyRender=1\n",
                             det.detected ? 1 : 0,
                             det.cellCount,
                             det.prototypeCount,
                             det.meshPerCell,
                             det.flatInstances,
                             mats.size(),
                             hierarchyRecords,
                             world.m_hierarchy.hierarchy.size(),
                             nonRoot,
                             db.instances.LiveCount());
            }
            EmitHierarchyInstances(world, db);
            hierarchyIndex_.Rebuild(db.hierarchyInstances.Rows());
            // Retain a sorted, de-duplicated mesh source map in AppArena.
            // Geometry-only revisions must never rebuild it from drawItems.
            auto meshLess = [](const MeshSourceEntry& a, const MeshSourceEntry& b) {
                return std::tie(a.source.registration, a.source.slot, a.source.generation) <
                       std::tie(b.source.registration, b.source.slot, b.source.generation);
            };
            if (meshCount > 1)
                std::sort(scratchMeshes, scratchMeshes + meshCount, meshLess);
            size_t uniqueCount = 0;
            for (size_t i = 0; i < meshCount; ++i) {
                if (uniqueCount == 0 ||
                    !(scratchMeshes[i].source == scratchMeshes[uniqueCount - 1].source))
                    scratchMeshes[uniqueCount++] = scratchMeshes[i];
            }
            if (uniqueCount > meshSourceCapacity_) {
                meshSources_ = static_cast<MeshSourceEntry*>(smvk::AppArena().Allocate(
                    uniqueCount * sizeof(MeshSourceEntry), alignof(MeshSourceEntry)));
                std::uninitialized_value_construct_n(meshSources_, uniqueCount);
                meshSourceCapacity_ = uniqueCount;
            }
            meshSourceCount_ = uniqueCount;
            if (uniqueCount)
                std::copy_n(scratchMeshes, uniqueCount, meshSources_);
            std::destroy_n(scratchMeshes, meshCount);
            // A failed streamed geometry update must not publish stale
            // mesh/LOD residency to this frame's GPU readers. Leave both
            // revision cursors untouched so the next frame retries the
            // topology + geometry publication rather than caching failure.
            stats.leafPublicationOk =
                PublishGeometry(world, db, geometryLookup, stats.geometryMeshesVisited);
            stats.geometryRefreshed = true;
            if (!stats.leafPublicationOk)
                return stats;
            const bool meshPublicationChanged = geometryRevision_ != geometryRevision;
            revision_ = world.gpuSceneTopologyRevision;
            userDataRevision_ = world.userDataRevision;
            geometryRevision_ = geometryRevision;
            if (rebuildLeaves) {
                leafIndex_.Clear();
                leafRegistry_.Clear(db);
                (void)registry_.TakeDeltas();
                for (size_t node = 0; node < nodeKeyCount_; ++node) {
                    if (const auto id = nodeInstances_[node])
                        leafRegistry_.Upsert(
                            id, db, blockNodes_.empty() ? 0 : blockNodes_[node].chunk);
                }
                stats.leafPublicationOk = leafRegistry_.Flush(db);
            } else {
                stats.leafPublicationOk = SyncLeaves(db, meshPublicationChanged);
            }
            world.m_hierarchy.gpuSceneGlobalChanges.clear();
            std::fill(world.m_hierarchy.gpuSceneGlobalQueued.begin(),
                      world.m_hierarchy.gpuSceneGlobalQueued.end(),
                      uint8_t(0));
            return stats;
        }
        // A geometry-only revision updates shared mesh/LOD/submesh rows without
        // scanning drawItems, rebuilding nodeKeys, or reconciling instances.
        const bool meshPublicationChanged = geometryRevision_ != geometryRevision;
        if (meshPublicationChanged) {
            stats.leafPublicationOk =
                PublishGeometry(world, db, geometryLookup, stats.geometryMeshesVisited);
            stats.geometryRefreshed = true;
            if (!stats.leafPublicationOk)
                return stats; // keep prior revision; retry before any GPU upload
            geometryRevision_ = geometryRevision;
        }
        if (userDataRevision_ != world.userDataRevision)
            RefreshUserData(world, db, stats);
        // The scene queues each changed node once until we drain the journal.
        // Consume its final transform via the topology's generational handle.
        // UpdateRow also rejects redundant writes. Leaf publication sorts
        // changes by cell and member, independent of journal order.
        auto& dirty = world.m_hierarchy.gpuSceneGlobalChanges;
        uint32_t previousChunk = 0;
        for (::tour::NodeId node : dirty) {
            if (node < world.m_hierarchy.gpuSceneGlobalQueued.size())
                world.m_hierarchy.gpuSceneGlobalQueued[node] = 0;
            if (node >= nodeKeyCount_ || !nodeInstances_[node] ||
                node >= world.m_hierarchy.globalTransform.size())
                continue;
            const auto id = nodeInstances_[node];
            const auto model = tour::GlobalTransformDouble(world.m_hierarchy, node);
            const uint32_t chunk = blockNodes_.empty() ? 0 : blockNodes_[node].chunk;
            if (chunk) {
                if (SceneRegistry::UpdateRow(id, model, db)) {
                    if (previousChunk != chunk)
                        leafRegistry_.RefitChunk(chunk);
                    previousChunk = chunk;
                    ++stats.updated;
                }
            } else if (registry_.UpdateBound(id, model, db)) {
                ++stats.updated;
            }
        }
        dirty.clear();
        stats.leafPublicationOk = SyncLeaves(db, meshPublicationChanged);
        return stats;
    }
    [[nodiscard]] const HierarchySpatialIndex& HierarchyIndex() const {
        return hierarchyIndex_;
    }
    // The RT pass runs before Synchronize. Never resolve a previous page's
    // transform indices against a different topology.
    [[nodiscard]] std::span<const uint32_t> HierarchySources(const World& world) const {
        if (world_ != &world || revision_ != world.gpuSceneTopologyRevision)
            return {};
        return hierarchySources_;
    }
    void Reset(RenderDatabase& db) {
        hierarchySources_.clear();
        hierarchyIndex_.Rebuild({});
        blockNodes_.clear();
        userDataBindings_.clear();
        db.hierarchyInstances = {};
        db.hierarchyTransforms = {};
        leafIndex_.Clear();
        leafRegistry_.Clear(db);
        registry_.Clear(db);
        (void)registry_.TakeDeltas();
        nodeKeyCount_ = 0;
        meshSourceCount_ = 0; // Retain AppArena capacity for subsequent Worlds.
        revision_ = ~uint64_t(0);
        geometryRevision_ = ~uint64_t(0);
        world_ = nullptr;
        hasVegetation_ = false;
    }
    [[nodiscard]] bool HasVegetation() const noexcept {
        return hasVegetation_;
    }
    [[nodiscard]] std::vector<LeafTicket> LeafTickets(const RenderDatabase& db) const {
        return leafRegistry_.Tickets(db);
    }
    [[nodiscard]] std::span<const LeafTicket> LeafTicketsFrame(const RenderDatabase& db) const {
        return leafRegistry_.TicketsFrame(db);
    }
    // Borrowed until the next Synchronize or Reset.
    [[nodiscard]] std::span<const LeafTicket> PublishedLeafTickets(const RenderDatabase& db) {
        return leafRegistry_.PublishedTickets(db);
    }
    [[nodiscard]] FrameCandidateSelection SelectPublishedLeaves(const RenderDatabase& db,
                                                                const RelativeFrustum& view,
                                                                uint32_t maxCandidates) {
        return leafIndex_.Select(db, leafRegistry_, view, MaxPassedLeafRanges, maxCandidates);
    }
    [[nodiscard]] size_t LeafCount() const {
        return leafRegistry_.LeafCount();
    }
    // The leaf a live instance belongs to (empty = no published membership).
    [[nodiscard]] Handle<Leaf> LeafForInstance(SceneRegistry::InstanceId id) const {
        return leafRegistry_.LeafForInstance(id);
    }
    [[nodiscard]] SceneRegistry::InstanceId Find(SourceKey k) const {
        return registry_.Find(k);
    }
    [[nodiscard]] Handle<Mesh> FindMesh(SourceKey k) const {
        return registry_.FindMesh(k);
    }
    // These lookups refer to the current topology only. Reconcile already
    // resolved a generational ID for each admitted source. Duplicate and
    // non-draw nodes may have no direct binding, so retain key lookup.
    [[nodiscard]] SceneRegistry::InstanceId InstanceForNode(::tour::NodeId node) const {
        if (node < nodeKeyCount_ && nodeInstances_[node])
            return nodeInstances_[node];
        return Find(SourceForNode(node));
    }
    [[nodiscard]] SourceKey SourceForNode(::tour::NodeId node) const noexcept {
        return node < nodeKeyCount_ ? nodeKeys_[node] : SourceKey{};
    }
    // Read-only hierarchical-instancing diagnostic (TOURMALINE_GRID_DIAG=1):
    // builds the per-node structure view (parent + local transform + mesh +
    // material) and reports repeated identical subtrees — the grid cells the
    // scene-prototype path could collapse. Does NOT mutate the DB. Memory-heavy
    // on huge grids (one GridNode per node); opt-in only.
    [[nodiscard]] tour::gpu_scene::hierarchy::GridDetection DiagnoseGrid() const {
        tour::gpu_scene::hierarchy::GridDetection out{};
        if (!world_)
            return out;
        const auto& scene = world_->m_hierarchy;
        const size_t n = scene.hierarchy.size();
        if (n == 0)
            return out;
        std::vector<tour::gpu_scene::hierarchy::GridNode> nodes(n);
        for (size_t i = 0; i < n; ++i) {
            nodes[i].parent = scene.hierarchy[i].parent >= 0
                                  ? static_cast<uint32_t>(scene.hierarchy[i].parent)
                                  : tour::gpu_scene::hierarchy::Invalid;
            if (i < scene.localTransform.size())
                nodes[i].local = glm::dmat4(scene.localTransform[i]);
        }
        for (const World::RenderItem& item : world_->drawItems) {
            if (item.node >= n)
                continue;
            // The mesh LOCATION index and mesh handle are per-cell (each grid
            // cell has its own mesh-table entries even though the geometry
            // uploads are shared), so neither is a stable identity across
            // cells. The (material + local transform) pair uniquely identifies
            // a mesh placement within a cell and IS shared across identical
            // cells — use it as the diagnostic identity proxy. The real mesh
            // identity is preserved in the Build path's PrototypeMesh.refs.
            nodes[item.node].mesh = 1u; // constant marker: renderable (non-Invalid)
            nodes[item.node].material = item.material;
        }
        return tour::gpu_scene::hierarchy::DetectGrid(nodes);
    }

  private:
    // The local node preceding a shared range is the reference anchor. Resolve
    // every local id through the page map, including the anchor itself.
    static bool ValidPrototype(const auto& nodes,
                               const WorldPage::HierarchyInstanceRecord& rec,
                               size_t nodeCount) {
        const auto first = rec.hierarchyStart;
        if (!rec.Fits(nodes.size()) || nodes[first - 1] >= nodeCount)
            return false;
        for (uint32_t k = 0; k < rec.hierarchyCount; ++k)
            if (nodes[first + k] >= nodeCount)
                return false;
        return true;
    }

    void EmitHierarchyInstances(const World& world, RenderDatabase& db) {
        hierarchySources_.clear();
        // Both dense tables are topology snapshots. Rebuild them together so
        // repeated syncs and page retirement cannot leave stale placements.
        db.hierarchyInstances = {};
        db.hierarchyTransforms = {};
        const auto& globals = world.m_hierarchy.globalTransform;
        struct Prototype {
            uint32_t start = 0;
            glm::vec3 lo{std::numeric_limits<float>::max()};
            glm::vec3 hi{std::numeric_limits<float>::lowest()};
        };
        for (size_t i = 0; i < world.pages.size() && i < world.pageMergedNodes.size(); ++i) {
            const auto* page = world.pages[i].get();
            if (!page || page->hierarchyInstances.empty())
                continue;
            const auto& nodes = world.pageMergedNodes[i];
            std::unordered_map<uint64_t, Prototype> prototypes;
            for (const auto& rec : page->hierarchyInstances) {
                const uint32_t first = rec.hierarchyStart;
                const uint64_t key = (uint64_t(first) << 32) | rec.hierarchyCount;
                auto it = prototypes.find(key);
                if (it == prototypes.end()) {
                    if (!ValidPrototype(nodes, rec, globals.size()))
                        continue;
                    it = prototypes.try_emplace(key).first;
                    auto& proto = it->second;
                    proto.start = db.hierarchyTransforms.Size();
                    const auto inverseRoot = glm::inverse(globals[nodes[first - 1]]);
                    for (uint32_t k = 0; k < rec.hierarchyCount; ++k) {
                        const auto node = nodes[first + k];
                        HierarchyTransform t{};
                        t.local = inverseRoot * globals[node];
                        if (const auto id = Find(SourceForNode(node))) {
                            if (const Instance* inst = db.instances.Get(id)) {
                                t.refs = inst->refs;
                                t.refs.w &= ~InstanceFlagHierarchyPrototype;
                                t.localSphere = inst->localSphere;
                            }
                        }
                        (void)db.hierarchyTransforms.Insert(t);
                        hierarchySources_.push_back(node);
                        const auto center =
                            glm::vec3(t.local * glm::vec4(glm::vec3(t.localSphere), 1.0f));
                        // Frobenius norm also bounds a sheared basis.
                        const auto x = glm::vec3(t.local[0]), y = glm::vec3(t.local[1]);
                        const auto z = glm::vec3(t.local[2]);
                        const float radius =
                            t.localSphere.w *
                            std::sqrt(glm::dot(x, x) + glm::dot(y, y) + glm::dot(z, z));
                        if (!std::isfinite(radius) || radius < 0.f || !std::isfinite(center.x) ||
                            !std::isfinite(center.y) || !std::isfinite(center.z)) {
                            proto.hi = glm::vec3(std::numeric_limits<float>::infinity());
                            continue;
                        }
                        proto.lo = glm::min(proto.lo, center - glm::vec3(radius));
                        proto.hi = glm::max(proto.hi, center + glm::vec3(radius));
                    }
                }
                const auto& proto = it->second;
                HierarchyInstance row{};
                row.hierarchyStart = nodes[first];
                row.hierarchyCount = rec.hierarchyCount;
                row.transformStart = proto.start;
                row.translate = glm::vec4(rec.translate, 0.0f);
                row.rotate = glm::vec4(rec.rotate, 0.0f);
                row.scale = glm::vec4(rec.scale, 0.0f);
                row.boundsMin = glm::vec4(proto.lo, 0.0f);
                row.boundsMax = glm::vec4(proto.hi, 0.0f);
                (void)db.hierarchyInstances.Insert(row);
            }
        }
    }

    [[nodiscard]] bool PublishGeometry(World& world,
                                       RenderDatabase& db,
                                       const GeometryLookup& geometryLookup,
                                       uint32_t& visited) {
        visited = 0;
        // Diagnostic (TOURMALINE_PHYSICAL_DIAG=1): name the first mesh whose
        // geometry publication fails, so a "held" population can be traced to
        // its exact residency gap (stale index vs malformed chain vs publish).
        static const bool s_diag = [] {
            const char* e = std::getenv("TOURMALINE_PHYSICAL_DIAG");
            return e && std::atoi(e) != 0;
        }();
        // The source-to-mesh mapping is refreshed by topology reconciliation.
        // Geometry revisions must not force another O(instances) scan.
        for (size_t meshIdx = 0; meshIdx < meshSourceCount_; ++meshIdx) {
            const auto& [source, worldIndex] = meshSources_[meshIdx];
            // A live source with a missing/malformed LOD chain is not a
            // successful geometry refresh. Silently skipping it would keep
            // its previous resident mask and draw descriptors in the DB.
            if (worldIndex >= world.lodChains.size()) {
                if (s_diag)
                    std::fprintf(stderr,
                                 "[GeoDiag] meshIdx=%zu worldIndex=%u >= lodChains=%zu "
                                 "(stale index)\n",
                                 meshIdx,
                                 worldIndex,
                                 world.lodChains.size());
                return false;
            }
            const auto& chain = world.lodChains[worldIndex].levels;
            if (chain.empty() || chain.size() > 16) {
                if (s_diag)
                    std::fprintf(stderr,
                                 "[GeoDiag] meshIdx=%zu worldIndex=%u chain=%zu (malformed)\n",
                                 meshIdx,
                                 worldIndex,
                                 chain.size());
                return false;
            }
            // LOD chains are capped at 16; keep this scratch on the stack.
            std::array<LevelSource, 16> levels{};
            bool complete = true;
            // Animated vertex positions can leave the static cooked
            // mesh bounds: until skinning publishes dynamic bounds,
            // never reject the whole leaf using the bind-pose sphere.
            if (const StaticMesh* base = world.GetMesh(worldIndex))
                complete = !base->skinned;
            for (uint32_t i = 0; i < chain.size(); ++i) {
                const auto& l = chain[i];
                complete &= l.boundsKnown;
                const std::span<const uint32_t> surfaceIds =
                    geometryLookup ? geometryLookup(worldIndex, i) : std::span<const uint32_t>{};
                LevelSource level{};
                level.simplifyError = l.error;
                level.resident = l.resident;
                level.boundsKnown = l.boundsKnown;
                level.shadowOnly = l.shadowOnly;
                if (!surfaceIds.empty()) {
                    level.surfaceCount =
                        uint32_t(std::min<size_t>(surfaceIds.size(), kMaxSubmeshesPerLod));
                    for (uint32_t s = 0; s < level.surfaceCount; ++s)
                        level.geometry[s] = surfaceIds[s];
                }
                // else: keep the default surfaceCount=1 with geometry[0]=
                // InvalidIndex — a non-filterable single-surface fallback
                // (headless tests without a lookup, or an evicted LOD whose
                // authored surface count is no longer resident).
                levels[i] = level;
            }
            if (!registry_.PublishMesh(source,
                                       std::span<const LevelSource>(levels.data(), chain.size()),
                                       complete,
                                       db))
                return false;
            ++visited;
        }
        return true;
    }
    [[nodiscard]] bool SyncLeaves(RenderDatabase& db, bool meshChanged) {
        SceneRegistry::Deltas changes = registry_.TakeDeltas();
        for (auto id : changes.retired)
            leafRegistry_.Remove(id);
        for (auto id : changes.changed)
            leafRegistry_.Upsert(id, db);
        if (meshChanged)
            leafRegistry_.RefreshSafety();
        return leafRegistry_.Flush(db);
    }

    LeafRegistry leafRegistry_;
    PublishedLeafIndex leafIndex_;
    HierarchySpatialIndex hierarchyIndex_;
    std::vector<uint32_t> hierarchySources_;
    struct BlockNode {
        uint32_t chunk = 0, order = InvalidIndex;
    };
    std::vector<BlockNode> blockNodes_;
    const World* world_ = nullptr;
    struct UserDataBinding {
        uint64_t handle;
        uint32_t node;
        uint32_t material;
    };
    std::vector<UserDataBinding> userDataBindings_;
    uint64_t userDataRevision_ = 0;

    // Material defaults use the world's already sorted PSO ranges. Individual
    // overrides only visit their bound nodes. The database handles per-flight
    // dirty rows. Neither change moves an instance or invalidates its leaf.
    void RefreshUserData(const World& world, RenderDatabase& db, SyncStats& stats) {
        const auto refresh = [&](const World::RenderItem& item) {
            if (item.node >= nodeKeyCount_)
                return;
            const auto id = nodeInstances_[item.node];
            const auto* old = db.instances.Get(id);
            if (!old || old->refs.z != item.material)
                return;
            const uint32_t value = world.ResolvedItemUserData(item);
            if (value != old->userData) {
                Instance next = *old;
                next.userData = value;
                if (db.instances.Update(id, next))
                    ++stats.userDataUpdated;
            }
        };
        const auto count = world.userDataRevision - userDataRevision_;
        const auto& bins = world.psoBinOffset_;
        if (count > World::kUserDataHistory || bins.back() != world.drawItems.size()) {
            // A sleeping view or a burst can overrun the history. Resolve
            // the final values once without rebuilding geometry or bounds.
            for (const auto& item : world.drawItems)
                refresh(item);
        } else {
            std::array<uint64_t, World::kUserDataHistory> keys;
            for (size_t i = 0; i < count; ++i)
                keys[i] = world.userDataChanges[(userDataRevision_ + i) % keys.size()];
            std::sort(keys.begin(), keys.begin() + count);
            for (size_t i = 0; i < count; ++i) {
                const auto key = keys[i];
                if (i && key == keys[i - 1])
                    continue;
                if (key > UINT32_MAX) {
                    auto it = std::lower_bound(
                        userDataBindings_.begin(),
                        userDataBindings_.end(),
                        key,
                        [](const auto& row, uint64_t value) { return row.handle < value; });
                    for (; it != userDataBindings_.end() && it->handle == key; ++it)
                        refresh(
                            {.node = it->node, .material = it->material, .materialInstance = key});
                    continue;
                }
                for (size_t bin = 1; bin < bins.size(); ++bin) {
                    const auto end = world.drawItems.begin() + bins[bin];
                    auto it = std::lower_bound(
                        world.drawItems.begin() + bins[bin - 1],
                        end,
                        key,
                        [](const auto& item, uint64_t value) { return item.material < value; });
                    for (; it != end && it->material == key; ++it)
                        refresh(*it);
                }
            }
        }
        userDataRevision_ = world.userDataRevision;
    }

    uint64_t revision_ = ~uint64_t(0);
    uint64_t geometryRevision_ = ~uint64_t(0);
    struct MeshSourceEntry {
        SourceKey source{};
        uint32_t worldIndex = InvalidIndex;
    };
    SourceKey* nodeKeys_ = nullptr; // AppArena-owned, retained across topology refreshes
    SceneRegistry::InstanceId* nodeInstances_ = nullptr; // same lifetime and indexing as nodeKeys_
    size_t nodeKeyCount_ = 0, nodeKeyCapacity_ = 0;
    MeshSourceEntry* meshSources_ = nullptr; // AppArena-owned, persistent
    size_t meshSourceCount_ = 0, meshSourceCapacity_ = 0;
    bool hasVegetation_ = false;
    SceneRegistry registry_;
};

} // namespace tour::gpu_scene

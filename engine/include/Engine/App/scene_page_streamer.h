// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Camera-driven page streaming over a partitioned-family world: loads the
// scene pages whose world AABB is within `radius` of the camera and unloads
// pages beyond it. The world manifest (the fixed-size scene-list table with
// per-scene AABBs) drives the distance check; the entry scene is PINNED
// (never unloaded). The host loader creates this after loading the entry
// scene and the renderer ticks it once per frame with the current camera
// position.
//
// ASYNC MODEL (fixed-size resource bins): page deserialization runs OFF the
// render thread on a fixed number of dedicated bin threads. Each bin leases a
// unique pool shard (see Engine/Memory/pool.h); every page is hash-routed to
// a bin by its scene index, so a page's uploads (textures + mesh geometry)
// always land in ONE known shard and the bin flushes them locally
// (FlushUploadsLocal). The render thread's Tick() only unloads, enqueues
// (with a semantic priority + a fixed-size backpressure bound) and folds
// completed pages (RegisterPage + MergePage) — it never does a cross-shard
// flush while a bin is recording.

#include <Engine/App/world.h>
#include <Engine/Asset/pak.h>
#include <Engine/Memory/pool.h>                 // shard-lease API + kNumPoolShards
#include <Engine/RHI/resource_manager.h>        // ResourceManager::FlushUploads (complete type)
#include <Engine/Renderer/static_vertex_heap.h> // the global vertex arena (heap-capacity admission)
#include <Engine/WorldPartition/WorldPartition.h> // IWorldStreamProvider (scene provider seam)

#include <glm/glm.hpp>

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace tour {

// Semantic streaming priority: schedules page deserialization order within
// the fixed-size async bins. LOWER numeric value = HIGHER priority (a bin
// services the lowest-priority-value pending request first). Distinct from
// raw scheduling policy — it carries the page's INTENT so the bins can
// preempt a cheap BACKGROUND prefetch for a camera-facing HIGH page without
// any knowledge of camera math. Stable across runs (an explicit enum, not a
// float score) so two pages never tie on an epsilon.
enum class StreamingPriority : uint8_t {
    Critical = 0,   // pinned entry scene + immediate visibility; never deferred
    High = 1,       // camera-facing pages inside the detail radius
    Normal = 2,     // inside the radius, not camera-facing
    Low = 3,        // radius edge / eviction candidates
    Background = 4, // prefetch / speculatively wanted, lowest
};

class ScenePageStreamer : public engine::worldpartition::IWorldStreamProvider {
  public:
    // `backend` is the pak archive's whole-image backend: the streamer owns a
    // SHARED reference so the PakReader (and the "#world" manifest view's
    // borrowed payload span) stay alive for the session. A bare reader
    // reference would dangle once the host loader returns.
    ScenePageStreamer(World& world,
                      std::shared_ptr<const smvk::PakBackend> backend,
                      smvk::ResourceManager& ctx,
                      smvk::TextureStreamer* sceneStreamer,
                      std::shared_ptr<const asset::PakImage> imagePin,
                      const smvk::ExternalTextureResolver* externalTexture,
                      asset::WorldManifestView manifest,
                      uint32_t entryScene,
                      glm::vec3 cameraPos = {},
                      glm::vec3 viewDir = {})
        : world_(world), backend_(std::move(backend)), ctx_(ctx), sceneStreamer_(sceneStreamer),
          imagePin_(std::move(imagePin)), externalTexture_(externalTexture), manifest_(manifest),
          entryScene_(entryScene), viewDir_(viewDir), loaded_(manifest.sceneCount, nullptr),
          dispatched_(manifest.sceneCount, false) {
        // Fixed bin count, clamped to the leaseable shards (shard 0 is the
        // main thread's; bins lease [1, kNumPoolShards)).
        uint32_t n = smvk::mem::config::kStreamBinCount;
        if (n == 0)
            n = 1;
        if (n >= smvk::kNumPoolShards)
            n = smvk::kNumPoolShards - 1;
        // Lease every shard BEFORE spawning (a scarcity shrinks the bin count
        // cleanly — no thread ever sees a half-initialized bin). The Bin is
        // heap-owned (unique_ptr): its mutex/thread/condition_variable are
        // non-movable, so the vector stores stable pointers, never moves them.
        std::vector<uint32_t> leases;
        leases.reserve(n);
        for (uint32_t b = 0; b < n; ++b) {
            const uint32_t shard = smvk::AcquirePoolShardLease();
            if (shard == smvk::kNoShardLease)
                break;
            leases.push_back(shard);
        }
        bins_.reserve(leases.size());
        for (uint32_t shard : leases) {
            auto bin = std::make_unique<Bin>();
            bin->shard = shard;
            Bin* binPtr = bin.get();
            bins_.push_back(std::move(bin));
            binPtr->thread = std::thread([this, binPtr] { BinThreadMain(binPtr); });
        }
        if (bins_.empty())
            std::cerr << "[PageStreamer] no pool shard available; every shard is leased by live"
                         " pools — streaming falls back to synchronous loads\n";
    }

    ~ScenePageStreamer() {
        for (auto& bin : bins_) {
            {
                std::lock_guard<std::mutex> lock(bin->mutex);
                bin->stop = true;
            }
            bin->cvRequest.notify_all();
        }
        for (auto& bin : bins_)
            if (bin->thread.joinable())
                bin->thread.join();
    }

    // Loads pages near the camera + unloads far pages. Returns true when the
    // page set changed (the merged scene was rebuilt + uploads flushed).
    bool Tick(glm::vec3 cameraPos, glm::vec3 viewDir = {}) {
        if (viewDir != glm::vec3(0.0f))
            viewDir_ = viewDir;
        bool changed = false;

        // A debug-triggered restream: abort every in-flight/queued deserialize
        // and unload every non-entry page, then let the load pass below
        // re-enqueue the pages around the current camera position.
        if (resetRequested_) {
            resetRequested_ = false;
            changed |= ResetStreaming();
        }

        // Unload far pages FIRST (incremental retire; never the pinned
        // entry). Doing this before the load pass keeps the dense page slots
        // stable for the newly-appended pages below.
        for (uint32_t i = 0; i < manifest_.sceneCount; ++i) {
            if (!loaded_[i] || i == entryScene_ || WithinEvictRadius(i, cameraPos))
                continue;
            try {
                world_.UnmergePage(*loaded_[i]);
            } catch (const std::exception& e) {
                std::cerr << "[PageStreamer] unload page " << i << " failed: " << e.what() << "\n";
            }
            loaded_[i] = nullptr;
            changed = true;
        }

        // Fold pages the bins finished deserializing (render thread only:
        // RegisterPage + MergePage mutate world_.pages / the merged scene).
        changed |= FoldCompleted(cameraPos);

        // Enqueue near pages (hash-routed, priority-ordered, bounded). Bounded
        // per tick AND by the resident-mesh budget: loading stops once the
        // next page would exceed the budget (a dense multi-district area can
        // stream in more meshes than the GPU-scene admission ceiling). The
        // skipped page stays unloaded and streams in when a far page evicts.
        uint32_t enqueuedThisTick = 0;
        for (uint32_t i = 0; i < manifest_.sceneCount; ++i) {
            // Heap-capacity admission: stop admitting once the static vertex
            // arena is nearly full. The eviction pass above freed any far
            // pages this tick; if the arena is still near capacity, retry
            // loading on a later tick (after the camera moves and more far
            // pages evict) rather than exhausting the arena and failing a
            // whole page deserialize.
            if (HeapNearlyFull()) {
                if (!heapGateLogged_) {
                    std::cerr << "[PageStreamer] static vertex heap near capacity (used "
                              << smvk::staticVertexFmtHeap.m_staticVertexBlock.Used()
                              << " + in-flight ~" << InFlightVertexEstimate() << " / budget "
                              << GeometryBudget()
                              << " verts); holding page admission until far pages evict\n";
                    heapGateLogged_ = true;
                }
                break;
            }
            if (loaded_[i] || dispatched_[i] || i == entryScene_ || !WithinRadius(i, cameraPos))
                continue;
            if (maxLoadedMeshes_ != 0 &&
                world_.meshLocations.size() + manifest_.Meshes(i) > maxLoadedMeshes_)
                continue; // budget exhausted this tick; retry after an eviction
            if (bins_.empty()) {
                // Degenerate: no shard could be leased — deserialize inline on
                // the render thread (the pre-async behavior).
                if (!LoadOneSync(i, changed))
                    continue;
            } else if (!Enqueue(i, PriorityFor(i, cameraPos))) {
                continue; // bin full (backpressure): retry next tick
            }
            ++enqueuedThisTick;
            if (enqueuedThisTick >= kMaxLoadsPerTick)
                break;
        }

        if (changed) {
            // One O(total) derived-cache rebuild per settled batch (not per
            // page): iterator flags, draw list, LOD chains, static BVH.
            world_.RebuildDerivedCaches(/*incremental=*/true);
        }
        return changed;
    }

    float RadiusMeters() const {
        return radiusMeters_;
    }
    void SetRadiusMeters(float r) {
        radiusMeters_ = r;
    }
    void SetMaxLoadedMeshes(uint32_t n) {
        maxLoadedMeshes_ = n;
    }
    // Resident-geometry budget in VERTICES (0 = auto, 85% of the arena). The
    // host derives this from its configurable geometry memory limit; a value
    // below the arena capacity reserves headroom for the async carve burst.
    void SetMaxLoadedVertices(uint64_t verts) {
        maxLoadedVertices_ = verts;
    }
    // Fed each frame by the renderer (the view matrix is built in the
    // frame-uniform pass, one frame after the provider's CommitFrame runs);
    // the facing bias tolerates the one-frame lag.
    void SetViewDirection(glm::vec3 viewDir) {
        viewDir_ = viewDir;
    }
    size_t LoadedCount() const {
        size_t n = 0;
        for (const WorldPage* p : loaded_)
            if (p)
                ++n;
        return n;
    }

    // ---- debug inspection (the WorldMap "Scene tiles" layer + reset) ----
    // Per-district tile state: the world manifest's scene AABBs + the
    // streamer's live residency (loaded) and in-flight (dispatched) flags.
    uint32_t SceneCount() const {
        return manifest_.sceneCount;
    }
    void SceneAabb(uint32_t i, glm::vec3& mn, glm::vec3& mx) const {
        manifest_.Aabb(i, mn, mx);
    }
    bool SceneLoaded(uint32_t i) const {
        return i < loaded_.size() && loaded_[i] != nullptr;
    }
    bool SceneDispatched(uint32_t i) const {
        return i < dispatched_.size() && dispatched_[i];
    }
    uint32_t EntryScene() const {
        return entryScene_;
    }
    // Queues a full restream for the NEXT Tick (the frame's streaming update
    // section — safe, not mid-frame): aborts every in-flight/queued district
    // deserialize, unloads every non-entry page, and lets the same tick's
    // load pass re-enqueue the pages around the current camera position. The
    // entry scene stays pinned.
    void RequestReset() {
        resetRequested_ = true;
        std::fprintf(stderr, "[PageStreamer] reset requested (loaded=%zu)\n", LoadedCount());
    }

    // ---- IWorldStreamProvider (Scene layer) ----
    // The streamer is a first-class WorldPartition scene provider: the frame's
    // Scene-layer StreamingInterest (camera position + radius) drives district
    // residency through the shared interest/commit sequence instead of the
    // ad-hoc World::StreamPages tick. The district `.geometry` pages are the
    // canonical per-district tiles.
    const char* ProviderName() const override {
        return "SceneGeometry";
    }
    void OnStreamingInterests(const engine::worldpartition::StreamingInterest* interests,
                              size_t count) override {
        // Default (no Scene interest) leaves the streamer idle for the frame:
        // no new loads/unloads. The renderer emits a Scene interest whenever a
        // page streamer is present, so this only stalls when the interest is
        // intentionally suppressed.
        hasInterest_ = false;
        if (!interests)
            return;
        for (size_t i = 0; i < count; ++i) {
            const auto& in = interests[i];
            if (!(in.layerMask & engine::worldpartition::StreamLayerBit(
                                     engine::worldpartition::StreamLayer::Scene)))
                continue;
            pendingCameraPos_ = glm::vec3(in.position);
            pendingRadius_ = float(in.radiusMeters);
            hasInterest_ = true;
            break; // interests are priority-sorted; the first Scene interest wins
        }
    }
    void CommitFrame(uint64_t) override {
        if (!hasInterest_)
            return;
        // The forward-facing bias (viewDir_) is fed separately; commit runs
        // before the frame-uniform build, so the camera position is current.
        if (pendingRadius_ > 0.0f)
            radiusMeters_ = pendingRadius_;
        Tick(pendingCameraPos_);
    }

    static constexpr uint32_t kMaxLoadsPerTick = 4;
    // Evict only after a page moves 25% beyond the admission radius, so a
    // page parked exactly at the boundary is not repeatedly unloaded/
    // reloaded as the camera jitters across it.
    static constexpr float kEvictRadiusMultiplier = 1.25f;

  private:
    struct PageRequest {
        uint32_t sceneIndex = 0;
        StreamingPriority priority = StreamingPriority::Background;
        uint64_t generation = 0; // the streamer generation it was enqueued under
    };
    struct PageResult {
        uint32_t sceneIndex = 0;
        uint64_t generation = 0;         // enqueue generation; stale results are discarded
        std::unique_ptr<WorldPage> page; // null = deserialize failed
    };
    struct Bin {
        uint32_t shard = smvk::kNoShardLease;
        std::thread thread;
        std::mutex mutex;                  // guards pending + done + stop
        std::condition_variable cvRequest; // signaled on enqueue / stop
        std::vector<PageRequest> pending;  // priority-ordered pop
        std::vector<PageResult> done;      // drained by the render thread
        bool stop = false;
    };

    // Stable page->bin affinity: a fixed multiplicative hash over the scene
    // index (never a pointer), so a page's uploads always land in ONE known
    // shard and its bin flushes deterministically.
    static uint32_t HashBin(uint32_t sceneIndex, uint32_t binCount) noexcept {
        return (sceneIndex * 0x9E3779B1u) % binCount;
    }

    // Aborts all in-flight/queued district deserialization and unloads every
    // non-entry page, returning true when anything was unloaded. Runs on the
    // render thread inside Tick (the frame's streaming update section).
    // Generation-tagged: the running bin thread's CURRENT deserialize is left
    // to finish (it owns a shard lease + staging); its result carries the old
    // generation and is discarded by FoldCompleted without re-touching
    // dispatched_ (already cleared here, or re-dispatched by a newer enqueue).
    bool ResetStreaming() {
        ++generation_;
        for (auto& binPtr : bins_) {
            std::lock_guard<std::mutex> lock(binPtr->mutex);
            binPtr->pending.clear();
            binPtr->done.clear();
        }
        bool changed = false;
        for (uint32_t i = 0; i < manifest_.sceneCount; ++i) {
            dispatched_[i] = false;
            if (i == entryScene_ || !loaded_[i])
                continue;
            try {
                world_.UnmergePage(*loaded_[i]);
            } catch (const std::exception& e) {
                std::cerr << "[PageStreamer] reset unload page " << i << " failed: " << e.what()
                          << "\n";
            }
            loaded_[i] = nullptr;
            changed = true;
        }
        heapGateLogged_ = false;
        std::cerr << "[PageStreamer] reset: aborted in-flight, unloaded non-entry pages,"
                  << " restreaming around camera\n";
        return changed;
    }

    bool Enqueue(uint32_t sceneIndex, StreamingPriority priority) {
        Bin& bin = *bins_[HashBin(sceneIndex, uint32_t(bins_.size()))];
        std::unique_lock<std::mutex> lock(bin.mutex);
        if (bin.pending.size() >= smvk::mem::config::kStreamMaxPendingPerBin)
            return false; // fixed-size backpressure: retry next tick
        bin.pending.push_back(PageRequest{sceneIndex, priority, generation_});
        dispatched_[sceneIndex] = true;
        lock.unlock();
        bin.cvRequest.notify_one();
        return true;
    }

    // Synchronous fallback (no shard could be leased): deserialize + register
    // + merge on the render thread, exactly the pre-async behavior.
    bool LoadOneSync(uint32_t sceneIndex, bool& changed) {
        try {
            WorldPage& page = world_.LoadPageFromPak(
                ctx_, backend_->Reader(), sceneIndex, sceneStreamer_, imagePin_, externalTexture_);
            loaded_[sceneIndex] = &page;
            world_.MergePage(page, uint32_t(world_.pages.size()) - 1, false);
            changed = true;
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[PageStreamer] load page " << sceneIndex << " failed: " << e.what()
                      << "\n";
            return false;
        }
    }

    // Drains every bin's completed pages and folds them on the render thread.
    // Returns true when any page was registered + merged.
    bool FoldCompleted(glm::vec3 cameraPos) {
        bool folded = false;
        for (auto& binPtr : bins_) {
            Bin& bin = *binPtr;
            std::vector<PageResult> results;
            {
                std::lock_guard<std::mutex> lock(bin.mutex);
                results.swap(bin.done);
            }
            for (PageResult& r : results) {
                // Stale result: a ResetStreaming aborted this page mid-flight and
                // bumped the generation. Its dispatched_ flag was already cleared
                // (or re-dispatched by a NEWER enqueue of the same scene), so we
                // must not touch it — only discard the (now-superseded) payload.
                if (r.generation != generation_)
                    continue;
                dispatched_[r.sceneIndex] = false;
                if (!r.page)
                    continue; // deserialize failed (logged in DeserializeCluster)
                // Re-check at fold time: a page wanted at enqueue may be behind
                // the camera (or over budget) by the time it finished.
                if (loaded_[r.sceneIndex] || !WithinRadius(r.sceneIndex, cameraPos))
                    continue; // discard (r.page destroys here)
                if (maxLoadedMeshes_ != 0 &&
                    world_.meshLocations.size() + manifest_.Meshes(r.sceneIndex) > maxLoadedMeshes_)
                    continue; // budget exhausted: discard, retry on eviction
                try {
                    WorldPage* pagePtr = r.page.get();
                    world_.RegisterPage(std::move(r.page));
                    world_.MergePage(*pagePtr, uint32_t(world_.pages.size()) - 1, false);
                    loaded_[r.sceneIndex] = pagePtr;
                    folded = true;
                } catch (const std::exception& e) {
                    std::cerr << "[PageStreamer] fold page " << r.sceneIndex
                              << " failed: " << e.what() << "\n";
                }
            }
        }
        return folded;
    }

    void BinThreadMain(Bin* bin) {
        smvk::SetCurrentPoolShard(bin->shard);
        for (;;) {
            PageRequest req;
            {
                std::unique_lock<std::mutex> lock(bin->mutex);
                bin->cvRequest.wait(lock, [&] { return bin->stop || !bin->pending.empty(); });
                if (bin->stop) {
                    lock.unlock();
                    smvk::ReleasePoolShardLease(bin->shard);
                    return;
                }
                // Pop the highest-priority request (lowest enum value).
                const auto best = std::min_element(bin->pending.begin(),
                                                   bin->pending.end(),
                                                   [](const PageRequest& a, const PageRequest& b) {
                                                       if (a.priority != b.priority)
                                                           return a.priority < b.priority;
                                                       return a.sceneIndex < b.sceneIndex;
                                                   });
                req = *best;
                bin->pending.erase(best);
            }

            // Deserialize on THIS thread. Serial KTX (textureMaxThreads=1) so
            // every upload (textures + mesh geometry) lands in THIS shard, and
            // localUploadDrain so a failure drains only this shard.
            std::string err;
            std::unique_ptr<WorldPage> page = smvk::DeserializeCluster(ctx_,
                                                                       backend_->Reader(),
                                                                       &err,
                                                                       req.sceneIndex,
                                                                       sceneStreamer_,
                                                                       imagePin_,
                                                                       externalTexture_,
                                                                       /*sceneNodeBudget=*/0,
                                                                       /*textureMaxThreads=*/1,
                                                                       /*localUploadDrain=*/true);
            if (!page) {
                std::cerr << "[PageStreamer] deserialize page " << req.sceneIndex
                          << " failed: " << err << "\n";
            } else {
                ctx_.FlushUploadsLocal();
            }

            {
                std::lock_guard<std::mutex> lock(bin->mutex);
                bin->done.push_back(PageResult{req.sceneIndex, req.generation, std::move(page)});
            }
        }
    }

    // Squared distance from the camera to the scene's AABB (0 when inside),
    // plus a directional bias: when a view direction is known, a page whose
    // AABB center sits more than a radius BEHIND the camera is not loaded
    // (the camera is looking away from it).
    bool WithinRadius(uint32_t sceneIndex, glm::vec3 cameraPos) const {
        if (sceneIndex >= manifest_.sceneCount)
            return false;
        glm::vec3 mn, mx;
        manifest_.Aabb(sceneIndex, mn, mx);
        const glm::vec3 closest = glm::max(mn, glm::min(cameraPos, mx));
        const float d2 = glm::dot(cameraPos - closest, cameraPos - closest);
        if (d2 > radiusMeters_ * radiusMeters_)
            return false;
        const float viewLen2 = glm::dot(viewDir_, viewDir_);
        if (viewLen2 > 0.0f) {
            const glm::vec3 center = (mn + mx) * 0.5f;
            if (glm::dot(center - cameraPos, viewDir_) < -radiusMeters_)
                return false;
        }
        return true;
    }

    // Eviction hysteresis: a page is evicted only once it leaves a radius
    // kEvictRadiusMultiplier (25%) wider than admission, so a page parked at
    // the radius boundary is not repeatedly unloaded/reloaded as the camera
    // jitters across it. Purely distance-based — no directional bias — so a
    // page that slips behind the camera stays resident until it is actually
    // far away rather than thrashing on every look-around.
    bool WithinEvictRadius(uint32_t sceneIndex, glm::vec3 cameraPos) const {
        if (sceneIndex >= manifest_.sceneCount)
            return false;
        glm::vec3 mn, mx;
        manifest_.Aabb(sceneIndex, mn, mx);
        const glm::vec3 closest = glm::max(mn, glm::min(cameraPos, mx));
        const float d2 = glm::dot(cameraPos - closest, cameraPos - closest);
        const float r = radiusMeters_ * kEvictRadiusMultiplier;
        return d2 <= r * r;
    }

    // Camera-facing pages load first (High); non-facing in-radius pages are
    // Normal. (Low/Background are reserved for future prefetch tiers.)
    StreamingPriority PriorityFor(uint32_t sceneIndex, glm::vec3 cameraPos) const {
        glm::vec3 mn, mx;
        manifest_.Aabb(sceneIndex, mn, mx);
        const glm::vec3 center = (mn + mx) * 0.5f;
        const float viewLen2 = glm::dot(viewDir_, viewDir_);
        if (viewLen2 > 0.0f && glm::dot(center - cameraPos, viewDir_) > 0.0f)
            return StreamingPriority::High;
        return StreamingPriority::Normal;
    }

    // Heap-capacity admission: the static VERTEX heap (not the mesh count) is
    // the binding budget for dense partitioned worlds. The island's ~162k valid
    // meshes fit under kMaxMeshes but their ~210M vertices overflow the arena,
    // so admission must ALSO gate on the arena's live usage.
    //
    // The resident-geometry budget is CONFIGURABLE (SetMaxLoadedVertices, fed
    // from the host's geometry memory limit); it defaults to 85% of the arena
    // so there is always carve-burst headroom. The gate also reserves the
    // estimated cost of the pages still queued/being deserialized: their carves
    // race ahead of the render-thread gate, so gating on Used() alone would
    // let the async burst overflow the arena before the next tick reacts.
    uint64_t GeometryBudget() const {
        const uint64_t cap = smvk::staticVertexFmtHeap.m_staticVertexBlock.Capacity();
        if (maxLoadedVertices_ != 0)
            return std::min(maxLoadedVertices_, cap);
        return (cap * 85u) / 100u;
    }

    // The static index monoblock budget (BYTES), 85% of the arena like the
    // vertex budget — the admission gate bounds BOTH heaps.
    uint64_t IndexBudget() const {
        const uint64_t cap = smvk::staticVertexFmtHeap.m_staticIndexBlock.Capacity();
        return (cap * 85u) / 100u;
    }

    // EXACT in-flight vertex estimate: the manifest carries each scene's
    // aggregate vertex count, so the async carve burst is summed directly
    // (the old per-mesh-average extrapolation under-counted the terrain pages
    // and oversubscribed the static heaps).
    uint64_t InFlightVertexEstimate() const {
        uint64_t verts = 0;
        for (uint32_t i = 0; i < manifest_.sceneCount; ++i)
            if (dispatched_[i])
                verts += manifest_.VertexCount(i);
        return verts;
    }

    // EXACT in-flight index estimate (BYTES), same source.
    uint64_t InFlightIndexEstimate() const {
        uint64_t bytes = 0;
        for (uint32_t i = 0; i < manifest_.sceneCount; ++i)
            if (dispatched_[i])
                bytes += manifest_.IndexBytes(i);
        return bytes;
    }

    bool HeapNearlyFull() const {
        const uint64_t vCap = smvk::staticVertexFmtHeap.m_staticVertexBlock.Capacity();
        const uint64_t vUsed = smvk::staticVertexFmtHeap.m_staticVertexBlock.Used();
        const bool vertexFull = vCap != 0 && vUsed + InFlightVertexEstimate() >= GeometryBudget();
        const uint64_t iCap = smvk::staticVertexFmtHeap.m_staticIndexBlock.Capacity();
        const uint64_t iUsed = smvk::staticVertexFmtHeap.m_staticIndexBlock.Used();
        const bool indexFull = iCap != 0 && iUsed + InFlightIndexEstimate() >= IndexBudget();
        return vertexFull || indexFull;
    }

    World& world_;
    std::shared_ptr<const smvk::PakBackend> backend_;
    smvk::ResourceManager& ctx_;
    smvk::TextureStreamer* sceneStreamer_;
    std::shared_ptr<const asset::PakImage> imagePin_;
    const smvk::ExternalTextureResolver* externalTexture_;
    asset::WorldManifestView manifest_; // fixed-size, offset-indexed (no copy)
    std::vector<WorldPage*> loaded_;    // sceneIndex -> registered page (flat index)
    std::vector<bool> dispatched_;      // sceneIndex -> queued/in-flight on a bin
    uint32_t entryScene_ = 0;
    glm::vec3 viewDir_{0.0f}; // forward (zero = unbiased spherical radius)
    float radiusMeters_ = 256.0f;
    // Scene-layer interest snapshot (see OnStreamingInterests/CommitFrame).
    glm::vec3 pendingCameraPos_{0.0f};
    float pendingRadius_ = 0.0f;
    bool hasInterest_ = false;
    // Monotonic enqueue generation. ResetStreaming bumps it; stale async
    // results (older generation) are discarded by FoldCompleted so an
    // aborted page can never fold after its unload/restream.
    uint64_t generation_ = 0;
    // Debug restream latch: set by RequestReset (the WorldMap button),
    // consumed at the top of the next Tick (the streaming update section).
    bool resetRequested_ = false;
    // Resident-mesh budget (0 = unbounded): the load pass stops admitting
    // pages once the merged world's mesh count would exceed this. The host
    // sets it to the GPU-scene admission ceiling (kMaxMeshes) so streaming
    // never oversubscribes the GPU-driven path.
    uint32_t maxLoadedMeshes_ = 0;
    // Resident-geometry budget in VERTICES (0 = auto, 85% of the arena).
    uint64_t maxLoadedVertices_ = 0;
    // One-shot diagnostic for the heap-capacity gate (see Tick's admission).
    bool heapGateLogged_ = false;
    std::vector<std::unique_ptr<Bin>> bins_; // heap-owned (Bin is non-movable)
};

} // namespace tour

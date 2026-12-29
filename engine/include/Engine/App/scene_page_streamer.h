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
// Workers only touch immutable archive data and their own CPU packet.
// The main thread ranks candidates, reserves shared budgets, records
// transfers, registers images and publishes fully staged pages.

#include <Core/Memory/alloc_config.h>
#include <Engine/App/district_index.h>
#include <Engine/App/district_load.h>
#include <Engine/App/world.h>
#include <Engine/Asset/pak.h>
#include <Engine/RHI/resource_manager.h>        // ResourceManager::FlushUploads (complete type)
#include <Engine/Renderer/static_vertex_heap.h> // the global vertex arena (heap-capacity admission)
#include <Engine/Renderer/texture_streamer.h>
#include <Engine/WorldPartition/WorldPartition.h> // IWorldStreamProvider (scene provider seam)

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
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

class ScenePageStreamer : public tour::worldpartition::IWorldStreamProvider {
  public:
    // `backend` is the pak archive's whole-image backend: the streamer owns a
    // SHARED reference so the PakReader (and the "#world" manifest view's
    // borrowed payload span) stay alive for the session. A bare reader
    // reference would dangle once the host loader returns.
    ScenePageStreamer(World& world,
                      std::shared_ptr<const tour::PakBackend> backend,
                      smvk::ResourceManager& ctx,
                      tour::TextureStreamer* sceneStreamer,
                      DistrictTextureReader readTexture,
                      tour::WorldManifestView manifest,
                      uint32_t entryScene,
                      glm::vec3 cameraPos = {},
                      glm::vec3 viewDir = {})
        : world_(world), backend_(std::move(backend)), ctx_(ctx), sceneStreamer_(sceneStreamer),
          readTexture_(std::move(readTexture)), manifest_(manifest), index_(manifest, entryScene),
          loaded_(manifest.sceneCount, nullptr), dispatched_(manifest.sceneCount, false),
          entryScene_(entryScene), viewDir_(viewDir) {
        standby_.reserve(standbyLimit_);
        const uint32_t n = std::max(1u, config::kStreamBinCount);
        bins_.reserve(n);
        ready_.reserve(n * kSlots);
        streamTextures_ = sceneStreamer_ != nullptr;
        fullCutouts_ = streamTextures_ && sceneStreamer_->GetConfig().preferFullCutouts;
        for (uint32_t i = 0; i < n; ++i) {
            auto& bin = bins_.emplace_back(std::make_unique<Bin>());
            bin->thread = std::thread([this, ptr = bin.get()] { BinThreadMain(ptr); });
        }
    }

    ~ScenePageStreamer() override {
        for (auto& bin : bins_) {
            bin->stop.store(true, std::memory_order_release);
            bin->Signal();
        }
        bool pending = false;
        for (auto& bin : bins_)
            for (auto& s : bin->slots)
                pending |= bool(s.upload);
        if (pending)
            ctx_.WaitForUploadsLocal();
        bins_.clear();
    }

    size_t ReadyCount() const {
        size_t ready = 0;
        for (auto& bin : bins_)
            for (auto& s : bin->slots)
                if (s.phase.load(std::memory_order_acquire) == Phase::Ready && !s.cancelled.load())
                    ++ready;
        return ready;
    }

    void SetUploadBudgetBytes(size_t bytes) {
        uploadLimit_ = std::max(size_t(4), bytes & ~size_t(3));
    }
    size_t LastUploadBytes() const {
        return lastUploadBytes_;
    }
    uint64_t CancelledCount() const {
        return cancelled_;
    }

    // A small ordered standby list owns inactive, immutable district resources.
    // Zero disables retention. Reset clears the list along with queued work.
    void SetStandbyLimit(uint32_t pages) {
        standby_.reserve(pages);
        standbyLimit_ = pages;
        TrimStandby();
    }
    size_t StandbyCount() const {
        return standby_.size();
    }
    uint64_t StandbyHits() const {
        return standbyHits_;
    }
    uint64_t StandbyEvictions() const {
        return standbyEvictions_;
    }
    bool SceneStandby(uint32_t i) const {
        return std::any_of(
            standby_.begin(), standby_.end(), [i](const auto& item) { return item.index == i; });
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
        for (auto i : active_) {
            if (!loaded_[i] || WithinEvictRadius(i, cameraPos))
                continue;
            try {
                Park(i, world_.DetachStreamedPage(*loaded_[i]));
            } catch (const std::exception& e) {
                std::cerr << "[PageStreamer] unload page " << i << " failed: " << e.what() << "\n";
                continue;
            }
            loaded_[i] = nullptr;
            changed = true;
        }

        if (changed)
            std::erase_if(active_, [&](auto i) { return !loaded_[i]; });

        // Only fully submitted pages can enter the merged scene.
        changed |= FoldCompleted(cameraPos);

        // Return already-paid pages first. Even a full heap can serve a hit.
        // Do this before pruning so a turn does not throw out the wanted page.
        uint32_t admitted = 0;
        for (size_t pos = 0; pos < standby_.size() && admitted < kMaxLoadsPerTick;) {
            const auto i = standby_[pos].index;
            if (!WithinRadius(i, cameraPos) || !FitsScene(i)) {
                ++pos;
                continue;
            }
            auto page = std::move(standby_[pos].page);
            standby_.erase(standby_.begin() + pos);
            if (Activate(i, std::move(page))) {
                ++standbyHits_;
                ++admitted;
                changed = true;
            }
        }

        // On a swap, park the outgoing page and take the wanted one before
        // applying the limit. Even one standby slot can serve A/B/A/B.
        TrimStandby();

        // Real frees retire through the usual GPU timeline. Don't issue a
        // new carve against ranges that have only been marked for release.
        bool reclaim = loadFailed_;
        index_.Query(cameraPos, radiusMeters_, nearby_);
        candidates_.clear();
        for (auto i : nearby_) {
            if (!loaded_[i] && !dispatched_[i] && WithinRadius(i, cameraPos) && FitsScene(i) &&
                !SceneStandby(i))
                candidates_.push_back(Rank(i, cameraPos));
        }
        std::sort(candidates_.begin(), candidates_.end());
        for (auto candidate : candidates_) {
            if (admitted >= kMaxLoadsPerTick)
                break;
            const auto i = candidate.scene;
            if (HeapNearlyFull()) {
                reclaim = true;
                if (!heapGateLogged_) {
                    std::cerr
                        << "[PageStreamer] static heap at admission limit, holding new loads\n";
                    heapGateLogged_ = true;
                }
                break;
            }
            // Yield room to a requested page before starting its uploads.
            // A conservative full-LOD estimate must never starve a page
            // that fits at its streamed LOD once standby is empty.
            if (!standby_.empty() &&
                HeapNearlyFull(manifest_.VertexCount(i), manifest_.IndexBytes(i))) {
                reclaim = true;
                break;
            }
            if (!Enqueue(candidate))
                break;
            ++admitted;
        }
        // Pace pressure evictions to avoid an unbounded destructor burst.
        if (!standby_.empty() && (reclaim || loadFailed_ || HeapNearlyFull() ||
                                  (sceneStreamer_ && sceneStreamer_->PageCachePressure())))
            ReleaseOldest();
        loadFailed_ = false;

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
        radiusMeters_ = std::max(0.f, r);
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
        return active_.size();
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
    void OnStreamingInterests(const tour::worldpartition::StreamingInterest* interests,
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
            if (!(in.layerMask &
                  tour::worldpartition::StreamLayerBit(tour::worldpartition::StreamLayer::Scene)))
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
    // Each SPSC slot carries one request to its decoder and one result back.
    // Main is the only writer of Free -> Requested and Ready -> Free/Requested.
    // The worker alone picks Requested slots and publishes Ready. Neither side
    // reuses the packet until acquire observes the other side's release.
    enum class Phase : uint8_t { Free, Requested, Ready };
    struct Slot {
        std::atomic<Phase> phase{Phase::Free};
        std::atomic<bool> cancelled{false};
        uint32_t scene = 0;
        StreamingPriority priority{};
        float distance = 0;
        DistrictBatchPtr batch;
        std::string error;
        // Main only, even when a decoder is preparing another texture batch.
        DistrictUploadPtr upload;
        smvk::ResourceManager::UploadFence retire{};
        bool reserved = false;
    };
    static constexpr size_t kSlots = 1 + config::kStreamMaxPendingPerBin;
    struct Bin {
        std::array<Slot, kSlots> slots;
        std::atomic<uint64_t> wake{0};
        std::atomic<bool> stop{false};
        size_t outstanding = 0;
        std::thread thread;
        void Signal() {
            wake.fetch_add(1, std::memory_order_release);
            wake.notify_one();
        }
        ~Bin() {
            stop.store(true, std::memory_order_release);
            Signal();
            if (thread.joinable())
                thread.join();
        }
    };
    struct Ready {
        Bin* bin;
        Slot* slot;
    };
    struct Candidate {
        uint32_t scene;
        StreamingPriority priority;
        float distance;
        bool operator<(const Candidate& other) const {
            if (priority != other.priority)
                return priority < other.priority;
            if (distance != other.distance)
                return distance < other.distance;
            return scene < other.scene;
        }
    };

    struct InactivePage {
        uint32_t index;
        std::unique_ptr<WorldPage> page;
    };

    bool FitsScene(uint32_t index) const {
        const auto& scene = world_.m_hierarchy;
        if (scene.nodeSlotBudget &&
            scene.hierarchy.size() - scene.nodeFreeList.size() + manifest_.Nodes(index) >
                scene.nodeSlotBudget)
            return false;
        return !maxLoadedMeshes_ ||
               world_.StreamMeshCount() + manifest_.Meshes(index) <= maxLoadedMeshes_;
    }
    void TrimStandby() {
        if (standby_.size() <= standbyLimit_)
            return;
        const auto count = standby_.size() - standbyLimit_;
        standby_.erase(standby_.begin(), standby_.begin() + count);
        standbyEvictions_ += count;
    }
    void ReleaseOldest() {
        standby_.erase(standby_.begin());
        ++standbyEvictions_;
    }
    void Park(uint32_t index, std::unique_ptr<WorldPage> page) {
        if (!page || !standbyLimit_)
            return;
        // Legacy full uploads and external images can live outside the
        // fixed pool. Never retain their unaccounted VRAM on speculation.
        if (page->textures.numObjects() &&
            (!sceneStreamer_ || !sceneStreamer_->CoversPageImages(*page)))
            return;
        standby_.push_back({index, std::move(page)});
    }
    bool Activate(uint32_t i, std::unique_ptr<WorldPage> page) {
        try {
            auto* raw = page.get();
            raw->streamedDistrict = true;
            world_.RegisterPage(std::move(page));
            world_.MergePage(*raw, uint32_t(world_.pages.size()) - 1, false);
            loaded_[i] = raw;
            active_.push_back(i);
            return true;
        } catch (const std::exception& e) {
            std::cerr << "[PageStreamer] fold page " << i << " failed: " << e.what() << "\n";
            return false;
        }
    }

    // Aborts all in-flight/queued district deserialization and unloads every
    // non-entry page, returning true when anything was unloaded. Runs on the
    // render thread inside Tick (the frame's streaming update section).
    bool ResetStreaming() {
        standby_.clear();
        loadFailed_ = false;
        for (auto& bin : bins_)
            for (auto& s : bin->slots)
                Cancel(s);
        bool changed = false;
        for (auto i : active_) {
            try {
                static_cast<void>(world_.DetachStreamedPage(*loaded_[i]));
            } catch (const std::exception& e) {
                std::cerr << "[PageStreamer] reset unload page " << i << " failed: " << e.what()
                          << "\n";
                continue;
            }
            loaded_[i] = nullptr;
            changed = true;
        }
        heapGateLogged_ = false;
        std::cerr << "[PageStreamer] reset: aborted in-flight, unloaded non-entry pages,"
                  << " restreaming around camera\n";
        return changed;
    }

    Candidate Rank(uint32_t i, glm::vec3 eye) const {
        glm::vec3 lo, hi;
        manifest_.Aabb(i, lo, hi);
        const auto d = eye - glm::clamp(eye, lo, hi);
        return {i, PriorityFor(i, eye), glm::dot(d, d)};
    }

    bool Enqueue(Candidate c) {
        glm::vec3 lo, hi;
        manifest_.Aabb(c.scene, lo, hi);
        auto* bin = bins_[DistrictIndex::Region((lo + hi) * .5f) % bins_.size()].get();
        for (auto& alternative : bins_)
            if (alternative->outstanding < bin->outstanding)
                bin = alternative.get();
        if (bin->outstanding == kSlots)
            return false;
        for (auto& s : bin->slots) {
            if (s.phase.load(std::memory_order_acquire) != Phase::Free)
                continue;
            s.scene = c.scene;
            s.priority = c.priority;
            s.distance = c.distance;
            s.cancelled.store(false, std::memory_order_relaxed);
            dispatched_[s.scene] = true;
            inFlightVertices_ += manifest_.VertexCount(s.scene);
            inFlightIndices_ += manifest_.IndexBytes(s.scene);
            s.reserved = true;
            ++bin->outstanding;
            s.phase.store(Phase::Requested, std::memory_order_release);
            bin->Signal();
            return true;
        }
        return false;
    }

    void ReleaseEstimate(Slot& s) {
        if (s.reserved) {
            inFlightVertices_ -= manifest_.VertexCount(s.scene);
            inFlightIndices_ -= manifest_.IndexBytes(s.scene);
            s.reserved = false;
        }
    }

    void Cancel(Slot& s) {
        if (s.phase.load(std::memory_order_acquire) == Phase::Free ||
            s.cancelled.exchange(true, std::memory_order_acq_rel))
            return;
        // A cancelled slot remains occupied until acknowledged. A new
        // request for this scene owns a DIFFERENT slot and reservation.
        dispatched_[s.scene] = false;
        ReleaseEstimate(s);
        if (s.upload)
            s.retire = ctx_.FlushUploadsTracked();
        ++cancelled_;
    }

    void Release(Bin& bin, Slot& s) {
        // Keep a cancelled prefix in its original bounded slot. No new
        // request can reuse its destinations or block the render thread.
        if (s.upload && !ctx_.UploadsRetired(s.retire))
            return;
        s.retire = {};
        if (!s.cancelled.load(std::memory_order_relaxed))
            dispatched_[s.scene] = false;
        ReleaseEstimate(s);
        s.upload.reset();
        s.batch.reset();
        s.error.clear();
        --bin.outstanding;
        s.phase.store(Phase::Free, std::memory_order_release);
    }

    bool FoldCompleted(glm::vec3 cameraPos) {
        ready_.clear();
        for (auto& bin : bins_) {
            for (auto& s : bin->slots) {
                const auto phase = s.phase.load(std::memory_order_acquire);
                if (phase == Phase::Free)
                    continue;
                if (!WithinRadius(s.scene, cameraPos))
                    Cancel(s);
                if (phase != Phase::Ready)
                    continue;
                if (s.cancelled.load(std::memory_order_relaxed)) {
                    Release(*bin, s);
                    continue;
                }
                if (!s.error.empty()) {
                    std::cerr << "[PageStreamer] decode page " << s.scene << " failed: " << s.error
                              << "\n";
                    Cancel(s);
                    Release(*bin, s);
                    loadFailed_ = true;
                    continue;
                }
                ready_.push_back({bin.get(), &s});
            }
        }
        std::sort(ready_.begin(), ready_.end(), [&](auto a, auto b) {
            return Rank(a.slot->scene, cameraPos) < Rank(b.slot->scene, cameraPos);
        });

        size_t remaining = uploadLimit_;
        bool folded = false;
        unsigned published = 0;
        for (auto [bin, ptr] : ready_) {
            if (remaining < 4 || published == kMaxLoadsPerTick)
                break;
            auto& s = *ptr;
            if (!FitsScene(s.scene)) {
                Cancel(s);
                Release(*bin, s);
                continue;
            }
            // Actual arena usage replaces the estimate at the first carve.
            ReleaseEstimate(s);
            std::unique_ptr<WorldPage> page;
            try {
                const auto progress = SubmitDistrict(
                    ctx_, sceneStreamer_, *s.batch, s.upload, remaining, uploadLimit_, page);
                if (progress == DistrictProgress::Pending)
                    break;
                if (progress == DistrictProgress::DecodeMore) {
                    const auto rank = Rank(s.scene, cameraPos);
                    s.priority = rank.priority;
                    s.distance = rank.distance;
                    s.phase.store(Phase::Requested, std::memory_order_release);
                    bin->Signal();
                    continue;
                }
                ctx_.FlushUploadsLocal();
                folded |= Activate(s.scene, std::move(page));
                ++published;
            } catch (const std::exception& e) {
                std::cerr << "[PageStreamer] submit page " << s.scene << " failed: " << e.what()
                          << "\n";
                Cancel(s);
                loadFailed_ = true;
            }
            Release(*bin, s);
        }
        lastUploadBytes_ = uploadLimit_ - remaining;
        if (lastUploadBytes_)
            ctx_.FlushUploadsLocal();
        return folded;
    }

    void BinThreadMain(Bin* bin) {
        for (;;) {
            const auto epoch = bin->wake.load(std::memory_order_acquire);
            if (bin->stop.load(std::memory_order_acquire))
                return;
            Slot* next = nullptr;
            for (auto& s : bin->slots) {
                if (s.phase.load(std::memory_order_acquire) != Phase::Requested)
                    continue;
                if (!next || Candidate{s.scene, s.priority, s.distance} <
                                 Candidate{next->scene, next->priority, next->distance})
                    next = &s;
            }
            if (!next) {
                bin->wake.wait(epoch, std::memory_order_acquire);
                continue;
            }
            if (!next->cancelled.load(std::memory_order_acquire)) {
                try {
                    next->batch = DecodeDistrict(*backend_,
                                                 next->scene,
                                                 streamTextures_,
                                                 fullCutouts_,
                                                 readTexture_,
                                                 std::move(next->batch));
                } catch (const std::exception& e) {
                    next->error = e.what();
                }
            }
            next->phase.store(Phase::Ready, std::memory_order_release);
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
    // estimated cost of queued CPU work until a real carve replaces it.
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

    // Incremental counters avoid rescanning the entire manifest for every
    // admission. Each slot releases its own reservation exactly once.
    bool HeapNearlyFull(uint64_t vertices = 0, uint64_t indices = 0) const {
        const auto& v = smvk::staticVertexFmtHeap.m_staticVertexBlock;
        const auto& i = smvk::staticVertexFmtHeap.m_staticIndexBlock;
        return (v.Capacity() && v.Used() + inFlightVertices_ + vertices >= GeometryBudget()) ||
               (i.Capacity() && i.Used() + inFlightIndices_ + indices >= IndexBudget());
    }

    std::vector<InactivePage> standby_;
    uint32_t standbyLimit_ = 8;
    uint64_t standbyHits_ = 0;
    uint64_t standbyEvictions_ = 0;
    uint64_t inFlightVertices_ = 0;
    uint64_t inFlightIndices_ = 0;
    bool loadFailed_ = false;
    World& world_;
    std::shared_ptr<const tour::PakBackend> backend_;
    smvk::ResourceManager& ctx_;
    tour::TextureStreamer* sceneStreamer_;
    const DistrictTextureReader readTexture_;
    tour::WorldManifestView manifest_; // fixed-size, offset-indexed (no copy)
    const DistrictIndex index_;
    std::vector<WorldPage*> loaded_; // sceneIndex -> registered page (flat index)
    std::vector<bool> dispatched_;   // sceneIndex -> queued/in-flight on a bin
    uint32_t entryScene_ = 0;
    glm::vec3 viewDir_{0.0f}; // forward (zero = unbiased spherical radius)
    float radiusMeters_ = 256.0f;
    // Scene-layer interest snapshot (see OnStreamingInterests/CommitFrame).
    glm::vec3 pendingCameraPos_{0.0f};
    float pendingRadius_ = 0.0f;
    bool hasInterest_ = false;
    size_t uploadLimit_ = 8 * 1024 * 1024;
    size_t lastUploadBytes_ = 0;
    uint64_t cancelled_ = 0;
    bool streamTextures_ = false, fullCutouts_ = false;
    std::vector<uint32_t> active_, nearby_;
    std::vector<Candidate> candidates_;
    std::vector<Ready> ready_;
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

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// WorldPage-free Map streaming. Content loading is a separate responsibility:
// the source must supply a decoded immutable Scene, stable resource leases,
// and valid World resource bindings before the hierarchy is published.
// Unsupported component types fail through World::InstantiateSceneHierarchy.
//
// ASYNC MODEL: tile page IO (ReadMapTileBatch) and per-placement Scene resolution
// run OFF the render thread on a single dedicated worker. The worker never
// touches World; it only produces resolved, resource-backed scene payloads.
// The render thread PUBLISHES at a safe point — the provider's pre-dispatch
// frame hook folds completed tiles inside CommitFrame. Each tile has its
// own ticket and rollback list. The frame shares one derived-cache rebuild.
// Generation-tagged requests make a stale result from an aborted/unbound
// stream a no-op. This is the ScenePageStreamer's Enqueue/FoldCompleted
// discipline carried forward for the direct path.
#include <Engine/App/world.h>
#include <Engine/WorldPartition/SceneTileProvider.h>
#include <Engine/WorldPartition/map_tile_pak.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace tour::worldpartition {

struct DirectScenePayload {
    std::shared_ptr<const ::tour::TransformHierarchy> scene;
    std::vector<tour::AssetLease> assets;
    tour::WorldSceneResourceMap resources;
};

// All World-mutating publication runs on the render thread. No GPU resource
// lifetime may end before the host's deferred retirement fence. The scene
// resolver must not mutate World AND must be safe to call on the worker
// thread; it prepares independent resource-backed scene data only.
class DirectMapSceneStreaming {
  public:
    using ResolveScene = std::function<bool(uint64_t, DirectScenePayload&, std::string&)>;

    DirectMapSceneStreaming(tour::World& world, ResolveScene resolve)
        : world_(world), resolve_(std::move(resolve)) {
        provider_.SetCallbacks([this](const SceneTileDescriptor& d,
                                      DesiredResidency desired,
                                      float priority,
                                      uint64_t ticket) { Load(d, desired, priority, ticket); },
                               [this](const SceneTileDescriptor& d) { return Retire(d.tile); });
        provider_.SetFrameCallback([this](uint64_t) { DrainCompleted(); });
        worker_ = std::thread([this] { WorkerMain(); });
    }

    ~DirectMapSceneStreaming() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cvRequest_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }
    DirectMapSceneStreaming(const DirectMapSceneStreaming&) = delete;
    DirectMapSceneStreaming& operator=(const DirectMapSceneStreaming&) = delete;

    SceneTileProvider& Provider() {
        return provider_;
    }
    WorldId ActiveMap() const {
        return provider_.ActiveWorld();
    }
    const std::string& LastError() const {
        return error_;
    }
    size_t ActiveTileCount() const {
        return active_.size();
    }
    size_t PersistentInstanceCount() const {
        return persistent_.size();
    }
    // Tiles enqueued or being read/resolved on the worker, not yet published.
    size_t InFlightTileCount() const {
        return inFlight_.size();
    }

    // Reader and resolver must outlive the binding; borrowed provider must
    // be unregistered from WorldPartition before this object is destroyed.
    bool BindMap(const tour::PakReader& reader, WorldId mapId) {
        error_.clear();
        if (!mapId || !resolve_) {
            error_ = "nonzero Map ID and a direct Scene resolver are required";
            return false;
        }
        if (ActiveMap() || provider_.ResidentCount() || provider_.PendingCount() ||
            !active_.empty() || !persistent_.empty() || !orphaned_.empty() || !inFlight_.empty()) {
            error_ = "retire the prior Map before binding a replacement";
            return false;
        }
        std::vector<SceneTileDescriptor> descriptors;
        std::vector<tour::CookedMapPlacement> persistent;
        if (!tour::DiscoverMapTiles(reader, mapId, descriptors) ||
            !tour::ReadPersistentPlacements(reader, mapId, persistent)) {
            error_ = "missing or corrupt Map manifest/placement page";
            return false;
        }
        if (!world_.SetActiveMapIdentity(mapId)) {
            error_ = "World already owns a different active Map's instances";
            return false;
        }
        // Persistent placements resolve + instantiate synchronously at bind
        // (a one-time cost), batched into ONE World scene transaction.
        std::vector<ResolvedPlacement> resolved;
        std::string resolveErr;
        if (!ResolvePlacements(persistent, resolved, resolveErr)) {
            error_ = resolveErr;
            world_.SetActiveMapIdentity(0);
            return false;
        }
        std::vector<uint64_t> created;
        world_.BeginSceneTransaction();
        const bool instantiated = InstantiateResolved(std::move(resolved), created);
        world_.EndSceneTransaction();
        if (!instantiated) {
            if (!Rollback(created))
                orphaned_ = std::move(created);
            if (orphaned_.empty())
                world_.SetActiveMapIdentity(0);
            return false;
        }
        if (!provider_.SetManifest(mapId, std::move(descriptors))) {
            error_ = "Scene tile manifest installation failed";
            if (!Rollback(created))
                orphaned_ = std::move(created);
            if (orphaned_.empty())
                world_.SetActiveMapIdentity(0);
            return false;
        }
        persistent_ = std::move(created);
        reader_ = &reader;
        return true;
    }

    // Must be invoked only at a safe scene-retirement publication boundary;
    // the host continues to own GPU fences for all referenced assets.
    bool UnbindMap() {
        error_.clear();
        // Cancel outstanding async work: bump the generation so any in-flight
        // result is discarded, then wait for the worker to drain before
        // touching reader_ or retiring anything.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++generation_;
            pending_.clear();
        }
        WaitForWorkerIdle();
        DrainCompleted(); // discards stale (pre-unbind) results
        inFlight_.clear();
        provider_.OnStreamingInterests(nullptr, 0);
        provider_.RetireFrame(0);
        if (!active_.empty()) {
            error_ = "streamed tiles could not all be retired";
            return false;
        }
        if (!Rollback(persistent_) || !Rollback(orphaned_))
            return false;
        if (!provider_.SetManifest(WorldId(0), {})) {
            error_ = "provider still has live tile requests";
            return false;
        }
        if (!world_.SetActiveMapIdentity(0)) {
            error_ = "World still contains direct scene instances";
            return false;
        }
        reader_ = nullptr;
        return true;
    }

    // Deterministic completion for tests and teardown (never the per-frame
    // hot path): WaitForWorkerIdle blocks until the worker has drained every
    // enqueued request; DrainCompleted folds finished results into the World
    // (render-thread publication — the same fold the frame hook runs).
    void WaitForWorkerIdle() {
        std::unique_lock<std::mutex> lock(mutex_);
        cvIdle_.wait(lock, [this] { return pending_.empty() && !busy_; });
    }
    // Folds every finished worker result (render-thread publication): wanted
    // tiles are batch-instantiated + activated in one World transaction.
    void DrainCompleted() {
        std::vector<LoadResult> results;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            results.swap(done_);
        }
        if (results.empty())
            return;
        // The entire fold runs on the render thread before any reader of
        // draw order or LOD data. Activation changes ticket and budget state
        // only, so failures can roll back just their own nodes before flush.
        world_.BeginSceneTransaction();
        for (LoadResult& r : results) {
            if (r.generation != generation_)
                continue; // stale: a rebind/unbind aborted this tile mid-flight
            const auto flight = inFlight_.find(r.tile);
            if (flight == inFlight_.end() || flight->second != r.ticket)
                continue; // a later request owns this tile
            inFlight_.erase(flight);
            // Interest may have dropped while the worker was reading: the
            // provider cancels the ticket + releases the reservation in its
            // RetireFrame, so drop the result without paying instantiate.
            if (!provider_.IsWanted(r.tile, r.ticket))
                continue;
            if (!r.ok) {
                error_ = r.error;
                provider_.ResetPending(r.tile, r.ticket); // retry next frame
                continue;
            }
            std::vector<uint64_t> created;
            if (!InstantiateResolved(std::move(r.placements), created)) {
                if (!Rollback(created))
                    orphaned_.insert(orphaned_.end(), created.begin(), created.end());
                provider_.ResetPending(r.tile, r.ticket);
                continue;
            }
            if (!provider_.Activate(r.tile, r.ticket)) {
                // A late completion may not resurrect a tile no longer wanted.
                if (!Rollback(created))
                    orphaned_.insert(orphaned_.end(), created.begin(), created.end());
                continue;
            }
            active_.emplace(r.tile, std::move(created));
        }
        world_.EndSceneTransaction();
    }

  private:
    struct ResolvedPlacement {
        uint64_t sceneAssetId = 0;
        glm::dmat4 worldTransform{1.0};
        DirectScenePayload payload;
    };
    struct LoadRequest {
        SceneTileDescriptor descriptor;
        uint64_t ticket = 0;
        uint64_t generation = 0;
        float priority = 1.0f;
        const tour::PakReader* reader = nullptr;
    };
    struct LoadResult {
        WorldTileKey tile;
        uint64_t ticket = 0;
        uint64_t generation = 0;
        bool ok = false;
        std::string error;
        std::vector<ResolvedPlacement> placements;
    };

    bool Rollback(std::vector<uint64_t>& instances) {
        while (!instances.empty()) {
            if (!world_.RetireSceneHierarchy(instances.back())) {
                error_ = "World failed to retire direct scene instance";
                return false;
            }
            instances.pop_back();
        }
        return true;
    }

    // Worker-side: resolve every placement into an independent, resource-
    // backed scene payload. Never mutates World. Thread-safe: resolve_ is
    // immutable after construction and must itself be World-free.
    bool ResolvePlacements(std::span<const tour::CookedMapPlacement> placements,
                           std::vector<ResolvedPlacement>& out,
                           std::string& err) {
        out.reserve(placements.size());
        for (const auto& placement : placements) {
            DirectScenePayload payload;
            std::string resolveErr;
            if (!resolve_(placement.sceneAssetId, payload, resolveErr) || !payload.scene) {
                err = "Scene resolver failed for " + std::to_string(placement.sceneAssetId) + ": " +
                      resolveErr;
                return false;
            }
            out.push_back(ResolvedPlacement{
                placement.sceneAssetId, placement.worldTransform, std::move(payload)});
        }
        return true;
    }

    // Render-side: publish a batch of resolved placements. On failure the
    // already-created instance ids remain in `created` for the caller to
    // roll back. The caller wraps the batch in a World scene transaction.
    bool InstantiateResolved(std::vector<ResolvedPlacement> placements,
                             std::vector<uint64_t>& created) {
        for (auto& placement : placements) {
            // World performs exact typed-resource and unsupported-component
            // validation; no placeholder resources or dropped nodes.
            std::string err;
            const uint64_t instance =
                world_.InstantiateSceneHierarchy(*placement.payload.scene,
                                                 placement.sceneAssetId,
                                                 placement.worldTransform,
                                                 std::move(placement.payload.assets),
                                                 err,
                                                 &placement.payload.resources);
            if (!instance) {
                error_ = "direct Scene publication failed: " + err;
                return false;
            }
            created.push_back(instance);
        }
        return true;
    }

    // Render thread: enqueue a tile read to the worker (no blocking IO here).
    void Load(const SceneTileDescriptor& descriptor,
              DesiredResidency,
              float priority,
              uint64_t ticket) {
        if (!orphaned_.empty()) {
            error_ = "unretired direct instances require cleanup before further loading";
            provider_.ResetPending(descriptor.tile, ticket);
            return;
        }
        if (!reader_) {
            error_ = "Map tile reader is unbound";
            provider_.ResetPending(descriptor.tile, ticket);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            LoadRequest request{descriptor, ticket, generation_, priority, reader_};
            const auto pos = std::upper_bound(pending_.begin(),
                                              pending_.end(),
                                              request,
                                              [](const LoadRequest& a, const LoadRequest& b) {
                                                  if (a.priority != b.priority)
                                                      return a.priority > b.priority;
                                                  return WorldTileKeyLess{}(a.descriptor.tile,
                                                                            b.descriptor.tile);
                                              });
            pending_.insert(pos, request);
        }
        cvRequest_.notify_one();
        inFlight_[descriptor.tile] = ticket;
    }

    bool Retire(WorldTileKey tile) {
        auto it = active_.find(tile);
        if (it == active_.end())
            return true;
        if (!Rollback(it->second))
            return false;
        active_.erase(it);
        return true;
    }

    void WorkerMain() {
        // Drain only already available requests. Never wait to fill a batch.
        constexpr size_t width = 8;
        std::array<LoadRequest, width> requests;
        std::array<SceneTileDescriptor, width> descriptors;
        std::array<MapTileUploadRange, width> ranges;
        std::vector<CookedMapPlacement> records;
        for (;;) {
            size_t count{};
            {
                std::unique_lock lock(mutex_);
                cvRequest_.wait(lock, [this] { return stop_ || !pending_.empty(); });
                if (stop_)
                    return;
                count = std::min(width, pending_.size());
                std::copy_n(pending_.begin(), count, requests.begin());
                pending_.erase(pending_.begin(), pending_.begin() + count);
                busy_ = true;
            }
            // One binding until UnbindMap joins all outstanding reads.
            for (size_t i = 0; i < count; i++)
                descriptors[i] = requests[i].descriptor;
            for (size_t start = 0; start < count;) {
                const auto tiles = std::span(descriptors).subspan(start, count - start);
                auto n = ReadMapTileBatch(*requests[start].reader, {tiles}, records, ranges);
                // A single valid tile always fits the default budget.
                if (!n) {
                    ranges[0] = {};
                    n = 1;
                }
                for (size_t i = 0; i < n; ++i) {
                    const auto& req = requests[start + i];
                    LoadResult result;
                    result.tile = req.descriptor.tile;
                    result.ticket = req.ticket;
                    result.generation = req.generation;
                    if (!ranges[i].valid)
                        result.error = "missing or corrupt Map tile";
                    else
                        result.ok = ResolvePlacements(
                            ranges[i].records(records), result.placements, result.error);
                    std::lock_guard lock(mutex_);
                    if (generation_ != req.generation || stop_)
                        break;
                    done_.push_back(std::move(result));
                }
                start += n;
                std::lock_guard lock(mutex_);
                if (generation_ != requests[0].generation || stop_)
                    break;
            }
            // Contain exceptional one-off tiles instead of retaining a
            // large scratch allocation for the rest of the session.
            if (records.capacity() > 32768)
                std::vector<CookedMapPlacement>().swap(records);
            {
                std::lock_guard lock(mutex_);
                busy_ = false;
                if (pending_.empty())
                    cvIdle_.notify_all();
            }
        }
    }

    tour::World& world_;
    ResolveScene resolve_;
    const tour::PakReader* reader_ = nullptr;
    SceneTileProvider provider_;
    std::map<WorldTileKey, std::vector<uint64_t>, WorldTileKeyLess> active_;
    std::map<WorldTileKey, uint64_t, WorldTileKeyLess> inFlight_; // tile -> ticket
    std::vector<uint64_t> persistent_;
    std::vector<uint64_t> orphaned_; // failed rollback remains reachable for retry
    std::string error_;

    std::thread worker_;
    std::mutex mutex_;                  // guards pending_ + done_ + stop_ + busy_
    std::condition_variable cvRequest_; // signaled on enqueue / stop
    std::condition_variable cvIdle_;    // signaled when the worker drains
    std::vector<LoadRequest> pending_;  // priority-ordered
    std::vector<LoadResult> done_;      // drained by the render thread
    bool stop_ = false;
    bool busy_ = false; // worker mid-request
    uint64_t generation_ = 0;
};

} // namespace tour::worldpartition

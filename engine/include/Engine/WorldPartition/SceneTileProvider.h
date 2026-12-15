// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Scene residency provider: a CPU-only streaming front-end for the existing
// WorldPartition. It does NOT mutate World or assume a pak-per-tile layout.
// The host supplies asynchronous request/cancel callbacks and acknowledges
// safe activation/retirement at its own render-thread publication boundary.

#include <Engine/WorldPartition/StreamBudgetPool.h>
#include <Engine/WorldPartition/StreamTicketLedger.h>
#include <Engine/WorldPartition/WorldPartition.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace engine::worldpartition {

struct SceneTileDescriptor {
    WorldTileKey tile{};
    uint64_t contentId = 0; // logical cooked tile ID, NOT a pak file offset
};

// Stable lexicographic ordering, including negative cell coordinates.
using SceneTileKeyLess = WorldTileKeyLess;

// 2D cell ordering for the spatial lookup index (see OnStreamingInterests).
struct WorldCellKeyLess {
    bool operator()(const WorldCellKey& a, const WorldCellKey& b) const {
        return a.x < b.x || (a.x == b.x && a.z < b.z);
    }
};

class SceneTileProvider final : public IWorldStreamProvider {
  public:
    using RequestCallback = std::function<
        void(const SceneTileDescriptor&, DesiredResidency, float priority, uint64_t ticket)>;
    using RetireCallback = std::function<bool(const SceneTileDescriptor&)>;
    // Optional render-thread hook run at the top of CommitFrame, BEFORE any
    // new dispatch. The direct Map adapter folds its worker's completed tile
    // loads here (its render-thread publication point), so completion is
    // published even on a frame that dispatches nothing new.
    using FrameCallback = std::function<void(uint64_t frameIndex)>;
    void SetFrameCallback(FrameCallback cb) {
        frameCallback_ = std::move(cb);
    }

    const char* ProviderName() const override {
        return "SceneTiles";
    }

    // Byte estimates must be conservative upper bounds. A finite byte cap
    // rejects requests when the host has not supplied an estimate.
    using CostEstimator = std::function<std::pair<uint64_t, uint64_t>(const SceneTileDescriptor&)>;
    void SetCostEstimator(CostEstimator estimator) {
        costEstimator_ = std::move(estimator);
    }
    void SetBudgetPool(StreamBudgetPool* pool) override {
        if (pool == budgets_)
            return;
        if (budgets_) {
            for (const auto& tile : reservations_)
                budgets_->Release(BudgetKey(tile));
            for (const auto& tile : retiring_)
                budgets_->Free(BudgetKey(tile));
        }
        reservations_.clear();
        retiring_.clear();
        budgets_ = pool;
    }

    void SetMaxNewRequestsPerFrame(size_t limit) {
        maxNewRequestsPerFrame_ = limit;
    }
    size_t MaxNewRequestsPerFrame() const {
        return maxNewRequestsPerFrame_;
    }

    // Residency policy (see docs/world_partition.md "Illustrative streaming
    // residency policy"): a tile is LOADED inside an interest's activation
    // radius, RETAINED inside activation + margin (an already-resident tile
    // is not evicted until it leaves the eviction radius), and held for at
    // least minResidencyFrames once activated. Velocity lead prefetches
    // ahead of fast movement (d_prefetch >= v_max * t_worstReady).
    void SetEvictionMarginMeters(double meters) {
        evictionMarginMeters_ = std::max(0.0, meters);
    }
    double EvictionMarginMeters() const {
        return evictionMarginMeters_;
    }
    void SetPrefetchLeadSeconds(double seconds) {
        prefetchLeadSeconds_ = std::max(0.0, seconds);
    }
    double PrefetchLeadSeconds() const {
        return prefetchLeadSeconds_;
    }
    void SetMinResidencyFrames(uint64_t frames) {
        minResidencyFrames_ = frames;
    }
    uint64_t MinResidencyFrames() const {
        return minResidencyFrames_;
    }

    // Manifest replaces previous availability, never runtime identity.
    // Do not swap a manifest while cells are resident: retire first.
    bool SetManifest(std::vector<SceneTileDescriptor> tiles) {
        const WorldId world = tiles.empty() ? 0 : tiles.front().tile.world;
        return SetManifest(world, std::move(tiles));
    }
    // Explicit identity supports Maps containing only persistent placements
    // or no cells yet. A nonzero world may have an empty tile manifest.
    bool SetManifest(WorldId world, std::vector<SceneTileDescriptor> tiles) {
        if (!resident_.empty() || !tickets_.Empty())
            return false;
        std::map<WorldTileKey, SceneTileDescriptor, SceneTileKeyLess> next;
        for (const auto& tile : tiles) {
            if (!world || tile.tile.world != world || !tile.contentId ||
                !next.emplace(tile.tile, tile).second)
                return false;
        }
        manifest_ = std::move(next);
        desired_.clear();
        activeWorld_ = world;
        // Spatial lookup: cell -> its tiles, so interest selection is
        // O(covered cells) instead of O(tiles) per interest.
        std::map<WorldCellKey, std::vector<SceneTileDescriptor>, WorldCellKeyLess> spatial;
        for (const auto& [key, tile] : manifest_)
            spatial[key.cell].push_back(tile);
        spatial_ = std::move(spatial);
        residentSince_.clear();
        // A manifest swap tears down the prior Map's whole resource set: its
        // still-retiring tiles' GPU allocations are going away with it, so
        // return their credits now rather than leaking them across worlds.
        if (budgets_)
            for (const auto& tile : retiring_)
                budgets_->Free(BudgetKey(tile));
        retiring_.clear();
        return true;
    }

    // Only one Map owns this provider at a time; zero means no active Map.
    WorldId ActiveWorld() const {
        return activeWorld_;
    }

    void SetCallbacks(RequestCallback request, RetireCallback retire) {
        request_ = std::move(request);
        retire_ = std::move(retire);
    }

    // Successful asynchronous completion must be acknowledged at the host's
    // safe publication point; failed requests can be retried by ResetPending.
    bool Activate(WorldTileKey cell, uint64_t ticket) {
        // A late completion may not resurrect a tile no longer desired.
        if (!desired_.count(cell) || !tickets_.Accept(cell, ticket))
            return false;
        resident_.insert(cell);
        residentSince_[cell] = frameIndex_;
        if (budgets_)
            budgets_->CompleteIo(BudgetKey(cell));
        return true;
    }

    bool ResetPending(WorldTileKey cell, uint64_t ticket) {
        if (!tickets_.Fail(cell, ticket))
            return false;
        ReleaseBudget(cell);
        return true;
    }

    // Host calls after the GPU retirement fence has passed for a retired
    // tile: physically reclaims its reserved GPU bytes (Retiring -> Freed).
    // Until then the tile still consumes the shared GPU budget, so a retired
    // tile whose fence is pending continues to block fresh admission.
    void CompleteRetirement(WorldTileKey cell) {
        retiring_.erase(cell);
        if (budgets_)
            budgets_->Free(BudgetKey(cell));
    }

    bool IsResident(WorldTileKey cell) const {
        return resident_.find(cell) != resident_.end();
    }
    // A cell is still a wanted, outstanding request (desired AND the ticket
    // is live). The direct adapter checks this before paying the instantiate
    // cost for an async result whose interest already dropped (the provider
    // cancels the ticket and releases the reservation in RetireFrame).
    bool IsWanted(WorldTileKey cell, uint64_t ticket) const {
        return desired_.count(cell) != 0 && tickets_.Matches(cell, ticket);
    }
    size_t ResidentCount() const {
        return resident_.size();
    }
    size_t PendingCount() const {
        return tickets_.PendingCount();
    }

    void OnStreamingInterests(const StreamingInterest* interests, size_t count) override {
        desired_.clear();
        if (!interests)
            return;
        const double cellSize = kRootCellSize;
        const double evictMargin = evictionMarginMeters_;
        for (size_t i = 0; i < count; ++i) {
            const auto& interest = interests[i];
            if (!activeWorld_ || interest.world != activeWorld_ ||
                !(interest.layerMask & StreamLayerBit(StreamLayer::Scene)) ||
                !std::isfinite(interest.radiusMeters) || interest.radiusMeters < 0.0 ||
                !std::isfinite(interest.priority) || !std::isfinite(interest.position.x) ||
                !std::isfinite(interest.position.z))
                continue;
            // Velocity lookahead: lead the interest position so prefetch stays
            // ahead of fast movement. Non-finite velocities contribute nothing.
            const double leadX = interest.position.x +
                                 (std::isfinite(interest.velocity.x) ? interest.velocity.x : 0.0) *
                                     prefetchLeadSeconds_;
            const double leadZ = interest.position.z +
                                 (std::isfinite(interest.velocity.z) ? interest.velocity.z : 0.0) *
                                     prefetchLeadSeconds_;
            const double activateRadius = interest.radiusMeters;
            const double evictRadius = interest.radiusMeters + evictMargin;
            // Direct spatial lookup: only the cells inside the (outermost)
            // eviction window are scanned, never the whole tile manifest.
            const int64_t loX = int64_t(std::floor((leadX - evictRadius) / cellSize));
            const int64_t hiX = int64_t(std::floor((leadX + evictRadius) / cellSize));
            const int64_t loZ = int64_t(std::floor((leadZ - evictRadius) / cellSize));
            const int64_t hiZ = int64_t(std::floor((leadZ + evictRadius) / cellSize));
            for (int64_t cz = loZ; cz <= hiZ; ++cz) {
                for (int64_t cx = loX; cx <= hiX; ++cx) {
                    const auto hit = spatial_.find(WorldCellKey{cx, cz});
                    if (hit == spatial_.end())
                        continue;
                    for (const auto& tile : hit->second) {
                        const WorldTileKey key = tile.tile;
                        const double x0 = double(key.cell.x) * cellSize;
                        const double z0 = double(key.cell.z) * cellSize;
                        const double dx = std::max({x0 - leadX, 0.0, leadX - (x0 + cellSize)});
                        const double dz = std::max({z0 - leadZ, 0.0, leadZ - (z0 + cellSize)});
                        const double dist = std::hypot(dx, dz);
                        if (dist <= activateRadius) {
                            // Distance-based priority within this interest:
                            // nearer tiles win otherwise-equal priorities.
                            const float prio =
                                interest.priority - float(dist / (activateRadius + 1.0)) * 1e-3f;
                            auto [it, inserted] =
                                desired_.try_emplace(key, std::make_pair(prio, interest.desired));
                            if (!inserted) {
                                it->second.first = std::max(it->second.first, prio);
                                if (uint8_t(interest.desired) > uint8_t(it->second.second))
                                    it->second.second = interest.desired;
                            }
                        } else if (dist <= evictRadius && resident_.count(key)) {
                            // Retention band: keep an already-resident tile out
                            // to the eviction radius (no load/evict churn at a
                            // residency boundary), never LOAD one out here.
                            desired_.try_emplace(
                                key, std::make_pair(interest.priority, interest.desired));
                        }
                    }
                }
            }
        }
    }

    size_t GatherRequests(StreamRequestSink* sink, uint64_t frameIndex) override {
        if (!sink)
            return 0;
        size_t count = 0;
        for (const auto& [key, policy] : desired_) {
            StreamRequest req{};
            req.layer = StreamLayer::Scene;
            req.world = key.world;
            req.cell = key.cell;
            req.priority = policy.first;
            req.desired = policy.second;
            req.frameRequested = frameIndex;
            sink->Push(req);
            ++count;
        }
        return count;
    }

    void CommitFrame(uint64_t frame) override {
        frameIndex_ = frame;
        if (frameCallback_)
            frameCallback_(frame);
        if (!request_ || maxNewRequestsPerFrame_ == 0)
            return;
        struct Candidate {
            WorldTileKey tile;
            float priority;
            DesiredResidency desired;
        };
        std::vector<Candidate> candidates;
        candidates.reserve(desired_.size());
        for (const auto& [key, policy] : desired_) {
            if (resident_.count(key) || tickets_.IsPending(key) ||
                manifest_.find(key) == manifest_.end())
                continue;
            candidates.push_back({key, policy.first, policy.second});
        }
        SelectStreamRequests(
            candidates, maxNewRequestsPerFrame_, [](const Candidate& a, const Candidate& b) {
                if (a.priority != b.priority)
                    return a.priority > b.priority;
                return SceneTileKeyLess{}(a.tile, b.tile);
            });
        for (const auto& candidate : candidates) {
            const auto it = manifest_.find(candidate.tile);
            if (it == manifest_.end())
                continue;
            const auto ticket = tickets_.Issue(candidate.tile);
            if (!ticket)
                break; // exhausted ticket IDs, fail closed
            if (budgets_) {
                const auto cost = costEstimator_ ? costEstimator_(it->second)
                                                 : std::pair<uint64_t, uint64_t>{0, 0};
                if (!budgets_->Reserve(
                        BudgetKey(candidate.tile), cost.first, cost.second, candidate.priority)) {
                    tickets_.Fail(candidate.tile, *ticket);
                    continue; // another provider may be using the shared budget
                }
                reservations_.insert(candidate.tile);
            }
            request_(it->second, candidate.desired, candidate.priority, *ticket);
        }
    }

    void RetireFrame(uint64_t frame) override {
        frameIndex_ = frame;
        // Retire callbacks must defer GPU/scene destruction until safe;
        // the host owns the actual retirement fence and asset release.
        for (auto it = resident_.begin(); it != resident_.end();) {
            if (desired_.count(*it)) {
                ++it;
                continue;
            }
            // Minimum residency: a just-activated tile is held for a few
            // frames so a residency-boundary oscillation cannot load/unload
            // churn it. (frame wraps are handled with an explicit guard.)
            const auto since = residentSince_.find(*it);
            if (minResidencyFrames_ && since != residentSince_.end() &&
                (frame < since->second || frame - since->second < minResidencyFrames_)) {
                ++it;
                continue;
            }
            const auto desc = manifest_.find(*it);
            if (retire_ && desc != manifest_.end() && !retire_(desc->second)) {
                ++it; // failed retirement must remain resident for retry
                continue;
            }
            RetireBudget(*it); // Retiring: GPU bytes held until the fence passes
            residentSince_.erase(*it);
            it = resident_.erase(it);
        }
        // A canceled IO request must not be treated as a newly resident tile.
        // Backend cancellation is the caller's responsibility; subsequent
        // asynchronous completion will be rejected by Activate().
        tickets_.CancelUndesired([&](const WorldTileKey& key) { return desired_.count(key) != 0; });
        for (auto it = reservations_.begin(); it != reservations_.end();) {
            if (desired_.count(*it) || resident_.count(*it)) {
                ++it;
                continue;
            }
            if (budgets_)
                budgets_->Release(BudgetKey(*it));
            it = reservations_.erase(it);
        }
    }

    // A higher-priority request displaced one of this provider's reservations
    // in the shared pool. Cancel an in-flight load (its ticket), or retire a
    // resident tile (the pool already freed its credits, so no RetireBudget
    // here) so the accounting matches the physical work. Retiring entries are
    // never displaced.
    void OnReservationDisplaced(const StreamBudgetKey& key) override {
        for (auto it = reservations_.begin(); it != reservations_.end(); ++it) {
            if (!(BudgetKey(*it) == key))
                continue;
            const WorldTileKey tile = *it;
            const bool wasResident = resident_.count(tile) != 0;
            reservations_.erase(it);
            tickets_.Cancel(tile);
            if (wasResident) {
                const auto desc = manifest_.find(tile);
                if (retire_ && desc != manifest_.end())
                    retire_(desc->second); // host retire -> World rollback
                resident_.erase(tile);
                residentSince_.erase(tile);
            }
            return;
        }
    }

  private:
    static StreamBudgetKey BudgetKey(const WorldTileKey& tile) {
        StreamBudgetKey key{};
        key.world = tile.world;
        key.layer = StreamLayer::Scene;
        key.cell = tile.cell;
        key.pathBits = tile.path.bits;
        return key;
    }
    void ReleaseBudget(const WorldTileKey& tile) {
        if (!reservations_.erase(tile))
            return;
        if (budgets_)
            budgets_->Release(BudgetKey(tile));
    }
    // Logical retirement: the resident tile's GPU bytes stay reserved until
    // the host's CompleteRetirement (the GPU fence) physically frees them.
    void RetireBudget(const WorldTileKey& tile) {
        if (!reservations_.erase(tile))
            return;
        if (budgets_)
            budgets_->Retire(BudgetKey(tile));
        retiring_.insert(tile);
    }
    StreamBudgetPool* budgets_ = nullptr;
    CostEstimator costEstimator_;
    std::set<WorldTileKey, SceneTileKeyLess> reservations_;
    std::set<WorldTileKey, SceneTileKeyLess> retiring_;
    WorldId activeWorld_ = 0;
    std::map<WorldTileKey, SceneTileDescriptor, SceneTileKeyLess> manifest_;
    std::map<WorldCellKey, std::vector<SceneTileDescriptor>, WorldCellKeyLess> spatial_;
    std::map<WorldTileKey, std::pair<float, DesiredResidency>, SceneTileKeyLess> desired_;
    std::map<WorldTileKey, uint64_t, SceneTileKeyLess> residentSince_;
    StreamTicketLedger<WorldTileKey, SceneTileKeyLess> tickets_;
    size_t maxNewRequestsPerFrame_ = 8;
    std::set<WorldTileKey, SceneTileKeyLess> resident_;
    double evictionMarginMeters_ = 0.0;
    double prefetchLeadSeconds_ = 0.0;
    uint64_t minResidencyFrames_ = 0;
    uint64_t frameIndex_ = 0;
    RequestCallback request_;
    RetireCallback retire_;
    FrameCallback frameCallback_;
};

} // namespace engine::worldpartition

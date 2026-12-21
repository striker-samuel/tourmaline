// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
//
// WorldPartitionTests: the shared spatial-streaming core's CPU contracts
// (docs/world_partition.md milestone 1 — synthetic cells, no terrain):
//   * world-cell addressing (floor discipline, negative coordinates,
//     exact boundaries, 256 m root / 64 m subcell hierarchy);
//   * field-brick alignment relationships (fog 1 m/voxel -> 4 bricks per
//     root cell axis = one per 64 m subcell; wind 4 m/voxel -> 1);
//   * the interest set (priority-first ordering, layer masks);
//   * the provider frame sequence (interests -> gather -> commit ->
//     retire, with the recorded request currency sorted);
//   * the active-cell coverage accounting.
//
// Hand-rolled runner (no test framework dependency), like the other tests.

#include <cstdint>
#include <iostream>
#include <vector>

#include <glm/glm.hpp>

#include <Engine/Placement/placement_stream_provider.h>
#include <Engine/WorldPartition/StreamBudgetPool.h>
#include <Engine/WorldPartition/WorldPartition.h>

namespace wp = tour::worldpartition;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    if (++g_checks, cond)
        std::cout << "PASS " << name << "\n";
    else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

// A recording provider (the synthetic-cell milestone-1 client).
struct RecordingProvider final : wp::IWorldStreamProvider {
    int interestsCalls = 0;
    int commitCalls = 0;
    int retireCalls = 0;
    size_t lastInterestCount = 0;
    bool sawCommitAfterInterests = false;

    const char* ProviderName() const override {
        return "Recording";
    }
    void OnStreamingInterests(const wp::StreamingInterest* interests, size_t count) override {
        ++interestsCalls;
        lastInterestCount = count;
    }
    size_t GatherRequests(wp::StreamRequestSink* sink, uint64_t frameIndex) override {
        // One request per interest cell (the diagnostic currency), each
        // stamped with the frame like a real provider would.
        for (size_t i = 0; i < lastInterestCount; ++i) {
            wp::StreamRequest r{};
            r.frameRequested = frameIndex;
            sink->Push(r);
        }
        return lastInterestCount;
    }
    void CommitFrame(uint64_t frameIndex) override {
        (void)frameIndex;
        ++commitCalls;
    }
    void RetireFrame(uint64_t frameIndex) override {
        (void)frameIndex;
        ++retireCalls;
    }
};

// A fixed-burst provider (the request-capacity regression driver): pushes
// `count` distinct-priority requests per frame.
struct BurstProvider final : wp::IWorldStreamProvider {
    size_t count = 0;
    size_t gatherCalls = 0;

    const char* ProviderName() const override {
        return "Burst";
    }
    void OnStreamingInterests(const wp::StreamingInterest*, size_t) override {}
    size_t GatherRequests(wp::StreamRequestSink* sink, uint64_t frameIndex) override {
        ++gatherCalls;
        for (size_t i = 0; i < count; ++i) {
            wp::StreamRequest r{};
            r.frameRequested = frameIndex;
            r.priority = float(i); // distinct: the sort is verifiable
            sink->Push(r);
        }
        return count;
    }
    void CommitFrame(uint64_t) override {}
    void RetireFrame(uint64_t) override {}
};

} // namespace

int main() {
    // ---- cell addressing ----
    {
        const wp::WorldCellKey c = wp::GetWorldCell(glm::dvec3(100.0, 0.0, 100.0));
        Check(c.x == 0 && c.z == 0, "cell.positive-inside-zero");
    }
    {
        const wp::WorldCellKey c = wp::GetWorldCell(glm::dvec3(-1.0, 0.0, 0.0));
        Check(c.x == -1 && c.z == 0, "cell.negative-floor");
    }
    {
        const wp::WorldCellKey c = wp::GetWorldCell(glm::dvec3(-256.0, 0.0, 255.999));
        Check(c.x == -1 && c.z == 0, "cell.exact-negative-boundary");
    }
    {
        const wp::WorldCellKey c = wp::GetWorldCell(glm::dvec3(-256.001, 0.0, 256.0));
        Check(c.x == -2 && c.z == 1, "cell.just-past-boundaries");
    }
    {
        const wp::WorldCellKey c = wp::GetWorldCell(glm::dvec3(256.0, 8.0, 512.0));
        Check(c.x == 1 && c.z == 2, "cell.exact-positive-boundary");
    }
    {
        // ---- env-zone march cache: the tile-key invalidation predicate ----
        // The C++ MIRROR of environment.hlsli EnvZoneSegment's cell-level
        // gate — `!cache.live || any(cache.cell != cellKey)` — kept in
        // lockstep with the shader (the EnvTileCell mirror discipline).
        // The 425a6ec review's regression cases: the old all() form
        // only invalidated when BOTH X and Z differed, so an X-only or
        // Z-only tile crossing kept the previous tile's cell + record
        // (the wrong zone's fog density across tile borders — the exact
        // per-tile inconsistency the per-segment rework exists to
        // remove); only the diagonal crossing ever invalidated.
        const glm::ivec2 kEnvZoneCellOutOfGrid(0x7fffffff, 0x7fffffff);
        const auto tileChanged = [](glm::ivec2 a, glm::ivec2 b) {
            return (a.x != b.x) || (a.y != b.y); // any(a != b), the HLSL form
        };
        Check(tileChanged(glm::ivec2(0, 0), glm::ivec2(1, 0)),
              "envzone.tile-cache-x-only-crossing-invalidates");
        Check(tileChanged(glm::ivec2(1, 0), glm::ivec2(1, 1)),
              "envzone.tile-cache-z-only-crossing-invalidates");
        Check(tileChanged(glm::ivec2(0, 0), glm::ivec2(1, 1)),
              "envzone.tile-cache-diagonal-crossing-invalidates");
        Check(!tileChanged(glm::ivec2(2, 3), glm::ivec2(2, 3)),
              "envzone.tile-cache-same-tile-keeps-cache");
        Check(tileChanged(glm::ivec2(2, 3), kEnvZoneCellOutOfGrid) &&
                  tileChanged(kEnvZoneCellOutOfGrid, glm::ivec2(2, 3)),
              "envzone.tile-cache-in-out-of-grid-transitions-invalidate");
        // The out-of-grid sentinel CANONICALIZES every miss to one cell
        // (environment.hlsli's note) — marching outside the grid must
        // not refetch per step.
        Check(!tileChanged(kEnvZoneCellOutOfGrid, kEnvZoneCellOutOfGrid),
              "envzone.tile-cache-out-of-grid-sentinel-caches");
        // Model the metadata-only cache: a resident tile suppresses the
        // far tier even when no candidate influences this particular point.
        // A change of either coordinate must clear stale resident metadata.
        bool live = false;
        glm::ivec2 cachedCell(0);
        unsigned first = 0, count = 0, resolves = 0;
        const auto resolve = [&](glm::ivec2 cell, unsigned newFirst, unsigned newCount) {
            if (live && !tileChanged(cachedCell, cell))
                return;
            live = true;
            cachedCell = cell;
            first = newFirst;
            count = newCount;
            ++resolves;
        };
        resolve(glm::ivec2(2, 3), 12, 2);
        resolve(glm::ivec2(2, 3), 99, 0);
        Check(first == 12 && count == 2 && resolves == 1,
              "envzone.tile-cache-reuses-candidate-range");
        resolve(glm::ivec2(3, 3), 0, 0);
        Check(first == 0 && count == 0 && resolves == 2,
              "envzone.tile-cache-clears-unresident-range");
        resolve(kEnvZoneCellOutOfGrid, 0, 0);
        resolve(kEnvZoneCellOutOfGrid, 0, 0);
        Check(count == 0 && resolves == 3, "envzone.tile-cache-far-fallback-reuses-miss");
    }
    {
        // Bounds math: cell (-1,-1) spans [-256,0) x [-256,0).
        glm::dvec3 mn(0.0), mx(0.0);
        wp::WorldCellBounds(wp::WorldCellKey{-1, -1}, 256.0, mn, mx);
        Check(mn.x == -256.0 && mn.z == -256.0 && mx.x == 0.0 && mx.z == 0.0,
              "cell.bounds-negative");
    }
    {
        const wp::WorldSubcellKey s = wp::GetWorldSubcell(glm::dvec3(-1.0, 0.0, 63.9));
        Check(s.x == -1 && s.z == 0, "subcell.negative-floor");
        const wp::WorldCellKey c = wp::SubcellToCell(s);
        Check(c.x == -1 && c.z == 0, "subcell.to-cell");
    }

    // ---- constexpr binary tile path / local XZ addressing ----
    {
        constexpr auto root = wp::WorldTilePath::FromXY(0, 0, 0);
        constexpr auto tile = wp::WorldTilePath::FromXY(3, 2, 2);
        constexpr auto maxTile = wp::WorldTilePath::FromXY(0x7fffffffu, 0x7fffffffu, 31);
        static_assert(root.IsRoot() && root.Level() == 0);
        static_assert(tile.Valid() && tile.IsXZTile() && tile.ToXY().x == 3 && tile.ToXY().z == 2 &&
                      tile.Level() == 2);
        static_assert(tile.Parent().Parent() == wp::WorldTilePath::FromXY(1, 1, 1));
        static_assert(maxTile.Valid() && maxTile.ToXY().x == 0x7fffffffu &&
                      maxTile.ToXY().z == 0x7fffffffu);
        static_assert(!wp::WorldTilePath::FromXY(4, 0, 2).Valid());
        static_assert(!wp::WorldTilePath::FromXY(0, 0, 32).Valid());
        static_assert(!maxTile.Child(0).Valid());
        static_assert(!root.Parent().Valid());
        static_assert(!root.Child(0).IsXZTile());
        Check(tile.bits != wp::WorldTilePath::FromXY(3, 2, 3).bits,
              "tilepath.level-is-part-of-identity");
        const wp::WorldTileKey a{7, {1, -2}, tile};
        const wp::WorldTileKey b{7, {1, -2}, root};
        const wp::WorldTileKey c{7, {2, -2}, tile};
        const wp::WorldTileKey d{8, {1, -2}, tile};
        const wp::WorldTileKeyLess less{};
        Check(!(a == b) && less(b, a) && !less(a, b), "tilepath.distinct-depth-ordering");
        Check(less(a, c) && less(a, d), "tilepath.cell-and-world-ordering");
    }

    // ---- field-brick alignment relationships ----
    {
        Check(wp::BricksPerRootCell(1.0) == 4, "align.fog-1m-brick-per-64m-subcell");
        Check(wp::BricksPerRootCell(4.0) == 1, "align.wind-4m-brick-per-256m-cell");
        Check(wp::BricksPerRootCell(0.5) == 8, "align.half-metre-brick");
    }

    // ---- interest ordering + layer masks ----
    {
        wp::WorldPartition p;
        wp::StreamingInterest in[3];
        in[0].priority = 0.5f;
        in[0].layerMask = wp::StreamLayerBit(wp::StreamLayer::Terrain);
        in[1].priority = 2.0f;
        in[1].layerMask = wp::StreamLayerBit(wp::StreamLayer::WorldField);
        in[2].priority = 1.0f;
        p.SetInterests(in, 3);
        Check(p.InterestCount() == 3 && p.Interests()[0].priority == 2.0f &&
                  p.Interests()[1].priority == 1.0f,
              "interest.priority-first-sorted");
    }

    // ---- provider registration and cancellation contracts ----
    {
        wp::WorldPartition p;
        RecordingProvider rec;
        p.AddProvider(nullptr);
        p.AddProvider(&rec);
        p.AddProvider(&rec);
        Check(p.ProviderCount() == 1, "provider.null-and-duplicate-ignored");
        wp::StreamingInterest interest{};
        p.SetInterests(&interest, 1);
        p.UpdateFrame(40);
        Check(rec.commitCalls == 1, "provider.one-commit-despite-duplicate");
        p.SetInterests(nullptr, 0); // teleport/unload: cancel prior demand
        p.UpdateFrame(41);
        Check(p.InterestCount() == 0 && rec.lastInterestCount == 0,
              "provider.empty-interest-cancels-previous");
        Check(rec.commitCalls == 2 && rec.retireCalls == 2,
              "provider.empty-interest-still-retires");
    }

    // ---- the provider frame sequence ----
    {
        wp::WorldPartition p;
        RecordingProvider rec;
        p.AddProvider(&rec);
        wp::StreamingInterest in;
        in.priority = 1.0f;
        p.SetInterests(&in, 1);
        p.UpdateFrame(7);
        p.UpdateFrame(8);
        Check(rec.interestsCalls == 2 && rec.lastInterestCount == 1,
              "frame.interests-delivered-per-frame");
        Check(rec.commitCalls == 2 && rec.retireCalls == 2, "frame.commit-and-retire-order");
        Check(p.RequestCount() == 1, "frame.requests-recorded");
        Check(p.Requests()[0].frameRequested == 8, "frame.request-carries-frame");
    }

    // ---- renderer-style provider detach + reattach ----
    {
        wp::WorldPartition p;
        RecordingProvider rec;
        wp::StreamingInterest interest{};
        p.AddProvider(&rec);
        p.SetInterests(&interest, 1);
        p.UpdateFrame(10);
        Check(p.ProviderCount() == 1 && rec.commitCalls == 1, "frame.first-attachment");
        p.ClearProviders();
        Check(p.ProviderCount() == 0 && p.InterestCount() == 0 && p.RequestCount() == 0 &&
                  p.DroppedRequestCount() == 0,
              "frame.detach-clears-borrowed-provider-and-observations");
        p.AddProvider(&rec);
        p.SetInterests(&interest, 1);
        p.UpdateFrame(11);
        Check(p.ProviderCount() == 1 && rec.commitCalls == 2 && rec.retireCalls == 2 &&
                  p.RequestCount() == 1 && p.Requests()[0].frameRequested == 11,
              "frame.reattach-does-not-duplicate-provider");
    }

    // ---- request recording GROWS past the initial 256-slot scratch ----
    // (the silent-truncation regression: providers collectively pushing
    // more than the initial capacity must have EVERY request recorded —
    // a dropped terrain-streaming request is undiagnosable at runtime).
    {
        wp::WorldPartition p;
        BurstProvider burst;
        burst.count = 289; // 17x17 root cells: just past the 256 scratch
        p.AddProvider(&burst);
        wp::StreamingInterest in;
        in.priority = 1.0f;
        p.SetInterests(&in, 1);
        p.UpdateFrame(1);
        Check(p.RequestCount() == 289, "frame.requests-grow-past-256");
        Check(p.DroppedRequestCount() == 0, "frame.requests-none-dropped");
        // The sorted recording contract survives the growth (priority
        // descending) and the LAST request is present, not just the
        // first 256.
        Check(p.Requests()[0].priority == 288.0f && p.Requests()[288].priority == 0.0f &&
                  p.Requests()[288].frameRequested == 1,
              "frame.requests-recorded-to-the-end");
        // A second frame reuses the grown scratch (still complete).
        p.UpdateFrame(2);
        Check(p.RequestCount() == 289 && burst.gatherCalls == 2, "frame.requests-reuse-scratch");
    }

    // ---- Placement provider: same interest flow as WorldFields, with
    // distinct layer filtering, half-open root request math and a single
    // partition commit callback (no GPU dependency in this test). ----
    {
        wp::WorldPartition p;
        tour::PlacementStreamProvider placement;
        placement.SetFrameSource(true, glm::vec4(-256.0f, -256.0f, 256.0f, 256.0f));
        int commits = 0;
        size_t receivedRects = 0;
        glm::vec4 lastRect(0.0f);
        placement.SetCommitCallback([&](const glm::vec4* rects, size_t count, uint64_t) {
            ++commits;
            receivedRects = count;
            lastRect = rects[0];
            return true;
        });
        p.AddProvider(&placement);
        tour::PlacementStreamProvider bank;
        bank.SetFrameSource(true, glm::vec4(-256.f, -256.f, 256.f, 256.f), 8.0);
        glm::vec4 bankRect{};
        bank.SetCommitCallback([&](const glm::vec4* rects, size_t count, uint64_t) {
            bankRect = rects[0];
            return count == 1;
        });
        p.AddProvider(&bank);
        wp::StreamingInterest fields{};
        fields.radiusMeters = 30.0;
        fields.layerMask = wp::StreamLayerBit(wp::StreamLayer::WorldField);
        wp::StreamingInterest veg{};
        veg.position = glm::dvec3(224.0, 0.0, 224.0);
        veg.radiusMeters = 32.0;
        veg.priority = 5.0f;
        veg.layerMask = wp::StreamLayerBit(wp::StreamLayer::Placement);
        const wp::StreamingInterest inputs[2] = {fields, veg};
        p.SetInterests(inputs, 2);
        p.UpdateFrame(11);
        Check(commits == 1 && placement.CommittedThisFrame() && receivedRects == 1,
              "placement.partition-commit");
        Check(lastRect == glm::vec4(192.0f, 192.0f, 256.0f, 256.0f),
              "placement.partition-clipped-rect");
        Check(bank.CommittedThisFrame() && bankRect == glm::vec4(216.f, 216.f, 232.f, 232.f),
              "placement.independent-layer-radii");
        Check(p.RequestCount() == 2 && p.Requests()[0].layer == wp::StreamLayer::Placement &&
                  p.Requests()[0].cell == wp::WorldCellKey{0, 0} &&
                  p.Requests()[1].cell == wp::WorldCellKey{0, 0},
              "placement.partition-half-open-root-request");
        // Disabling a runtime must clear prior frame's pending views.
        bank.SetFrameSource(false, glm::vec4(0.0f));
        placement.SetFrameSource(false, glm::vec4(0.0f));
        p.UpdateFrame(12);
        Check(!placement.CommittedThisFrame() && placement.InterestRectCount() == 0 &&
                  p.RequestCount() == 0 && commits == 1,
              "placement.partition-disable-clears-state");
        // A masked-out interest never reaches the placement callback.
        placement.SetFrameSource(true, glm::vec4(-256.0f, -256.0f, 256.0f, 256.0f));
        p.SetInterests(&fields, 1);
        p.UpdateFrame(13);
        Check(!placement.CommittedThisFrame() && commits == 1, "placement.partition-layer-mask");
    }

    // ---- shared IO + prospective GPU admission ----
    {
        wp::WorldPartition partition;
        auto& budgets = partition.Budgets();
        budgets.SetLimits({128, 1024, 2});
        const wp::StreamBudgetKey scene{41, wp::StreamLayer::Scene, {0, 0}};
        const wp::StreamBudgetKey env{41, wp::StreamLayer::Environment, {0, 0}, {0, 0}};
        const wp::StreamBudgetKey other{41, wp::StreamLayer::Environment, {1, 0}, {4, 0}};
        Check(!budgets.Reserve(scene, 0, 256), "budget.reject-unknown-io-with-finite-cap");
        Check(!budgets.Reserve(scene, 64, 0), "budget.reject-unknown-vram-with-finite-cap");
        Check(budgets.Reserve(scene, 64, 512), "budget.scene-reservation");
        Check(!budgets.Reserve(scene, 64, 512), "budget.no-duplicate-reservation");
        Check(budgets.Reserve(env, 64, 512), "budget.environment-shares-pool");
        Check(!budgets.Reserve(other, 1, 1), "budget.blocks-over-capacity");
        Check(budgets.InFlightIoBytes() == 128 && budgets.ReservedGpuBytes() == 1024 &&
                  budgets.InFlightRequests() == 2,
              "budget.tracks-global-totals");
        Check(budgets.CompleteIo(scene) && budgets.InFlightIoBytes() == 64 &&
                  budgets.InFlightRequests() == 1,
              "budget.io-completion-frees-bandwidth");
        Check(!budgets.Reserve(other, 1, 1), "budget.gpu-cap-survives-io-completion");
        Check(budgets.Release(scene) && budgets.ReservedGpuBytes() == 512,
              "budget.retirement-frees-gpu-reservation");
        Check(budgets.Reserve(other, 1, 1) && budgets.ReservationCount() == 2,
              "budget.retired-capacity-can-be-reused");
        Check(budgets.Release(env) && budgets.Release(other) && budgets.InFlightIoBytes() == 0 &&
                  budgets.ReservedGpuBytes() == 0 && budgets.InFlightRequests() == 0,
              "budget.cancel-and-retire-release-all");
    }

    // ---- active-cell coverage ----
    {
        wp::WorldPartition p;
        wp::StreamingInterest in;
        in.position = glm::dvec3(0.0, 0.0, 0.0);
        in.radiusMeters = 0.0; // exactly one cell
        p.SetInterests(&in, 1);
        Check(p.ActiveCellCount() == 1, "coverage.point-interest");
        // A radius spanning the 4-corner boundary of (0,0),(1,0),(0,1),(1,1)
        in.radiusMeters = 256.0;
        p.SetInterests(&in, 1);
        Check(p.ActiveCellCount() == 9, "coverage.radius-interest");
    }

    // ---- GPU lifetime/residency lifecycle (Retiring vs Freed) ----
    {
        wp::StreamBudgetPool pool;
        pool.SetLimits({128, 768, 4});
        const wp::StreamBudgetKey a{41, wp::StreamLayer::Scene, {0, 0}};
        Check(pool.Reserve(a, 64, 512), "lifecycle.reserve-loading");
        Check(pool.StateOf(a) == wp::StreamBudgetPool::ReservationState::Loading,
              "lifecycle.starts-loading");
        Check(pool.CompleteIo(a) &&
                  pool.StateOf(a) == wp::StreamBudgetPool::ReservationState::Ready,
              "lifecycle.io-completion-ready");
        // Logical retirement does NOT return the GPU credit.
        Check(pool.Retire(a) && pool.StateOf(a) == wp::StreamBudgetPool::ReservationState::Retiring,
              "lifecycle.retire-marks-retiring");
        Check(pool.RetiringGpuBytes() == 512 && pool.ReservedGpuBytes() == 512 &&
                  pool.RetiringCount() == 1,
              "lifecycle.retiring-still-consumes-memory");
        // A retired tile still blocks fresh admission (it occupies memory).
        Check(!pool.Reserve({41, wp::StreamLayer::Scene, {1, 0}}, 64, 512),
              "lifecycle.retiring-blocks-admission");
        // Only physical completion (Free) returns the credit.
        Check(pool.Free(a) && pool.ReservedGpuBytes() == 0 && pool.RetiringCount() == 0,
              "lifecycle.free-returns-credit");
        Check(pool.Reserve({41, wp::StreamLayer::Scene, {1, 0}}, 64, 512),
              "lifecycle.capacity-reusable-after-free");
        Check(pool.Release({41, wp::StreamLayer::Scene, {1, 0}}),
              "lifecycle.release-aborts-immediately");
    }

    // ---- global priority arbitration: a critical request displaces a
    //      background in-flight reservation from another provider ----
    {
        wp::StreamBudgetPool pool;
        pool.SetLimits({128, 1024, 1}); // one in-flight request at a time
        std::vector<wp::StreamBudgetKey> displaced;
        pool.SetEvictionSink([&](wp::StreamBudgetKey key, float) { displaced.push_back(key); });
        const wp::StreamBudgetKey background{41, wp::StreamLayer::Environment, {5, 5}, {0, 0}};
        const wp::StreamBudgetKey critical{41, wp::StreamLayer::Collision, {0, 0}};
        Check(pool.Reserve(background, 64, 256, 0.0f), "arbitration.background-admitted");
        // Equal priority cannot displace.
        Check(!pool.Reserve(critical, 64, 256, 0.0f), "arbitration.equal-priority-no-displace");
        // Higher priority displaces the in-flight background reservation.
        Check(pool.Reserve(critical, 64, 256, 10.0f), "arbitration.critical-displaces-background");
        Check(displaced.size() == 1 && displaced[0] == background,
              "arbitration.displaced-key-reported");
        Check(!pool.Contains(background) && pool.Contains(critical),
              "arbitration.background-evicted");
    }

    // ---- resident-content preemption + retiring is never displaced ----
    {
        wp::StreamBudgetPool pool;
        pool.SetLimits({128, 512, 4});
        std::vector<wp::StreamBudgetKey> displaced;
        pool.SetEvictionSink([&](wp::StreamBudgetKey key, float) { displaced.push_back(key); });
        const wp::StreamBudgetKey resident{41, wp::StreamLayer::Scene, {0, 0}};
        const wp::StreamBudgetKey urgent{41, wp::StreamLayer::Scene, {1, 0}};
        Check(pool.Reserve(resident, 64, 512, 0.0f) && pool.CompleteIo(resident),
              "arbitration.resident-ready");
        // A strictly-higher-priority request displaces the RESIDENT tile.
        Check(pool.Reserve(urgent, 64, 512, 10.0f), "arbitration.critical-displaces-resident");
        Check(displaced.size() == 1 && displaced[0] == resident,
              "arbitration.resident-displaced-key");
        Check(!pool.Contains(resident) && pool.Contains(urgent), "arbitration.resident-evicted");
    }
    {
        wp::StreamBudgetPool pool;
        pool.SetLimits({128, 512, 4});
        const wp::StreamBudgetKey a{41, wp::StreamLayer::Scene, {0, 0}};
        const wp::StreamBudgetKey b{41, wp::StreamLayer::Scene, {1, 0}};
        Check(pool.Reserve(a, 64, 512, 0.0f) && pool.CompleteIo(a) && pool.Retire(a),
              "arbitration.retiring-marked");
        // A Retiring entry still holds its memory: it is never displaced and
        // keeps blocking admission even for a higher-priority request.
        Check(!pool.Reserve(b, 64, 512, 10.0f), "arbitration.retiring-not-displaced");
    }

    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}

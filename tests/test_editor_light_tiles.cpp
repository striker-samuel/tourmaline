// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_light_tiles.h"
#include <iostream>
#include <stdexcept>

using namespace editor::lighting;
namespace {
void require(bool ok, const char* what) {
    if (!ok)
        throw std::runtime_error(what);
}
} // namespace
int main() {
    Session s;
    Token t;
    t.view.width = 17;
    t.view.height = 9;
    t.view.scene = 1;
    t.view.node = 10;
    t.view.component = 4;
    t.view.uuid = "A";
    t.frame = 1;
    t.sorted = 1;
    s.begin(t);
    const Tile a{3, 2, 1, true}, b{1, 1, 1, false}, both{2, 2, 2, true}, sky{};
    const Tile first[]{a, both, sky, b, sky, a}, shifted[]{b, both, a, sky, sky, a};
    auto publish = [&](auto& input) {
        s.begin(t);
        return s.accept(t, s.epoch, std::span<const Tile>(input));
    };
    require(publish(first), "first");
    auto& p = s.live.stats;
    require(p.tiles == 6 && p.affected == 3 && p.overlap == 1 && p.pairs == 5 &&
                p.mean() == 5. / 6 && p.percent() == 50 && p.p95 == 2 && p.peak == 2 &&
                s.live.contains(5),
            "partial tile and empty sky");
    require(s.pin(), "pin");
    auto prior = t;
    auto oldEpoch = s.epoch;
    ++t.revision;
    ++t.frame;
    t.sorted = 0;
    require(publish(shifted) && s.pinned() && s.delta.added == 1 && s.delta.removed == 1 &&
                s.delta.net() == 0 && s.delta.retained == 2 && s.live.contains(2) &&
                !s.live.contains(0) && s.base.contains(0),
            "same count, different tiles");
    require(!s.accept(prior, oldEpoch, std::span<const Tile>(first)) && s.live.contains(2),
            "late frame");
    ++t.revision;
    ++t.frame;
    require(publish(first) && s.delta.retained == 3 && !s.delta.added && !s.delta.removed, "undo");
    Tile blank[6]{};
    ++t.frame;
    require(publish(blank) && s.live.token.scoped() && !p.affected && !p.pairs && !p.p95 &&
                s.delta.removed == 3,
            "culled");
    ++t.frame;
    t.sorted = missing;
    require(publish(blank) && !s.live.token.scoped() && !s.pinned() && !s.pin(), "missing");
    t.sorted = 7;
    Tile dense[6]{{0, 1207, 1200, true}};
    ++t.frame;
    require(publish(dense) && p.negative == 1 && dense[0].difference() == -1207 && p.peak == 1200 &&
                p.p95 == 1200,
            "no rollover");
    auto packed = unpack(0x015E5F60u);
    require(packed.member && packed.final == 94 && packed.accurate == 95 &&
                packed.approximate == 96,
            "device packing");
    auto change = [&](auto fn) {
        ++t.frame;
        require(publish(first) && s.pin(), "pin before change");
        auto last = t;
        auto serial = s.epoch;
        ++t.frame;
        fn(t.view);
        s.begin(t);
        require(!s.pinned() && !s.live.stats.tiles && !s.reason.empty() &&
                    !s.accept(last, serial, std::span<const Tile>(first)),
                "mismatch");
        t.view = last.view;
    };
    change([](auto& v) { v.projection[12] = .1f; });
    change([](auto& v) { ++v.width; });
    change([](auto& v) { ++v.scene; });
    change([](auto& v) { ++v.settings; });
    change([](auto& v) { ++v.node; });
    change([](auto& v) { ++v.component; });
    change([](auto& v) { ++v.generation; });
    change([](auto& v) { v.uuid = "B"; });
    t.view.width = 0;
    ++t.frame;
    require(!publish(blank), "no empty targets");
    s.reset("Baked view");
    require(!s.current.frame && !s.pinned(), "view closed");
    t.view.width = 17;
    Token camera = t;
    camera.view.projection[9] += .25f;
    ++camera.frame;
    require(camera.sameTimingContext(t) && camera.view.mismatch(t.view),
            "camera motion keeps timings but invalidates tile comparisons");
    ++camera.view.height;
    require(!camera.sameTimingContext(t), "timings split at viewport resize");
    --camera.view.height;
    ++camera.revision;
    require(!camera.sameTimingContext(t), "timings split on edit");
    require(proceduralInterval("PlacementMaskZ") && proceduralInterval("ShadowCascade2") &&
                proceduralInterval("GPUSceneCascadeBuild") && proceduralInterval("TerrainDepth") &&
                proceduralInterval("CanopyCull") && proceduralInterval("Main") &&
                !proceduralInterval("Bloom"),
            "procedural interval filter");
    History h;
    h.add(1, "Frame", -1);
    require(!h.newest, "unavailable");
    for (int i = 1; i <= 200; ++i)
        h.add(i, "Frame", i);
    auto result = h.rows.at("Frame").stats(h.newest);
    require(result.count == 120 && result.median == 140.5 && result.p95 == 194,
            "rolling GPU percentiles");
    require(!h.rows.at("Frame").stats(320).count, "stale timestamps");
    h.add(201, "GPUSceneCascadeBuild", .25);
    h.add(201, "GPUSceneCascadeBuild", .125);
    h.add(201, "GPUSceneCascadeBuild", -1.0);
    h.add(202, "GPUSceneCascadeBuild", .625);
    auto& builds = h.rows.at("GPUSceneCascadeBuild");
    auto sums = builds.stats(h.newest);
    require(sums.count == 2 && sums.median == .5 && sums.p95 == .625 && sums.latest == 202,
            "sum valid intervals before computing per-frame percentiles");
    h.add(321, "GPUSceneCascadeBuild", .875);
    h.add(321, "GPUSceneCascadeBuild", .125);
    h.add(320, "GPUSceneCascadeBuild", 2.0);
    sums = builds.stats(h.newest);
    require(sums.count == 2 && sums.p95 == 1.0 && sums.latest == 321,
            "ring wrap restarts the accumulator and late arrivals cannot change the window");
    std::cout
        << "17x9, membership, baseline, sort, invalidation, wide counts and timestamps passed\n";
}

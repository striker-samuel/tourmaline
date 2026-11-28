// SPDX-License-Identifier: MIT
#include <Engine/WorldPartition/RepresentationArbiter.h>
#include <Engine/WorldPartition/RepresentationDependencies.h>
#include <Engine/WorldPartition/RepresentationRecord.h>
#include <Engine/WorldPartition/RepresentationWorkLedger.h>
#include <Engine/WorldPartition/SceneChangeJournal.h>

#include <iostream>
#include <limits>

namespace wp = engine::worldpartition;
namespace wc = engine::worldchannels;

int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::cout << (ok ? "PASS " : "FAIL ") << name << '\n';
        if (!ok)
            ++failures;
    };

    const wp::RepresentationResourceKey base{{1, 2, 3}, wp::SurfaceAddress{-1, 0, 0}};
    auto channel = base;
    channel.owner.channel = 4;
    auto world = base;
    world.owner.world = 4;
    auto dataset = base;
    dataset.owner.dataset = 4;
    auto lod = base;
    lod.address = wp::SurfaceAddress{-1, 0, 1};
    auto volume = base;
    volume.address = wp::VolumeAddress{-1, 0, 0, 0};
    auto object = base;
    object.address = wp::ObjectAddress{1, 0};
    auto invalid = base;
    invalid.owner.world = 0;
    wc::ChannelDesc desc{2,
                         1,
                         "terrain.height",
                         wc::Domain::Surface2D,
                         wc::ValueKind::Float32,
                         wp::StreamLayer::Terrain,
                         256.0,
                         3,
                         true};
    check(wp::MatchesChannel(base, desc) && !wp::MatchesChannel(volume, desc) &&
              !wp::MatchesChannel(channel, desc),
          "channel domain and identity");

    wp::RepresentationWorkLedger ledger;
    check(!ledger.SetDesired(invalid, 1) && !ledger.SetDesired(base, 0),
          "invalid requests rejected");
    for (const auto& key : {base, channel, world, dataset, lod, volume, object})
        check(ledger.SetDesired(key, 1), "independent representation key accepted");
    check(ledger.Count() == 7, "world/channel/dataset/domain/lod do not alias");
    auto first = ledger.Issue(base);
    if (!first)
        return 1;
    check(!ledger.Issue(base), "duplicate work suppressed");
    check(ledger.MarkPublished(*first) && ledger.Current(base), "initial publication");
    check(!ledger.MarkPublished(*first) && !ledger.Issue(base),
          "no duplicate completion or clean rebuild");
    check(ledger.SetDesired(base, 2) && !ledger.Current(base) &&
              ledger.PublishedRevision(base) == 1,
          "old generation retained during edit");
    auto second = ledger.Issue(base);
    if (!second)
        return 1;
    check(ledger.SetDesired(base, 3) && !ledger.CanPublish(*second) &&
              !ledger.MarkPublished(*second),
          "obsolete revision cannot publish");
    check(!ledger.SetDesired(base, 2), "desired revision cannot regress");
    auto third = ledger.Issue(base);
    if (!third)
        return 1;
    check(ledger.Fail(*third, 10, 4) && !ledger.Issue(base, 13), "retry cooldown");
    auto retry = ledger.Issue(base, 14);
    if (!retry)
        return 1;
    check(ledger.Forget(base) && ledger.SetDesired(base, 1), "forget and reacquire");
    auto fresh = ledger.Issue(base);
    if (!fresh)
        return 1;
    check(!ledger.MarkPublished(*retry) && ledger.CanPublish(*fresh),
          "late completion cannot revive old demand");
    check(ledger.Reset() && ledger.SetDesired(base, 1), "new session");
    auto afterReset = ledger.Issue(base);
    if (!afterReset)
        return 1;
    check(!ledger.MarkPublished(*fresh) && ledger.MarkPublished(*afterReset),
          "epoch isolates new session");

    using Status = wp::SceneChangeJournal::ReadStatus;
    wp::SceneChangeJournal journal(2);
    auto raster = journal.SnapshotCursor();
    auto gi = raster;
    wp::SceneChange edit;
    edit.kind = wp::SceneChangeKind::Transform;
    edit.source = {1, wp::SceneSourceKind::Instance, 42, 7};
    edit.sourceRevision = 1;
    edit.oldBounds = wp::SceneChangeBounds{{-3, 0, 0}, {-2, 1, 1}};
    edit.newBounds = wp::SceneChangeBounds{{1, 0, 0}, {2, 1, 1}};
    check(journal.Append(edit), "append old/new bounds");
    auto batch = journal.Read(raster, 1);
    check(batch.status == Status::Ready && batch.changes.size() == 1 &&
              batch.changes[0].oldBounds && batch.changes[0].oldBounds->min[0] == -3 &&
              batch.changes[0].newBounds && batch.changes[0].newBounds->min[0] == 1,
          "raster reads change bounds");
    check(journal.Read(gi, 1).changes.size() == 1, "GI independently reads same change");
    raster = batch.next;
    edit.sourceRevision = 2;
    check(journal.Append(edit), "second edit");
    edit.sourceRevision = 3;
    check(journal.Append(edit), "third edit wraps");
    check(journal.Read(gi, 2).status == Status::ResnapshotRequired,
          "lagging reader must resnapshot");
    auto remaining = journal.Read(raster, 2);
    check(remaining.status == Status::Ready && remaining.changes.size() == 2 &&
              remaining.changes[0].sourceRevision == 2 && remaining.changes[1].sourceRevision == 3,
          "current reader gets ordered changes through wrap");
    check(journal.Read(remaining.next, 1).changes.empty(), "caught-up cursor");
    check(journal.Read(raster, 0).next.nextSequence == raster.nextSequence,
          "zero batch does not advance");
    auto bad = journal.SnapshotCursor();
    ++bad.nextSequence;
    check(journal.Read(bad, 1).status == Status::InvalidCursor, "future cursor rejected");
    edit.newBounds->min[0] = std::numeric_limits<double>::infinity();
    check(!journal.Append(edit), "non-finite bounds rejected");
    check(journal.Reset() && journal.Read(raster, 1).status == Status::ResnapshotRequired,
          "reset invalidates readers");
    wp::SceneChangeJournal empty(0);
    edit.newBounds.reset();
    check(!empty.Append(edit) && empty.Read(empty.SnapshotCursor(), 1).changes.empty(),
          "zero capacity is safe");

    // ---- Representation dependency graph ----
    {
        wp::RepresentationDependencyGraph graph;
        const wp::RepresentationResourceKey unitA{{1, 10, 1}, wp::VolumeAddress{0, 0, 0, 0}};
        const wp::RepresentationResourceKey unitB{{1, 11, 1}, wp::VolumeAddress{0, 0, 0, 0}};
        const wp::SourceRef src{1, wp::SceneSourceKind::Instance, 42};
        check(graph.AddUnit(unitA, {{src, 0}}), "dag source-dependent unit accepted");
        check(graph.AddUnit(unitB, {{unitA, 0}}), "dag unit-dependent unit accepted");
        check(graph.UnitCount() == 2 && graph.DirtyCount() == 0, "dag starts clean");
        auto hit = graph.InvalidateSource(src, 7);
        check(hit.size() == 1 && hit[0] == unitA && graph.Dirty(unitA) && !graph.Dirty(unitB),
              "dag source invalidation hits direct dependents only");
        hit = graph.InvalidateUnit(unitA);
        check(hit.size() == 1 && hit[0] == unitB && graph.Dirty(unitB),
              "dag unit republish propagates to dependents");
        graph.ClearDirtyAll();
        check(graph.DirtyCount() == 0, "dag clear dirty");
        check(!graph.AddUnit(unitA, {{unitB, 0}}), "dag rejects A -> B while B -> A (cycle)");
        check(graph.AddUnit(unitA, {{src, 0}}), "dag rollback preserves prior edges");
    }

    // ---- Representation arbiter (admission + budget + publication) ----
    {
        wp::RepresentationArbiter arbiter(100); // 100-byte hard budget
        const wp::RepresentationResourceKey a{{1, 20, 1}, wp::ObjectAddress{1, 0}};
        const wp::RepresentationResourceKey b{{1, 20, 1}, wp::ObjectAddress{2, 0}};
        check(arbiter.Submit({a, 1, 1, 0, 40, 5, {}}), "arbiter submit A");
        check(arbiter.Submit({b, 1, 2, 0, 40, 5, {a}}), "arbiter submit B (depends on A)");
        auto grant = arbiter.Grant(1000, 1);
        check(grant.size() == 1 && grant[0] == a, "arbiter grants only dependency-ready A");
        check(arbiter.Publish(a) && arbiter.Published(a) && arbiter.ReservedBytes() == 40,
              "arbiter publish A reserves bytes");
        grant = arbiter.Grant(1000, 2);
        check(grant.size() == 1 && grant[0] == b, "arbiter grants B after A publishes");
        check(arbiter.Publish(b) && arbiter.ReservedBytes() == 80, "arbiter publish B");
        check(arbiter.Retire(a) && arbiter.ReservedBytes() == 40, "arbiter retire releases bytes");

        wp::RepresentationArbiter small(50);
        small.Submit({a, 1, 1, 0, 60, 5, {}}); // 60 > 50: over the hard budget
        check(small.Grant(1000, 1).empty() && small.PendingCount() == 1,
              "arbiter hard byte budget blocks over-capacity work");

        wp::RepresentationArbiter arb2(100);
        arb2.Submit({a, 1, 0, 0, 10, 1, {}});
        check(arb2.Grant(1000, 1).size() == 1, "arb2 grants A");
        check(arb2.Fail(a, 1, 5), "arb2 fail A");
        check(arb2.Grant(1000, 3).empty(), "arb2 cooldown blocks retry");
        check(!arb2.Grant(1000, 6).empty(), "arb2 retries after cooldown");
    }

    // ---- Representation record + publication (persistence + GPU) ----
    {
        const wp::RepresentationResourceKey r{{1, 30, 1}, wp::SurfaceAddress{0, 0, 0}};
        wp::RepresentationRecordKey rk{r, 0xabc, 3, 1, 0};
        auto rk2 = rk;
        check(rk == rk2 && rk.sourceHash == 0xabc && rk.schema == 1,
              "record key identity + source hash");
        rk2.schema = 2;
        check(rk != rk2, "record key distinguishes schema");
        wp::RepresentationRecord rec{rk, 0xdead, true};
        check(rec.Fresh(0xdead) && !rec.Fresh(0xbeef), "record freshness vs content hash");
        rec.complete = false;
        check(!rec.Fresh(0xdead), "incomplete record is never fresh");
        wp::RepresentationPublication pub{r, 3, 3, 0x1000, 1, 0};
        check(pub.generation == 3 && pub.fenceValue == 3 && pub.binding == 0x1000,
              "publication carries generation + fence + binding");
    }

    std::cout << failures << " failures\n";
    return failures ? 1 : 0;
}

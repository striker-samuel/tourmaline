// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <SQLiteCpp/SQLiteCpp.h>
#include <algorithm>
#include <barrier>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <world_repository.h>

namespace {
using namespace tour::authoring;
namespace fs = std::filesystem;
int checks = 0;
void check(bool value, const char* why) {
    if (!value)
        throw std::runtime_error(why);
    ++checks;
}
template <class F> void reject(F fn, const char* why) {
    try {
        fn();
    } catch (const std::exception&) {
        ++checks;
        return;
    }
    throw std::runtime_error(why);
}
std::string id(int n) {
    auto s = std::to_string(n);
    return std::string(32 - s.size(), '0') + s;
}
const Level level{id(21), id(22), 0xc000000000000012ULL};
constexpr Scope A{-1, 0}, B{0, 0}, C{1, 0}, D{2, 0};
Node root(int key, double x, std::string name) {
    return {id(key), {}, id(7), std::move(name), {x, 0, 0}};
}
void plannedReads(const std::string& path, const std::string& local) {
    Ledger db(path, level);
    auto a = root(40, -5.5, "Stone"), b = root(41, 1.25, "Sand");
    auto first =
        db.submit(Change{level, id(81), id(1), "place", {{{A}, 0, {a}}, {{B}, 0, {b}}}, {}});
    check(first.published(), "manifest fixture");
    auto missing = std::vector{A, D, C, B};
    auto plan = db.manifest(missing, 1);
    auto x = uint32_t(EncodePage(level, A, {a}).size()),
         y = uint32_t(EncodePage(level, B, {b}).size());
    check(plan.level == level && plan.at == 1 && plan.entries.size() == 4 &&
              plan.entries[0].bytes == x && plan.entries[1].bytes == 0 &&
              plan.entries[2].bytes == 0 && plan.entries[3].bytes == y &&
              plan.ranges == std::vector<PageRange>{{0, 4, x + y}},
          "ordered manifest contains canonical byte lengths and empty keys");
    auto split = PlanPageReads(level, missing, 1, plan.entries, std::max(x, y));
    check(split.ranges == std::vector<PageRange>{{0, 3, x}, {3, 1, y}},
          "budget splits contiguous ranges");
    Workspace receiver(local, level, id(86));
    receiver.sync(db, missing, 0);
    {
        SQLite::Database store(path, SQLite::OPEN_READWRITE);
        SQLite::Statement badSize(store, "UPDATE object_sizes SET bytes=bytes-1 WHERE digest=?");
        badSize.bind(1, plan.entries[3].version.digest);
        badSize.exec();
        reject([&] { receiver.sync(db, missing, 1, std::max(x, y)); }, "damaged last range");
        check(receiver.read(A)->snapshot == 0 && receiver.read(B)->snapshot == 0,
              "no partial sync");
        store.exec("DELETE FROM object_sizes");
    }
    receiver.sync(db, missing, 1, std::max(x, y));
    check(receiver.read(A)->working == Page{a} && receiver.read(B)->working == Page{b} &&
              receiver.read(C)->snapshot == 1,
          "retry the complete snapshot with a small range budget");
    auto prior = db.readRange(split, 0);
    check(prior.size() == 3 && prior[0].nodes == Page{a} && prior[1].nodes.empty() &&
              prior[2].nodes.empty(),
          "mixed range including absent pages");
    check(db.submit(Change{level, id(81), id(2), "remove", {{first.versions[1], 1, {}}}, {}})
              .published(),
          "remove between range reads");
    check(db.readRange(split, 1).front().nodes == Page{b} && db.read(B, 2).nodes.empty(),
          "range request stays at original snapshot");
    auto empty = db.manifest({B, C}, 2);
    check(empty.ranges == std::vector<PageRange>{{0, 2, 0}} &&
              empty.entries[0].version.generation == 2 && !empty.entries[1].version.generation,
          "generation distinguishes tombstone from never created");
    auto raw = db.readBytes({A, C}, 1);
    check(raw.size() == 2 && raw.front().body == EncodePage(level, A, {a}) &&
              raw.back().body.empty(),
          "byte read returns original canonical body");
    reject([&] { db.manifest({A, A}, 1); }, "duplicate manifest key");
    reject([&] { db.manifest({A}, 3); }, "future manifest revision");
    reject([&] { PlanPageReads(level, missing, 1, plan.entries, 1); },
           "object larger than byte budget");
    reject([&] { PlanPageReads(level, missing, 0, plan.entries); },
           "manifest contains future entry");
    reject([&] { db.readRange(plan, 1); }, "nonexistent range");
    auto damaged = plan;
    ++damaged.ranges[0].bytes;
    reject([&] { db.readRange(damaged, 0); }, "wrong total");
    damaged.ranges[0].first = UINT32_MAX;
    reject([&] { db.readRange(damaged, 0); }, "wrapped range");
    damaged = plan;
    ++damaged.level.world;
    reject([&] { db.readRange(damaged, 0); }, "foreign Level");
    damaged = plan;
    damaged.entries[0].version.digest[0] ^= 1;
    reject([&] { db.readRange(damaged, 0); }, "wrong content");
    {
        SQLite::Database store(path, SQLite::OPEN_READWRITE);
        store.exec("DELETE FROM object_sizes");
        check(db.manifest(missing, 1).ranges == plan.ranges,
              "uncached size falls back to actual length");
        store.exec("INSERT INTO object_sizes SELECT digest,1 FROM objects");
        reject([&] { db.readRange(db.manifest(missing, 1), 0); }, "wrong indexed size");
        store.exec("UPDATE objects SET payload='incorrect'");
    }
    reject([&] { db.readBytes({B}, 1); }, "corrupt body rejected before transfer");
}

void summaries(const std::string& path) {
    Ledger db(path, level);
    const Region area{{-5, -2}, {6, 5}}, west{{-4, 0}, {-1, 3}}, east{{0, 0}, {3, 3}};
    const Region empty{{-2, -2}, {-1, -1}}, single{A, A};
    check(db.coverage(area, 0) == Coverage{0, {}, {area}}, "no implicit coverage");
    auto emptyWest = db.indexRegion(west, 0);
    auto pageA = root(21, -.5, "Beach");
    auto pageB = root(22, 1, "Dunes");
    auto pageC = root(23, 8192, "Ridge");
    auto publish = [&](int64_t at, Scope s, Page nodes) {
        auto v = db.read(s, at).version;
        Change c{level, id(100), id(int(200 + at)), "move", {{v, at, nodes}}, {}};
        check(db.submit(c).revision == at + 1, "summary fixture publish");
    };
    publish(0, A, {pageA});
    publish(1, B, {pageB});
    auto sub = db.indexRegion(single, 2);
    auto parent = db.indexRegion(west, 2);
    check(parent.digest != sub.digest && parent.digest != emptyWest.digest,
          "different content and bounds");
    auto partial = db.coverage(area, 2);
    ValidateCoverage(area, partial);
    check(partial.covered == std::vector{parent} && !partial.unindexed.empty(),
          "prefer the largest complete square");
    check(db.coverage(single, 2).covered == std::vector{sub}, "subregion still queryable");
    auto verify = [&](Region wanted, int64_t snapshot) {
        const auto all = db.scan(wanted.min, wanted.max, snapshot);
        const auto report = db.coverage(wanted, snapshot);
        ValidateCoverage(wanted, report);
        std::vector<Version> assembled;
        auto load = [&](Region region) {
            auto rows = db.scan(region.min, region.max, snapshot);
            assembled.insert(assembled.end(), rows.begin(), rows.end());
            return rows;
        };
        for (auto& row : report.covered)
            check(Summarize(level, row.bounds, load(row.bounds)) == row,
                  "summary matches exhaustive scan");
        for (auto& region : report.unindexed)
            load(region);
        std::sort(
            assembled.begin(), assembled.end(), [](auto& a, auto& b) { return a.scope < b.scope; });
        check(assembled == all, "entire partition agrees with exact ledger");
        // Independent, cell-by-cell verification on the small test rectangle.
        for (int64_t x = wanted.min.x; x <= wanted.max.x; ++x)
            for (int64_t z = wanted.min.z; z <= wanted.max.z; ++z) {
                auto has = [&](Region r) {
                    return x >= r.min.x && z >= r.min.z && x <= r.max.x && z <= r.max.z;
                };
                int count = 0;
                for (auto& s : report.covered)
                    count += has(s.bounds);
                for (auto& r : report.unindexed)
                    count += has(r);
                if (count != 1)
                    throw std::runtime_error("uncovered or duplicated cell");
            }
    };
    verify(area, 0);
    verify(area, 1);
    verify(area, 2);
    publish(2, C, {pageC}); // Uncovered at revision 2.
    Ledger delayed(path, level);
    auto oldEast = delayed.indexRegion(east, 2);
    check(db.coverage(area, 3) == Coverage{3, {}, {area}},
          "late index must not cover a later revision");
    auto newEast = db.indexRegion(east, 3);
    check(newEast != oldEast && parent == db.indexRegion(west, 3), "rebuild only compares content");
    check(db.indexRegion(empty, 3) != emptyWest, "empty content includes bounds");
    db.indexRegion({{4, 2}, {5, 3}}, 3);
    db.indexRegion({{1, 4}, {1, 4}}, 3);
    auto delta = db.compareContent(area, 2, 3);
    check(delta.matched == 1 && delta.scanned == 3 &&
              delta.changed == std::vector{db.read(C, 3).version},
          "exact delta outside a matched quadrant");
    auto same = db.compareContent(west, 2, 3);
    check(same.scanned == 0 && same.matched == 1 && same.changed.empty(),
          "skip all unchanged rows");
    auto none = db.compareContent(area, 1, 2);
    check(none.matched == 0 && none.scanned == 3 &&
              none.changed == std::vector{db.read(B, 2).version},
          "unindexed comparison uses exact ledger");
    reject([&] { db.compareContent(area, 3, 2); }, "reversed snapshots");
    verify(area, 2);
    verify(area, 3);
    verify({{-3, 0}, {4, 4}}, 3);
    publish(3, A, {});
    check(db.indexRegion(west, 4) == emptyWest && db.scan(A, A, 4).front().generation == 2,
          "matching empty digest does not erase tombstone generation");
    publish(4, A, {pageA});
    check(db.indexRegion(west, 5) == parent && db.scan(A, A, 5).front().generation == 3,
          "restored bytes cannot authorize a stale generation");
    check(db.compareContent(area, 3, 4).changed == std::vector{db.read(A, 4).version},
          "content delta contains a deletion");
    check(db.compareContent(area, 0, 4).changed.size() == 2 &&
              db.compareContent(area, 3, 5).changed.empty(),
          "absent and deleted pages are empty for content comparisons");
    auto rows = db.scan(west.min, west.max, 5);
    Level other = level;
    ++other.world;
    check(Summarize(other, west, rows) != parent, "summary is Level-specific");
    rows.push_back(rows[0]);
    reject([&] { Summarize(level, west, rows); }, "duplicate version in region");
    reject([&] { db.indexRegion({{-1, 0}, {0, 1}}, 3); }, "misaligned negative corner");
    reject([&] { db.indexRegion({{-4, 0}, {-2, 2}}, 3); }, "not a power of two");
    reject([&] { db.indexRegion({{0, 0}, {1, 2}}, 3); }, "not square");
    reject([&] { db.indexRegion(west, 6); }, "unknown snapshot");
    reject([&] { db.coverage({{INT64_MIN, 0}, {INT64_MAX, 0}}, 0); }, "overflow coordinates");
    constexpr int64_t side = int64_t(1) << 58;
    const Region outer{{-side, -side}, {-1, -1}};
    check(db.indexRegion(outer, 5).digest.size() == 64, "sparse empty quadrant at negative limit");
    ValidateCoverage({{-side, -side}, {side - 1, side - 1}},
                     db.coverage({{-side, -side}, {side - 1, side - 1}}, 5));
    auto bad = partial;
    bad.unindexed.pop_back();
    reject([&] { ValidateCoverage(area, bad); }, "missing unindexed remainder");
    bad = partial;
    bad.covered.push_back(sub);
    reject([&] { ValidateCoverage(area, bad); }, "overlap at different depths");
    bad = partial;
    bad.covered[0].format++;
    reject([&] { ValidateCoverage(area, bad); }, "unknown format");
    {
        SQLite::Database dbFile(path, SQLite::OPEN_READWRITE);
        dbFile.exec(
            "UPDATE summaries SET digest=lower(hex(zeroblob(32))) WHERE revision=2 AND x=-4");
    }
    check(db.coverage(west, 2).covered == std::vector{sub},
          "corrupt ancestor falls back to child plus exact regions");
    verify(area, 2);
    check(db.indexRegion(west, 2) == parent && db.head() == 5,
          "index repair never publishes a page");
}

void format() {
    Node child = root(4, 7257, "child");
    child.parent = id(3);
    auto n = root(3, -.25, "pine \xc3\xa9");
    Page page{n, child};
    auto raw = EncodePage(level, A, page);
    check(raw.find("\\u00e9") != raw.npos && raw.back() == '\n',
          "ASCII interchange with Unicode names");
    n.position[1] = -0.;
    check(EncodePage(level, A, {child, n}) == raw, "canonical order and signed zero");
    check(DecodePage(level, A, raw) == page, "descendant inherits root ownership");
    check(RootScope(level, n) == A && RootScope(level, root(8, 8192, "east")) == C,
          "negative and positive boundaries");
    reject([&] { DecodePage(level, B, raw); }, "foreign page");
    reject([&] { DecodePage(level, A, raw.substr(0, raw.size() - 1)); }, "truncation");
    reject([&] { DecodePage(level, A, "{}\n" + raw.substr(raw.find('\n') + 1)); }, "bad header");
    reject([&] { EncodePage(level, A, {child}); }, "unresolved parent");
    reject([&] { EncodePage(level, A, {n, n}); }, "duplicate ids");
    n.parent = child.id;
    reject([&] { EncodePage(level, A, {n, child}); }, "parent cycle");
    n.parent.clear();
    n.position[0] = std::numeric_limits<double>::quiet_NaN();
    reject([&] { EncodePage(level, A, {n}); }, "NaN");
}
void history(const std::string& path) {
    auto author = id(33);
    auto page = root(2, 0, "ash");
    Ledger db(path, level);
    check(db.head() == 0 && db.read(B, 0).version.generation == 0, "never created");
    reject([&] { db.scan(C, A, 0); }, "reversed region");
    reject([&] { db.read(B, 1); }, "future snapshot");
    for (int i = 1; i <= 5; ++i) {
        auto v = db.read(B, i - 1).version;
        auto desired = Page{page};
        if (i == 2)
            desired.front().name = "oak";
        if (i == 4)
            desired.clear();
        Change c{level, author, id(i), "record", {{v, i - 1, desired}}, {}};
        check(db.prepare(c).status == Status::Ready && db.head() == i - 1 &&
                  !db.lookup(author, id(i)),
              "prepare is read-only");
        const auto result = db.submit(c);
        check(result.revision == i && result.status == Status::Published &&
                  result.versions.size() == 1,
              "publication");
        check(db.submit(c).revision == i && db.head() == i, "retry");
        c.description = "different";
        reject([&] { db.submit(c); }, "receipt reuse");
    }
    const auto now = db.read(B, 5);
    check(now.version.generation == 5 && now.version.digest.size() == 64,
          "generation advanced through recreation");
    check(db.read(B, 1).version.digest == now.version.digest &&
              db.read(B, 3).version.digest == now.version.digest,
          "restored digest");
    check(db.read(B, 2).nodes[0].name == "oak" && db.read(B, 4).nodes.empty(), "historical reads");
    auto dead = db.scan(A, D, 4);
    check(dead.size() == 1 && dead[0].generation == 4 && dead[0].digest.empty(),
          "exact tombstones");
    check(db.scan(A, D, 0).empty() && db.history(1, 5).size() == 4,
          "empty pin and bounded history");
    Change repeat{level, author, id(6), "same", {{db.read(B, 0).version, 0, now.nodes}}, {}};
    check(db.submit(repeat).status == Status::Unchanged && db.head() == 5, "convergent no-op");
    repeat.attempt = id(7);
    repeat.guards = {db.read(B, 3).version};
    check(db.submit(repeat).status == Status::Blocked && db.head() == 5, "strict history guard");
    repeat.attempt = id(8);
    repeat.edits[0].before = now.version;
    reject([&] { db.submit(repeat); }, "forged historical base");
    reject([&] { Ledger other(path, Level{level.project, id(999), level.world}); }, "wrong Level");
    reject([&] { Workspace other(path, level, author); }, "wrong database role");
    reject([&] { Ledger other(path, Level{level.project, level.level, 1}); },
           "wrong project mapping");
}
void positionEdits(const std::string& path, const std::string& local) {
    Ledger db(path, level);
    Workspace ws(local, level, id(51));
    auto tree = root(8, -.25, "tree"), branch = root(4, 3., "branch"), leaf = root(2, 1., "leaf"),
         rock = root(90, -1., "rock");
    branch.parent = tree.id;
    leaf.parent = branch.id;
    ws.sync(db, {A, B, C}, 0);
    ws.edit({{A, {tree, leaf, branch, rock}}});
    auto stale = *ws.read(A);
    check(ws.setPosition(stale, leaf.id, {8192., 2., 0.}) == A, "child uses local space");
    auto west = *ws.read(A);
    check(west.working.front().position[0] == 8192., "child saved");
    reject([&] { ws.setPosition(stale, tree.id, {2., 0., 0.}); }, "stale review did not move root");
    reject([&] { ws.setPosition(west, tree.id, {16384., 0., 0.}); }, "cold destination");
    reject([&] { ws.setPosition(west, id(999), {0., 0., 0.}); }, "unknown placement");
    reject([&] { ws.setPosition(west, tree.id, {0., NAN, 0.}); }, "invalid height");
    check(ws.read(A)->working == west.working && ws.read(B)->working.empty(), "no partial edits");
    check(ws.setPosition(west, tree.id, {0., 0., 0.}) == B && ws.read(A)->working == Page{rock} &&
              ws.read(B)->working.size() == 3 && ws.read(B)->working.front().position[0] == 8192.,
          "descendants with lower IDs move together and retain locals");
    auto review = ws.reviewGroup(B);
    check(review.size() == 2 && review[0].version.scope == A && review[1].version.scope == B &&
              review[0].beforeCount == 0 && review[1].afterCount == 3 && review[1].changed,
          "review includes all affected pages in key order");
    check(ws.linkedPages(B) == std::vector{A, B}, "keys match reviewed group");
    reject([&] { ws.linkedPages(D); }, "cannot review uncached keys");
    Workspace other(local, level, id(51));
    other.setPosition(*other.read(A), rock.id, {-5., 0., 0.});
    reject([&] { ws.freeze(id(80), "Stale", {A, B}, {}, review); }, "remote writer on linked page");
    check(ws.pending().empty() && ws.undo(), "stale group left no partial commit");
    auto mid = *ws.read(B);
    check(ws.setPosition(mid, tree.id, {8192., 0., 0.}) == C && ws.reviewGroup(A).size() == 3 &&
              ws.reviewGroup(C).size() == 3,
          "transitive move");
    check(ws.undo() && ws.reviewGroup(B).size() == 2 && ws.reviewGroup(C).size() == 1,
          "undone moves do not link commits");
    check(ws.redo(), "redo complete move");
    auto finalPages = ws.reviewGroup(C);
    reject([&] { ws.freeze(id(80), "Split", {B, C}); }, "linked pages must commit together");
    ws.freeze(id(80), "Plant", {A, B, C}, {}, finalPages);
    check(ws.submit(db, id(80)).published() && db.read(A, 1).nodes == Page{rock} &&
              db.read(B, 1).nodes.empty() && db.read(C, 1).nodes.size() == 3,
          "one publication with a single subtree owner");
}
void move(const std::string& path, const std::string& local) {
    const auto who = id(31);
    auto n = root(2, -.01, "west"), child = root(3, 10, "branch");
    child.parent = n.id;
    Workspace ws(local, level, who);
    {
        Ledger db(path, level);
        ws.sync(db, {A, B}, 0);
        auto prior = ws.read(A)->review();
        ws.edit({{A, {n, child}}});
        check(ws.changedPages() == std::vector<Scope>{A}, "working page in sparse index");
        check(ws.canUndo() && !ws.canRedo(), "workspace undo available");
        reject([&] { ws.freeze(id(1), "Stale read", {A}, {}, {&prior, 1}); },
               "stale review rejected");
        auto reviewed = ws.read(A)->review();
        ws.freeze(id(1), "Plant a tree", {A}, {}, {&reviewed, 1});
        check(!ws.canUndo() && !ws.canRedo(), "commit checkpoint");
        check(ws.submit(db, id(1)).published(), "initial tree");
        check(ws.changedPages().empty(), "ack clears dirty index");
    }
    check(!ws.read(D), "cold pages absent");
    reject([&] { ws.edit({{A, {}}, {D, {}}}); }, "cold offline write");
    check(ws.read(A)->working.size() == 2, "partial operation rolled back");
    n.position[0] = 0;
    ws.edit({{A, {}}, {B, {n, child}}});
    check(ws.changedPages() == std::vector<Scope>{A, B}, "both sides of move indexed");
    {
        SQLite::Database store(local, SQLite::OPEN_READWRITE);
        auto original =
            store.execAndGet("SELECT prior FROM action_pages WHERE x=0 AND z=0").getString();
        store.exec("UPDATE action_pages SET prior='broken' WHERE x=0 AND z=0");
        reject([&] { ws.undo(); }, "damaged last page of history");
        check(ws.canUndo() && !ws.canRedo() && ws.read(A)->working.empty() &&
                  ws.read(B)->working.size() == 2,
              "undo rollback preserves both endpoints");
        SQLite::Statement restore(store, "UPDATE action_pages SET prior=? WHERE x=0 AND z=0");
        restore.bind(1, original);
        restore.exec();
    }
    check(ws.undo() && ws.changedPages().empty() && ws.read(A)->working.size() == 2 &&
              ws.read(B)->working.empty(),
          "group undo");
    {
        Workspace offline(local, level, who);
        check(offline.canRedo() && offline.redo() && offline.read(A)->working.empty() &&
                  offline.read(B)->working.size() == 2,
              "redo after restart");
        reject([&] { offline.freeze(id(2), "Split", {B}); }, "never split a move");
        offline.freeze(id(2), "Move across origin", {A, B});
    }
    Ledger db(path, level);
    check(db.head() == 1 && ws.pending().size() == 1, "no publication on reconnect");
    const auto c = ws.frozen(id(2));
    auto duplicate = c;
    duplicate.attempt = id(4);
    duplicate.edits.erase(duplicate.edits.begin());
    check(db.submit(duplicate).status == Status::Blocked, "cross-page duplicate");
    // Inject a fault between removal of old ownership and the new insert.
    {
        SQLite::Database fault(path, SQLite::OPEN_READWRITE);
        fault.exec("CREATE TRIGGER interrupt BEFORE INSERT ON owners BEGIN SELECT "
                   "RAISE(ABORT,'power loss'); END;");
        reject([&] { ws.submit(db, id(2)); }, "injected fault ignored");
        fault.exec("DROP TRIGGER interrupt;");
    }
    check(db.head() == 1 && !db.lookup(who, id(2)) && db.read(A, 1).nodes.size() == 2 &&
              db.read(B, 1).nodes.empty(),
          "rollback before receipt");
    auto initial = db.submit(c);
    // Drop the reply. A newer edit must survive receipt recovery.
    n.name = "new local name";
    ws.edit({{B, {n, child}}});
    auto replay = ws.submit(db, id(2));
    check(initial.revision == 2 && replay.revision == 2 &&
              db.history(1, 2).front().versions.size() == 2,
          "one durable move");
    check(ws.read(B)->dirty() && ws.read(B)->working[0].name == n.name && ws.pending().empty(),
          "ack preserves successor");
    check(db.read(A, 2).nodes.empty() && db.read(B, 2).nodes.size() == 2 &&
              db.read(A, 1).nodes.size() == 2 && db.read(B, 1).nodes.empty(),
          "both snapshots self-consistent");
    check(ws.undo() && !ws.read(B)->dirty() && ws.redo(), "successor undo survives ack");
    ws.sync(db, {B}, 2);
    check(ws.incoming(B).has_value() && ws.read(B)->dirty(), "selective sync retains dirty edits");
    reject([&] { ws.sync(db, {A}, 1); }, "no implicit rewind");
}
void defer(const std::string& path, const std::string& alice, const std::string& bob) {
    Ledger db(path, level);
    Workspace a(alice, level, id(11));
    a.sync(db, {A, B, C, D}, 0);
    {
        Workspace b(bob, level, id(12));
        b.sync(db, {A, B, C, D}, 0);
        a.edit({{A, {root(1, -1, "Ana")}}, {B, {root(2, 1, "Ana")}}});
        a.freeze(id(1), "Ana AB", {A, B});
        b.edit({{B, {root(2, 1, "Ben")}}, {C, {root(3, 8500, "Ben")}}});
        b.freeze(id(1), "Ben BC", {B, C});
        b.edit({{B, {root(2, 1, "Successor")}}});
        check(a.submit(db, id(1)).published(), "first writer");
        b.sync(db, {B}, 1);
        reject([&] { b.sync(db, {B}, 0); }, "cannot rewind a pending incoming snapshot");
        check(b.incoming(B)->working[0].name == "Ana" && b.read(B)->working[0].name == "Successor",
              "incoming comparison");
        auto reply = b.submit(db, id(1));
        check(reply.status == Status::Blocked && reply.issues.size() == 1 &&
                  db.read(C, 1).version.generation == 0,
              "blocked group is atomic");
    }
    Workspace b(bob, level, id(12));
    auto issues = b.conflicts(id(1));
    check(issues.size() == 2 && issues[0].base.nodes.empty() && issues[0].frozen[0].name == "Ben" &&
              issues[0].incoming.nodes[0].name == "Ana" && issues[0].working[0].name == "Successor",
          "deferred review survives restart");
    check(b.comparison(id(1)).pages == 2 && !b.comparison(id(1)).incomplete &&
              b.conflict(id(1), B).working[0].name == "Successor",
          "single page review after restart");
    reject([&] { b.conflict(id(1), D); }, "page outside comparison");
    {
        SQLite::Database store(bob, SQLite::OPEN_READWRITE);
        store.exec("UPDATE review_pages SET incoming='bad' WHERE seq=1");
        reject([&] { b.resolve(id(1), Resolution::TakeIncoming); }, "damaged last comparison");
        check(b.read(B)->working[0].name == "Successor" && b.read(B)->snapshot == 0 &&
                  b.read(C)->working[0].name == "Ben" && b.pending() == std::vector{id(1)},
              "whole resolution rolled back on damaged last page");
        store.exec("UPDATE review_pages SET incoming='' WHERE seq=1");
    }
    b.edit({{D, {root(4, 16500, "Independent")}}});
    b.freeze(id(2), "Ben D", {D});
    check(b.submit(db, id(2)).revision == 2 && b.pending().size() == 1, "publish unrelated work");
    a.edit({{B, {root(2, 1, "newer")}}});
    a.freeze(id(2), "Ana B again", {B});
    a.submit(db, id(2));
    b.resolve(id(1), Resolution::KeepLocal);
    b.freeze(id(3), "Ben after review", {B, C});
    check(b.submit(db, id(3)).status == Status::Blocked && db.head() == 3,
          "race against reviewed version");
    reject([&] { b.resolve(id(3), Resolution::Manual, {{B, {}}}); }, "partial resolution");
    b.resolve(
        id(3), Resolution::Manual, {{B, {root(2, 1, "merged")}}, {C, {root(3, 8500, "Ben")}}});
    b.freeze(id(4), "merge", {B, C});
    check(b.submit(db, id(4)).revision == 4 && db.read(B, 4).nodes[0].name == "merged",
          "resubmit review");
    check(b.submit(db, id(1)).status == Status::Blocked && b.pending().empty() &&
              !b.read(B)->dirty(),
          "old retry cannot overwrite current workspace");
    a.edit({{B, {root(2, 1, "discard me")}}});
    a.freeze(id(3), "pending", {B});
    check(!a.submit(db, id(3)).published(), "take theirs setup");
    a.resolve(id(3), Resolution::TakeIncoming);
    check(!a.read(B)->dirty() && a.read(B)->working[0].name == "merged" &&
              a.conflicts(id(3)).size() == 1,
          "take incoming retains comparison");
}
void mergeFields(const std::string& path, const std::string& alice, const std::string& bob) {
    Ledger db(path, level);
    Workspace a(alice, level, id(41));
    Workspace b(bob, level, id(42));
    a.sync(db, {A, B}, 0);
    auto oak = root(1, -3, "Oak");
    auto leaf = root(2, 4, "Leaves");
    leaf.parent = oak.id;
    a.edit({{A, {oak, leaf}}});
    a.freeze(id(1), "Forest", {A});
    check(a.submit(db, id(1)).revision == 1, "merge baseline");
    b.sync(db, {A, B}, 1);

    b.setPosition(*b.read(A), oak.id, {6, 8, 0});
    b.freeze(id(2), "Move whole tree", {A, B});
    b.setPosition(*b.read(B), oak.id, {7, 8, 0});
    oak.name = "Winter oak";
    leaf.asset = id(35);
    a.edit({{A, {oak, leaf}}});
    a.freeze(id(2), "Rename and replace foliage", {A});
    check(a.submit(db, id(2)).revision == 2 && !b.submit(db, id(2)).published(),
          "competing placement pages");
    auto rows = b.conflicts(id(2));
    const auto plan = ReviewMerge(level, rows);
    check(plan.ready() && plan.edits.size() == 2 && plan.edits[0].nodes.empty() &&
              plan.edits[1].nodes[0].name == oak.name && plan.edits[1].nodes[0].position[0] == 7 &&
              plan.edits[1].nodes[1].asset == leaf.asset,
          "combine rename, move, successor and child asset by stable IDs");
    check(db.head() == 2 && b.pending().size() == 1, "preview has no side effects");
    b.setPosition(*b.read(B), oak.id, {20, 8, 0});
    reject([&] { b.resolve(id(2), Resolution::Merge); }, "stale working copy prevents merge");
    check(b.read(B)->working[0].position[0] == 20 && b.pending().size() == 1 && b.undo(),
          "failed merge leaves newer work intact");
    b.resolve(id(2), Resolution::Merge);
    check(b.read(A)->working.empty() && b.read(B)->working == plan.edits[1].nodes &&
              b.conflicts(id(2)).size() == 2 && b.pending().empty(),
          "merge and preserve review");
    check(b.undo() && b.read(B)->working.empty() && b.read(A)->working[0].name == oak.name &&
              b.redo() && b.reviewGroup(B).size() == 2,
          "undo and redo complete merge against incoming");
    reject([&] { b.freeze(id(5), "half a tree", {B}); }, "merged ownership cannot be split");
    b.freeze(id(3), "Merge", {A, B});
    check(b.submit(db, id(3)).revision == 3 && db.read(B, 3).nodes == plan.edits[1].nodes,
          "new attempt after merge");

    auto diverge = rows;
    diverge.front().incoming.nodes[0].scale[1] = 2;
    auto bad = ReviewMerge(level, diverge);
    check(!bad.ready() && bad.node == oak.id && bad.reason.find("transform") != std::string::npos,
          "parent, translation, scale and rotation form one property");
    diverge = rows;
    diverge.back().working[0].name = "Poplar";
    check(ReviewMerge(level, diverge).reason == "Different names", "divergent edits of one field");
    diverge = rows;
    diverge.front().incoming.nodes.clear();
    check(ReviewMerge(level, diverge).reason == "Delete versus edit", "delete versus move");
    diverge = rows;
    diverge.front().working.push_back(oak);
    check(ReviewMerge(level, diverge).reason == "Duplicate owner", "ambiguous ownership");
    auto one = root(3, 5, "A");
    auto two = root(4, 6, "B");
    auto local = one, incoming = two;
    local.parent = two.id;
    incoming.parent = one.id;
    Conflict cycle{{Version{B}, {one, two}}, {}, {Version{B}, {one, incoming}}, {local, two}};
    check(ReviewMerge(level, std::span(&cycle, 1)).reason.find("Cycle") != std::string::npos,
          "two valid hierarchies can combine into a cycle");
    cycle.incoming.nodes = {local, two};
    check(ReviewMerge(level, std::span(&cycle, 1)).ready(), "coalesce identical edits");
}
void lightMode(const std::string& path, const std::string& client) {
    auto tree = root(10, -5, "Pine");
    auto renamed = tree;
    renamed.name = "Spruce";
    auto moved = tree;
    moved.position[0] = -9;
    Workspace ws(client, level, id(10));
    {
        Ledger db(path, level);
        check(db.submit({level, id(9), id(1), "Plant pine", {{{A}, 0, {tree}}}, {}}).published(),
              "seed light review");
        ws.sync(db, {A, B}, 1);
        auto grant = db.reserve({id(9), id(2), "Rename pine", {A}, false, 60});
        auto peer = db.reserve({id(10), id(2), "Move pine", {A}, false, 60});
        check(grant.granted && peer.granted, "light intents coexist");
        ws.edit({{A, {moved}}});
        reject([&] { ws.freeze(id(1), "   ", {A}, {}, {}, true); }, "light goal required");
        auto move = ws.freeze(id(1), "Move pine", {A}, {}, {}, true);
        check(ws.frozen(id(1)) == move && move.light, "light survives local commit");
        auto base = move.edits.front().before;
        check(
            db.submit({level, id(9), id(3), "Rename pine", {{base, 1, {renamed}}}, {}}).published(),
            "concurrent rename");
        check(db.prepare(move).status == Status::Ready && db.head() == 2 &&
                  db.shelves(id(10)).empty(),
              "preflight has no side effects");
        // Simulate a lost acknowledgment. The client must fetch the merged
        // bytes at revision 3 even when another publisher has already moved on.
        auto published = db.submit(move);
        auto combined = moved;
        combined.name = renamed.name;
        check(published.revision == 3 && db.read(A, 3).nodes == Page{combined},
              "disjoint fields merge at submit");
        auto switched = move;
        switched.light = false;
        reject([&] { db.submit(switched); }, "mode is part of request identity");
        auto rival = combined;
        rival.position[0] = -15;
        check(db.submit(
                    {level, id(9), id(4), "Align road", {{published.versions[0], 3, {rival}}}, {}})
                  .published(),
              "publish after lost reply");
        check(ws.submit(db, id(1)).revision == 3 && ws.read(A)->working == Page{combined} &&
                  !ws.read(A)->dirty() && ws.pending().empty(),
              "retry adopts pinned merged state");

        auto ours = combined;
        ours.position[0] = -27;
        ws.edit({{A, {ours}}, {B, {root(11, 5, "Bench")}}});
        const auto clash = ws.freeze(id(2), "Clear footpath", {A, B}, {}, {}, true);
        check(db.prepare(clash).status == Status::Blocked && db.shelves(id(10)).empty(),
              "blocked prepare does not publish or shelve");
        const auto result = ws.submit(db, id(2));
        check(result.status == Status::Blocked && result.revision == 4 &&
                  result.issues.at(0).reason.find(tree.id) != std::string::npos &&
                  db.read(B, 4).nodes.empty() && db.shelf(id(10), id(2)) == clash,
              "keep both pages without partially publishing a group");
        db.authorize(id(10), ws.credential());
        db.authorize(id(11), std::string(64, 'b'));
        reject([&] { db.shelfConflict(id(11), id(10), id(2)); }, "conflict private by default");
        db.shareShelf(id(10), id(2), id(11), true);
    }
    Ledger db(path, level);
    check(db.shelfConflict(id(11), id(10), id(2)).revision == 4 &&
              db.shelf(id(11), id(2), id(10)).description == "Clear footpath" &&
              db.history(3, 4).front().description == "Align road",
          "agent sees both goals after restart");
    db.shareShelf(id(10), id(2), id(11), false);
    reject([&] { db.shelfConflict(id(11), id(10), id(2)); }, "revoked access");
    check(ws.submit(db, id(2)).revision == 4 && db.shelves(id(10)).size() == 1, "idempotent shelf");
    ws.resolve(id(2), Resolution::TakeIncoming);

    // Independent successor edits stay reviewable if the submitted change
    // itself was merged. The receipt is still terminal and must never replay.
    auto base = db.read(A, 4);
    auto local = base.nodes.front();
    local.name = "Courtyard";
    ws.edit({{A, {local}}});
    ws.freeze(id(3), "Rename", {A}, {}, {}, true);
    local.asset = id(44);
    ws.edit({{A, {local}}});
    auto rival = base.nodes.front();
    rival.position[0] = -19;
    db.submit({level, id(9), id(5), "Nudge", {{base.version, 4, {rival}}}, {}});
    check(ws.submit(db, id(3)).revision == 6 && ws.read(A)->working == Page{local} &&
              ws.pending().size() == 1 && ws.conflicts(id(3)).size() == 1,
          "no successor lost to auto-merge");
    ws.resolve(id(3), Resolution::Merge);
    check(ws.read(A)->working[0].asset == id(44) && ws.read(A)->working[0].position[0] == -19 &&
              ws.undo() && !ws.read(A)->dirty() && ws.redo(),
          "reconciled successor is undoable");
    auto locked = db.reserve({id(12), id(1), "Exclusive", {A}, true, 60});
    check(locked.granted, "exclusive still available");
    auto c = ws.freeze(id(4), "Replace", {A}, {}, {}, true);
    check(ws.submit(db, id(4)).status == Status::Blocked && db.shelf(id(10), id(4)) == c,
          "exclusive blocks light, preserving both versions");
    db.release(id(12), {{A, locked.leases.at(0).fence}});
    c.attempt = id(5);
    c.edits[0].fence = locked.leases.at(0).fence;
    check(db.prepare(c).status == Status::Blocked, "stale fence remains a conflict");
    c.edits[0].fence = 0;
    c.guards = {base.version};
    check(db.prepare(c).status == Status::Blocked, "light cannot drop read guards");
}
void lightRecreate(const std::string& path) {
    Ledger db(path, level);
    const auto tree = root(10, -5, "Pine");
    const auto start = db.submit({level, id(1), id(1), "Plant", {{{A}, 0, {tree}}}, {}});
    auto moved = tree;
    moved.position[0] = -9;
    const Change change{level, id(2), id(2), "Move", {{start.versions[0], 1, {moved}}}, {}, true};
    auto removed = db.submit({level, id(1), id(2), "Clear", {{start.versions[0], 1, {}}}, {}});
    auto replacement = tree;
    replacement.name = "Spruce";
    db.submit({level, id(1), id(3), "Replant", {{removed.versions[0], 2, {replacement}}}, {}});
    auto result = db.submit(change);
    check(result.status == Status::Blocked && db.read(A, 3).nodes == Page{replacement} &&
              db.shelf(id(2), id(2)) == change,
          "do not auto-move a replacement after a deletion");
}
void lightWriters(const std::string& path) {
    Ledger db(path, level);
    constexpr int count = 8;
    std::barrier gate(count);
    std::vector<std::future<Receipt>> jobs;
    for (int i = 0; i < count; ++i) {
        jobs.push_back(std::async(std::launch::async, [&, i] {
            gate.arrive_and_wait();
            Ledger connection(path, level);
            const Change write{level,
                               id(100 + i),
                               id(1),
                               "plant",
                               {{{B}, 0, {root(100 + i, 1 + i, "Pine")}}},
                               {},
                               true};
            return connection.submit(write);
        }));
    }
    for (auto& job : jobs)
        check(job.get().published(), "concurrent additions from the same base");
    check(db.head() == count && db.read(B, count).nodes.size() == count,
          "all eight independent additions retained");
}
void retry(const std::string& path) {
    Ledger db(path, level);
    std::barrier gate(2);
    Change c{level, id(11), id(20), "race", {{Version{B, 0, 0, {}}, 0, {root(1, 1, "new")}}}, {}};
    auto send = [&] {
        Ledger client(path, level);
        gate.arrive_and_wait();
        return client.submit(c);
    };
    auto r = std::async(std::launch::async, send);
    auto s = send();
    check(s.revision == 1 && r.get().revision == 1 && db.head() == 1,
          "two concurrent retries yield one receipt");
    SQLite::Database corrupt(path, SQLite::OPEN_READWRITE);
    corrupt.exec("UPDATE objects SET payload='bad'");
    reject([&] { db.read(B, 1); }, "read verifies content");
}
void mixedShelf(const std::string& path, const std::string& local) {
    const auto owner = id(11);
    Ledger db(path, level);
    Workspace recipient(local, level, owner);
    const auto a = root(51, -50, "oak");
    const auto b = root(52, 50, "stone");
    const auto c = root(53, 8195, "fir");
    const auto one = db.submit({level, owner, id(1), "West", {{{A}, 0, {a}}}, {}});
    const auto two = db.submit({level, owner, id(2), "East", {{{B}, 1, {b}}, {{C}, 1, {c}}}, {}});
    check(one.published() && two.published(), "publish shelf bases independently");
    // Interleave base revisions and a hot page. Only two historical pages
    // are cold. Force them into separate ranges with a one-page budget.
    Change shelf{
        level,
        owner,
        id(3),
        "Clearing",
        {{two.versions.at(0), 2, {}}, {one.versions.at(0), 1, {}}, {two.versions.at(1), 2, {}}},
        {}};
    db.shelve(shelf);
    const uint32_t budget =
        uint32_t(std::max(EncodePage(level, A, {a}).size(), EncodePage(level, B, {b}).size()));
    recipient.sync(db, {C}, 2);
    reject([&] { recipient.applyShelf(db, owner, id(3), &shelf, budget - 1); },
           "historical page does not fit");
    check(recipient.pages() == std::vector{C} && !recipient.canUndo(), "no partial fetch");
    recipient.edit({{C, {}}});
    reject([&] { recipient.applyShelf(db, owner, id(3), &shelf, budget); }, "last hot page dirty");
    check(recipient.pages() == std::vector{C} && recipient.undo() && !recipient.canUndo(),
          "late conflict rolls back both cold pages and undo");
    recipient.applyShelf(db, owner, id(3), &shelf, budget);
    check(recipient.read(A)->snapshot == 1 && recipient.read(B)->snapshot == 2 &&
              recipient.changedPages() == std::vector{A, B, C} && !recipient.canRedo(),
          "pin the exact bases and replace prior redo only on success");
    check(recipient.undo() && recipient.changedPages().empty() && !recipient.canUndo() &&
              recipient.read(A)->working == Page{a} && recipient.read(B)->working == Page{b} &&
              recipient.read(C)->working == Page{c},
          "one undo restores three pages");
    check(recipient.redo() && recipient.changedPages() == std::vector{A, B, C} && db.head() == 2,
          "redo does not publish");
}
void sharing(const std::string& path, const std::string& recipientPath) {
    auto owner = id(1), viewer = id(2), stranger = id(3);
    Ledger ledger(path, level);
    Workspace recipient(recipientPath, level, viewer);
    ledger.authorize(owner, std::string(64, 'a'));
    ledger.authorize(viewer, recipient.credential());
    ledger.authorize(stranger, std::string(64, 'b'));
    auto oak = root(21, -60, "oak");
    auto pine = root(22, 3, "pine");
    auto seed =
        ledger.submit({level, owner, id(30), "Plant", {{{A}, 0, {oak}}, {{B}, 0, {pine}}}, {}});
    check(seed.published(), "seed two shelf bases");
    auto other = oak;
    other.name = "larch";
    auto change = Change{level,
                         owner,
                         id(31),
                         "group",
                         {{seed.versions[0], 1, {other}}, {seed.versions[1], 1, {}}},
                         {}};
    const auto reserved = ledger.reserve({owner, id(29), "Test transfer", {A}, true, 120});
    check(reserved.granted, "originating exclusive lease");
    change.edits.front().fence = reserved.leases.front().fence;
    ledger.shelve(change);
    reject([&] { ledger.shelf(viewer, id(31), owner); }, "unshared shelf");
    reject([&] { ledger.shareShelf(stranger, id(31), viewer, true); }, "wrong shelf owner");
    reject([&] { ledger.shareShelf(owner, id(31), id(99), true); }, "recipient not enrolled");
    ledger.shareShelf(owner, id(31), viewer, true);
    ledger.shareShelf(owner, id(31), viewer, true);
    ledger.authorize(viewer, recipient.credential());
    check(ledger.shelf(viewer, id(31), owner).description == "group", "shared immutable proposal");
    reject([&] { recipient.applyShelf(ledger, owner, id(32)); }, "no grant on another attempt");
    reject([&] { ledger.shelf(stranger, id(31), owner); }, "grant limited to recipient");
    ledger.shareShelf(owner, id(31), viewer, false);
    reject([&] { recipient.applyShelf(ledger, owner, id(31)); }, "revocation blocks apply");
    check(recipient.pages().empty(), "no work after revoked shelf");
    ledger.shareShelf(owner, id(31), viewer, true);
    ShelfLink grant{owner, id(31), viewer};
    check(ledger.shelves(viewer) == std::vector{grant} && ledger.shelves(stranger).empty() &&
              ledger.shelves(owner) == std::vector<ShelfLink>{{owner, id(31), {}}, grant} &&
              ledger.shelves(owner, {owner, id(31), {}}) == std::vector{grant} &&
              ledger.shelves(viewer, grant).empty(),
          "only own and granted shelf keys");
    reject([&] { ledger.shelves(stranger, grant); }, "foreign continuation");
    auto stale = change;
    stale.edits.front().desired.clear();
    reject([&] { recipient.applyShelf(ledger, owner, id(31), &stale); }, "stale review");
    check(recipient.pages().empty(), "mismatched review did not hydrate workspace");
    recipient.applyShelf(ledger, owner, id(31), &change);
    check(recipient.read(A)->working == Page{other} && recipient.read(B)->working.empty() &&
              recipient.pending().empty() && ledger.head() == 1,
          "apply cold shelf without publication");
    reject([&] { recipient.applyShelf(ledger, owner, id(31)); }, "dirty recipient");
    check(recipient.undo() && recipient.read(A)->working == Page{oak} &&
              recipient.read(B)->working == Page{pine} && !recipient.canUndo(),
          "restore both historical bases in one undo");
    check(recipient.redo() && recipient.read(B)->working.empty(), "redo shelf");
    auto c = recipient.freeze(id(32), "Adopt proposal", {A, B});
    check(c.workspace == viewer && c.edits[0].fence == 0 && c.attempt != change.attempt,
          "recipient gets independent attempt");
    reject([&] { recipient.applyShelf(ledger, owner, id(31)); }, "pending recipient");
    check(ledger.prepare(c).status == Status::Blocked, "recipient cannot use author's reservation");
    ledger.release(owner, {{A, change.edits.front().fence}});
    check(recipient.submit(ledger, id(32)).published() && ledger.head() == 2,
          "publish independently");
    reject([&] { recipient.applyShelf(ledger, owner, id(31)); }, "shelf must not rewind");
    ledger.deauthorize(viewer);
    ledger.authorize(viewer, recipient.credential());
    reject([&] { ledger.shelf(viewer, id(31), owner); }, "access removal clears grants");
    ledger.shareShelf(owner, id(31), viewer, true);
    ledger.authorize(owner, std::string(64, 'c'));
    reject([&] { ledger.shelf(viewer, id(31), owner); }, "rotated registration clears grants");
    check(ledger.shelf(owner, id(31)).workspace == owner, "owner keeps original shelf");
    change.guards = {{C}};
    change.attempt = id(34);
    ledger.shelve(change);
    ledger.shareShelf(owner, change.attempt, viewer, true);
    reject([&] { recipient.applyShelf(ledger, owner, id(34)); },
           "never silently discard read guards");
    for (int i = 0; i < 256; ++i) {
        ledger.authorize(id(700 + i), std::string(64, 'd'));
        ledger.shareShelf(owner, id(31), id(700 + i), true);
    }
    const auto first = ledger.shelves(owner);
    const auto rest = ledger.shelves(owner, first.back());
    check(first.size() == ShelfListLimit && rest.size() == 3 && first.back() < rest.front() &&
              first.front() == ShelfLink{owner, id(31), {}} && rest.front().recipient == id(955) &&
              rest.back() == ShelfLink{owner, id(34), viewer},
          "bounded shelf listing across grants");
    check(ledger.shelves(id(702)) == std::vector<ShelfLink>{{owner, id(31), id(702)}},
          "no disclosure of other recipients");
}

void reservations(const std::string& path) {
    auto alice = id(51), bob = id(52);
    Ledger db(path, level);
    auto advisory = db.reserve({alice, id(1), "walkthrough", {B}, false, 30});
    auto exclusive = db.reserve({bob, id(1), "tree stamps", {B}, true, 60});
    check(advisory.granted && exclusive.granted && db.leases(A, D).size() == 2,
          "advisory and exclusive coexist");
    const auto token = exclusive.leases.front().fence;
    auto contended = db.reserve({id(53), id(1), "terrain", {A, B}, true, 15});
    check(!contended.granted && contended.leases.size() == 1 && db.leases(A, A).empty(),
          "atomic reservation");
    auto proposal =
        Change{level, alice, id(2), "locked", {{Version{B}, 0, {root(2, 1, "alder")}}}, {}};
    db.shelve(proposal);
    check(db.shelf(alice, id(2)).description == "locked" && db.head() == 0, "shelve while locked");
    check(db.prepare(proposal).status == Status::Blocked &&
              db.submit(proposal).status == Status::Blocked,
          "respect exclusive");
    reject([&] { db.release(alice, {{B, token}}); }, "wrong holder");
    reject([&] { db.release(bob, {{B, token}, {A, token}}); }, "partial release");
    check(db.renew(bob, {{B, token}}, 30).front().fence == token, "renew current token");
    proposal.workspace = bob;
    check(db.prepare(proposal).status == Status::Blocked, "holder must supply fence");
    proposal.edits[0].fence = token;
    check(db.submit(proposal).status == Status::Published, "submit with current token");
    {
        SQLite::Database clock(path, SQLite::OPEN_READWRITE);
        clock.exec("UPDATE leases SET expires=0");
    }
    Ledger reopened(path, level);
    auto takeover = reopened.reserve({alice, id(3), "recovery", {B}, true, 30});
    check(takeover.granted && takeover.leases[0].fence > token,
          "monotonic successor after restart");
    reject([&] { reopened.renew(bob, {{B, token}}, 30); }, "expired owner cannot renew");
    reject([&] { reopened.release(bob, {{B, token}}); }, "expired owner cannot release");
    reopened.revoke({B, takeover.leases[0].fence}, "admin event");
    proposal.attempt = id(5);
    check(reopened.prepare(proposal).status == Status::Blocked,
          "stale supplied token even when unlocked");
    proposal.edits[0].fence = 0;
    check(reopened.submit(proposal).status == Status::Unchanged, "explicit unlocked retry");
    check(reopened.reserve({bob, id(1), "tree stamps", {B}, true, 60}).leases.front().fence ==
                  token &&
              reopened.leases(B, B).empty(),
          "replayed acquisition cannot reacquire");
}
void registry(const fs::path& project) {
    const auto dir = project / ".tourmaline";
    fs::create_directory(dir);
    std::ofstream(project / "project.tourproj") << "guid=" << level.project << "\n";
    {
        SQLite::Database index(dir / "assets.db", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        index.exec("CREATE TABLE assets(guid,path,kind,size,mtime);"
                   "CREATE TABLE content_ids(guid,path,kind,active);"
                   "INSERT INTO assets VALUES('" +
                   id(7) +
                   "','content/a.gltf','model',123,42);"
                   "INSERT INTO content_ids VALUES('" +
                   id(8) + "','content/b.gltf','model',0)");
        SQLite::Database cache(dir / "cache.db", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        cache.exec("CREATE TABLE artifacts(uuid,klass,uri,hash);"
                   "INSERT INTO artifacts VALUES('" +
                   id(7) +
                   "','mesh','b','old');"
                   "INSERT INTO artifacts VALUES('" +
                   id(7) + "','mesh','a','first')");
        Ledger db((project / "registry").string(), level);
        const auto inspect = [&] {
            return ReadRegistryAssets(
                project.string(), level.project, {id(9), id(7), id(8), id(7)});
        };
        auto rows = inspect();
        check(rows.size() == 4 && rows[0].state.availability == Availability::Missing &&
                  rows[1].state.availability == Availability::Available &&
                  rows[1].path == "content/a.gltf" && rows[1].size == 123 && rows[1].mtime == 42 &&
                  rows[1].kind == "model" && rows[2].state.availability == Availability::Retired &&
                  rows[3] == rows[1],
              "lookup preserves requested slots");
        db.reconcile(project.string());
        Interest filter{id(2), {}, {id(7), id(8)}};
        auto baseline = db.watch(filter, {});
        check(baseline.events.at(0).state == rows[1].state &&
                  baseline.events.at(1).state == rows[2].state,
              "preview and service share version tokens");
        cache.exec("UPDATE artifacts SET hash='new' WHERE uri='b'");
        auto next = inspect();
        db.reconcile(project.string());
        auto delta = db.watch(filter, baseline.cursor);
        check(delta.events.size() == 1 && delta.events.front().state == next[1].state &&
                  next[1].state.version != rows[1].state.version,
              "artifact-only refresh");
        reject([&] { ReadRegistryAssets(project.string(), id(2), {id(7)}); },
               "foreign asset binding");
        reject([&] { ReadRegistryAssets(project.string(), level.project, {"bad"}); },
               "invalid asset binding");
        reject(
            [&] {
                ReadRegistryAssets(
                    project.string(), level.project, std::vector<std::string>(257, id(7)));
            },
            "bounded binding lookup");
    }
    fs::remove(dir / "assets.db");
    fs::remove(dir / "cache.db");
    fs::remove(dir);
    fs::remove(project / "project.tourproj");
    fs::remove(project / "registry");
}
void assets(const std::string& path, const std::string& home) {
    auto owner = id(61), user = id(62);
    Ledger db(path, level);
    auto c = Change{level,
                    owner,
                    id(1),
                    "place",
                    {{Version{B}, 0, {root(1, 1, "one"), root(2, 2, "two")}},
                     {Version{C}, 0, {root(3, 8350, "three")}}},
                    {}};
    db.submit(c);
    auto g = id(7);
    db.observe({{g, "v7", Availability::Available}});
    Interest old{user, {{B, 1}, {C, 1}, {B, 1}}, {}};
    Interest next{user, {{B, 2}}, {}};
    auto baseline = db.watch(old, {});
    check(baseline.baseline && baseline.events.size() == 1 &&
              baseline.events[0].affected.size() == 2,
          "distinct dependency baseline");
    c.attempt = id(2);
    c.edits = {{db.read(B, 1).version, 1, {}}};
    db.submit(c);
    auto noMatch = db.watch(next, {});
    check(noMatch.events.empty(), "newer hint no longer references tree");
    Workspace client(home, level, user);
    check(client.poll(db, old, Policy::Notify).baseline && client.pages().empty(),
          "hint without loading or locking");
    db.observe({{g, "v8", Availability::Available}, {g, "v8", Availability::Available}});
    auto batch = db.watch(old, baseline.cursor);
    check(batch.events.size() == 1 && batch.events[0].previous == "v7" &&
              batch.events[0].affected.size() == 2,
          "historical notification");
    check(db.watch(next, noMatch.cursor).events.empty() && db.watch(next, batch.cursor).reset,
          "filter and cursor binding");
    check(client.poll(db, old, Policy::Notify).events.size() == 1 && client.notices().size() == 1,
          "notice and cursor committed");
    Workspace again(home, level, user);
    const auto atRest = client.externalRevision();
    check(again.poll(db, old, Policy::Notify).events.empty() && again.notices().size() == 1 &&
              client.externalRevision() == atRest,
          "no duplicate after restart");
    Workspace inspector(home, level, user, Workspace::Access::Inspect);
    check(inspector.notices().size() == 1, "inspect local inbox");
    reject([&] { inspector.dismiss(again.notices()[0].id); }, "view cannot write");
    auto beforeDismiss = client.externalRevision();
    again.dismiss(again.notices()[0].id);
    check(client.externalRevision() != beforeDismiss && client.notices().empty(),
          "detect changes across connections");
    auto batchRows = db.readBatch({A, C, B}, 1);
    check(batchRows.size() == 3 && batchRows[0].nodes.empty() && batchRows[1].nodes.size() == 1 &&
              batchRows[2].nodes.size() == 2,
          "batch preserves requested order including absent scopes");
    reject([&] { db.readBatch({B, B}, 1); }, "ambiguous duplicate fetch");
    db.observe({{g, "v7", Availability::Available}});
    check(again.poll(db, old, Policy::Ignore).events.size() == 1 && again.notices().empty(),
          "return to previous version");
    db.observe({{g, "v9", Availability::Available}});
    again.poll(db, old, Policy::Refresh);
    check(again.notices().front().policy == Policy::Refresh, "queued refresh");
    std::vector<AssetState> changes;
    for (int i = 1; i <= 2050; i++)
        changes.push_back({id(8), id(i), Availability::Available});
    changes.push_back({g, "", Availability::Retired});
    db.observe(changes);
    auto reset = again.poll(db, old, Policy::Notify);
    check(reset.reset && reset.baseline &&
              reset.events[0].state.availability == Availability::Retired,
          "reconcile after overflow");
    check(again.notices().size() == 2 && db.head() == 2 && db.leases(A, D).empty() && !again.undo(),
          "no page, lease or history effects");
    check(!db.authorized(user, again.credential()), "unregistered client");
    db.authorize(user, again.credential());
    check(db.authorized(user, again.credential()) && !db.authorized(owner, again.credential()),
          "bind to workspace credential");
    SQLite::Database corrupt(path, SQLite::OPEN_READWRITE);
    corrupt.exec("DELETE FROM dependencies");
    reject([&] { db.watch(old, {}); }, "missing dependency index must not hide an asset");
}
} // namespace
int main() {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("tour-pages-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        check(std::filesystem::create_directory(dir), "unique fixture");
        auto path = [&](const char* name) { return (dir / name).string(); };
        format();
        positionEdits(path("placement"), path("placementWS"));
        history(path("history"));
        summaries(path("summaries"));
        plannedReads(path("plan"), path("receiver"));
        move(path("moves"), path("offline"));
        defer(path("store"), path("ana"), path("ben"));
        mergeFields(path("merge"), path("mAlice"), path("mBob"));
        lightMode(path("light"), path("lightClient"));
        lightRecreate(path("replacement"));
        lightWriters(path("burst"));
        retry(path("concurrent"));
        reservations(path("locks"));
        mixedShelf(path("mixed"), path("mixedLocal"));
        sharing(path("shares"), path("recipient"));
        assets(path("events"), path("notices"));
        registry(dir);
        for (auto name :
             {"replacement", "light",       "lightClient", "burst",     "mixed",  "mixedLocal",
              "placement",   "placementWS", "history",     "summaries", "plan",   "receiver",
              "moves",       "offline",     "store",       "ana",       "ben",    "merge",
              "mAlice",      "mBob",        "concurrent",  "locks",     "shares", "recipient",
              "events",      "notices"})
            std::filesystem::remove(dir / name);
        std::filesystem::remove(dir);
        std::cout << checks << " repository checks passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "After " << checks << " checks: " << e.what() << " in " << dir << "\n";
        return 1;
    }
}

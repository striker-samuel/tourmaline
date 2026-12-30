// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// CPU-only oracle for GPUIR coarse leaves -> GPU candidate ranges.
// House test convention: a hand-rolled Check() runner with a
// checks=/failures= summary. NEVER put side effects in the conditions:
// this file originally used raw assert(), which NDEBUG compiles to
// nothing in Release builds - assert(leaves.Flush(db)) skipped Flush
// entirely and the run walked garbage into a segfault.
#include <Engine/Renderer/gpu_scene_candidates.h>

#include <cstdio>
#include <span>
#include <vector>

using namespace tour::gpu_scene;

namespace {
int g_checks = 0;
int g_failures = 0;
void Check(bool cond, const char* name) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::printf("FAIL %s\n", name);
    }
}

RelativeFrustum Cube(glm::dvec3 origin, double radius = 10.0) {
    RelativeFrustum view{};
    view.originWorld = origin;
    // Six inward, normalized planes in view-origin-relative coordinates.
    view.planes = {{
        {1, 0, 0, radius},
        {-1, 0, 0, radius},
        {0, 1, 0, radius},
        {0, -1, 0, radius},
        {0, 0, 1, radius},
        {0, 0, -1, radius},
    }};
    return view;
}
Handle<Instance> Add(RenderDatabase& db,
                     LeafRegistry& leaves,
                     Handle<Mesh> mesh,
                     glm::dvec3 where,
                     float localRadius = 0.5f) {
    Instance value{};
    value.worldPosition = tour::SplitDoubleFloat(where);
    value.localSphere = glm::vec4(0, 0, 0, localRadius);
    value.refs = glm::uvec4(mesh.slot, mesh.generation, 0, 0);
    const auto id = db.instances.Insert(value);
    Check(bool(id), "cand.add-instance");
    leaves.Upsert(id, db);
    return id;
}
bool VerifyRanges(const CandidateSelection& result, const RenderDatabase& db) {
    if (!result.Valid()) {
        Check(false, "cand.verify-valid");
        return false;
    }
    uint32_t count = 0;
    for (const auto& range : result.ranges) {
        if (range.members.z != count || range.members.y == 0) {
            Check(false, "cand.verify-range-contiguous");
            return false;
        }
        count += range.members.y;
        const Handle<Leaf> leaf{range.leaf.x, range.leaf.y};
        const Leaf* row = db.leaves.Get(leaf);
        if (!row || row->range.x != range.members.x || row->range.y != range.members.y) {
            Check(false, "cand.verify-range-matches-leaf");
            return false;
        }
        for (uint32_t i = 0; i < range.members.y; ++i) {
            const auto& m = db.leafMembers.Rows()[range.members.x + i];
            if (m.identity.y != 1 || !db.instances.Contains({m.value.ref.x, m.value.ref.y})) {
                Check(false, "cand.verify-member-live");
                return false;
            }
        }
    }
    Check(count == result.candidateCount, "cand.verify-count");
    return true;
}
void CheckCoarse() {
    RenderDatabase db{};
    LeafRegistry leaves{};
    const auto complete = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    const auto unknown = db.meshes.Insert(Mesh{0, 1, 1, 0});
    Check(bool(complete) && bool(unknown), "cand.mesh-inserts");

    const auto near = Add(db, leaves, complete, glm::dvec3(2, 0, 0));
    const auto minus = Add(db, leaves, complete, glm::dvec3(-1, 0, 0));
    const auto far = Add(db, leaves, complete, glm::dvec3(512, 0, 0));
    const auto failOpen = Add(db, leaves, unknown, glm::dvec3(2048, 0, 0));
    Check(leaves.Flush(db), "cand.flush");
    const auto tickets = leaves.Tickets(db);
    Check(tickets.size() == 4, "cand.ticket-count");
    const auto view = Cube(glm::dvec3(0.0));

    const auto selection = SelectPassedInstanceRanges(db, tickets, view);
    Check(VerifyRanges(selection, db), "cand.selection-verifies");
    const auto matchesPublished = [&] {
        const auto published = leaves.PublishedTickets(db);
        const auto expected = leaves.Tickets(db);
        return std::equal(published.begin(),
                          published.end(),
                          expected.begin(),
                          expected.end(),
                          [](const LeafTicket& a, const LeafTicket& b) {
                              return a.cell == b.cell && a.leaf == b.leaf &&
                                     a.firstMember == b.firstMember &&
                                     a.memberCount == b.memberCount &&
                                     a.boundsComplete == b.boundsComplete;
                          });
    };
    Check(matchesPublished(), "cand.published-initial");
    const auto frameTickets = leaves.TicketsFrame(db);
    const auto frameSelection = SelectPassedInstanceRangesFrame(db, frameTickets, view);
    Check(frameSelection.Valid(), "cand.frame-arena-selection-valid");
    Check(frameSelection.candidateCount == selection.candidateCount &&
              frameSelection.ranges.size() == selection.ranges.size(),
          "cand.frame-arena-counts-match");
    if (frameSelection.ranges.size() == selection.ranges.size()) {
        for (size_t i = 0; i < selection.ranges.size(); ++i) {
            const auto& a = frameSelection.ranges[i];
            const auto& b = selection.ranges[i];
            Check(glm::all(glm::equal(a.members, b.members)) &&
                      glm::all(glm::equal(a.leaf, b.leaf)),
                  "cand.frame-arena-range-matches");
        }
    }
    const auto frameOverflow =
        SelectPassedInstanceRangesFrame(db, frameTickets, view, CandidateMode::PassAll, 2, 8);
    Check(frameOverflow.status == CandidateStatus::CapacityExceeded && frameOverflow.ranges.empty(),
          "cand.frame-arena-overflow-fails");
    std::vector<FrameCandidateSelection> batches;
    Check(SelectShadowBatchesFrame(db, frameTickets, view, batches, 2, 1) == CandidateStatus::Ok &&
              batches.size() == frameSelection.ranges.size(),
          "cand.shadow-overflow-multiple-dispatches");
    size_t cursor = 0;
    for (const auto& batch : batches) {
        Check(batch.Valid() && batch.candidateCount == 1 && batch.ranges.size() == 1,
              "cand.shadow-batch-bounded");
        for (const auto& range : batch.ranges) {
            Check(cursor < frameSelection.ranges.size() && range.members.z == 0 &&
                      range.leaf == frameSelection.ranges[cursor].leaf &&
                      range.members.x == frameSelection.ranges[cursor].members.x,
                  "cand.shadow-batch-order-and-rebased-prefix");
            ++cursor;
        }
    }
    Check(cursor == frameSelection.ranges.size(), "cand.shadow-batches-complete");
    auto repeated = tickets;
    repeated.push_back(tickets.front());
    Check(SelectShadowBatchesFrame(db, repeated, view, batches, 2, 1) ==
                  CandidateStatus::InvalidSnapshot &&
              batches.empty(),
          "cand.shadow-batch-reject-cross-batch-duplicate");
    Check(SelectShadowBatchesFrame(db, frameTickets, view, batches, 2, 0) ==
                  CandidateStatus::CapacityExceeded &&
              batches.empty(),
          "cand.shadow-batch-reject-indivisible-overflow");
    Check(SelectShadowLeavesPerCascade(frameOverflow.status, false, false) &&
              !SelectShadowLeavesPerCascade(frameOverflow.status, false, true) &&
              !SelectShadowLeavesPerCascade(frameSelection.status, false, false) &&
              SelectShadowLeavesPerCascade(frameSelection.status, true, false) &&
              !SelectShadowLeavesPerCascade(CandidateStatus::InvalidSnapshot, true, false) &&
              !SelectShadowLeavesPerCascade(CandidateStatus::InvalidView, false, false),
          "cand.shadow-retry-only-overflow-or-valid-forced");
    const auto oneCascade =
        SelectPassedInstanceRangesFrame(db, frameTickets, view, CandidateMode::Frustum, 4, 3);
    const auto shared =
        SelectPassedInstanceRangesFrame(db, frameTickets, view, CandidateMode::PassAll, 4, 3);
    Check(shared.status == CandidateStatus::CapacityExceeded && shared.ranges.empty() &&
              oneCascade.Valid() && oneCascade.candidateCount == 3,
          "cand.shadow-retry-narrower-frustum-fits");
    if (!frameTickets.empty()) {
        const LeafTicket duplicates[2] = {frameTickets.front(), frameTickets.front()};
        Check(SelectPassedInstanceRangesFrame(db, duplicates, view).status ==
                  CandidateStatus::InvalidSnapshot,
              "cand.frame-arena-duplicate-fails");
    }
    Check(selection.ranges.size() == 3, "cand.three-ranges");
    Check(selection.rejectedLeaves == 1, "cand.one-rejected-leaf");
    Check(selection.unculledLeaves == 1, "cand.one-unculled-leaf");
    Check(selection.candidateCount == 3, "cand.three-candidates");
    Check(ReferenceInstanceVisible(db, near, view), "cand.near-visible");
    Check(ReferenceInstanceVisible(db, minus, view), "cand.minus-visible");
    Check(!ReferenceInstanceVisible(db, far, view), "cand.far-rejected");
    Check(ReferenceInstanceVisible(db, failOpen, view), "cand.unknown-fails-open");

    const auto passAll = SelectPassedInstanceRanges(db, tickets, view, CandidateMode::PassAll);
    Check(VerifyRanges(passAll, db), "cand.passall-verifies");
    Check(passAll.ranges.size() == 4, "cand.passall-four-ranges");
    Check(passAll.candidateCount == 4, "cand.passall-four-candidates");

    // Overflow invalidates the complete selection, no partial output.
    auto overflow = SelectPassedInstanceRanges(db, tickets, view, CandidateMode::PassAll, 8, 3);
    Check(overflow.status == CandidateStatus::CapacityExceeded, "cand.overflow-ranges");
    Check(overflow.ranges.empty() && overflow.candidateCount == 0, "cand.overflow-no-partial");
    overflow = SelectPassedInstanceRanges(db, tickets, view, CandidateMode::PassAll, 2, 8);
    Check(overflow.status == CandidateStatus::CapacityExceeded, "cand.overflow-members");
    Check(overflow.ranges.empty() && overflow.candidateCount == 0,
          "cand.overflow-members-no-partial");

    auto badTickets = tickets;
    badTickets[0].memberCount += 1;
    const auto invalid = SelectPassedInstanceRanges(db, badTickets, view);
    Check(invalid.status == CandidateStatus::InvalidSnapshot, "cand.bad-ticket-count");
    Check(invalid.ranges.empty(), "cand.bad-ticket-no-ranges");
    badTickets = tickets;
    badTickets.push_back(tickets.front());
    Check(SelectPassedInstanceRanges(db, badTickets, view).status ==
              CandidateStatus::InvalidSnapshot,
          "cand.duplicate-ticket");

    auto invalidView = view;
    invalidView.planes[0] = glm::dvec4(0);
    Check(SelectPassedInstanceRanges(db, tickets, invalidView).status ==
              CandidateStatus::InvalidView,
          "cand.degenerate-view");
    Check(SelectPassedInstanceRanges(db, tickets, invalidView, CandidateMode::PassAll).Valid(),
          "cand.passall-ignores-view");

    // Within-cell motion retains leaf identities; camera motion cannot
    // dirty the persistent scene registry.
    const auto before = leaves.Tickets(db);
    auto changed = *db.instances.Get(near);
    changed.worldPosition = tour::SplitDoubleFloat(glm::dvec3(3, 0, 0));
    Check(db.instances.Update(near, changed), "cand.instance-update");
    leaves.Upsert(near, db);
    Check(leaves.Flush(db), "cand.reflush");
    Check(matchesPublished(), "cand.published-move");
    const auto after = leaves.Tickets(db);
    Check(before.size() == after.size(), "cand.leaf-count-stable");
    bool leavesStable = true;
    for (size_t i = 0; i < after.size(); ++i)
        leavesStable = leavesStable && before[i].leaf == after[i].leaf;
    Check(leavesStable, "cand.leaf-identity-stable");

    // Destroy/reuse a slot. Membership must refer to a NEW generation.
    leaves.Remove(far);
    Check(db.instances.Erase(far), "cand.instance-erase");
    const auto reincarnated = Add(db, leaves, complete, glm::dvec3(600, 0, 0));
    Check(reincarnated.slot == far.slot, "cand.slot-reused");
    Check(reincarnated.generation != far.generation, "cand.generation-bumped");
    Check(leaves.Flush(db), "cand.reflush-reincarnated");
    const auto newTickets = leaves.Tickets(db);
    Check(
        VerifyRanges(SelectPassedInstanceRanges(db, newTickets, view, CandidateMode::PassAll), db),
        "cand.reincarnated-verifies");
    Check(!db.instances.Contains(far), "cand.old-handle-dead");
    Check(matchesPublished(), "cand.published-reincarnated");
    auto unsafe = *db.instances.Get(near);
    unsafe.worldPosition = tour::SplitDoubleFloat(glm::dvec3(2049, 0, 0));
    Check(db.instances.Update(near, unsafe), "cand.cross-cell");
    leaves.Upsert(near, db);
    Check(leaves.Flush(db) && matchesPublished(), "cand.published-combined");
    Check(leaves.PublishedTickets(db).size() == 3 && frameTickets.size() == 4,
          "cand.frame-snapshot-independent");
    leaves.Clear(db);
    Check(leaves.PublishedTickets(db).empty(), "cand.published-clear");
}
void CheckEmptyShadowView() {
    RenderDatabase db{};
    LeafRegistry leaves{};
    const auto complete = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    (void)Add(db, leaves, complete, glm::dvec3(2400, 0, 0));
    Check(leaves.Flush(db), "cand.empty-shadow-flush");
    const auto tickets = leaves.TicketsFrame(db);
    const auto eyeBox = Cube(glm::dvec3(0), 1200.);
    const auto selected = SelectPassedInstanceRangesFrame(db, tickets, eyeBox);
    Check(selected.Valid() && selected.candidateCount == 0 && selected.rejectedLeaves == 1,
          "cand.empty-shadow-eye-box");
    std::vector<FrameCandidateSelection> batches;
    const auto light = Cube(glm::dvec3(2400, 0, 0));
    auto status = SelectShadowBatchesFrame(db, tickets, light, batches);
    Check(status == CandidateStatus::Ok && batches.size() == 1 && batches[0].candidateCount == 1,
          "cand.empty-eye-box-offscreen-light-caster");
    status = SelectShadowBatchesFrame(db, tickets, eyeBox, batches);
    Check(status == CandidateStatus::Ok && batches.empty(), "cand.valid-empty-cascade");
    auto invalid = eyeBox;
    invalid.planes[0] = glm::dvec4(0);
    status = SelectShadowBatchesFrame(db, tickets, invalid, batches);
    Check(status == CandidateStatus::InvalidView && batches.empty(),
          "cand.invalid-shadow-view-retains-fallback");
}

void CheckSlotValidation() {
    RenderDatabase db{};
    LeafRegistry leaves{};
    const auto mesh = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    for (int i = 0; i < 193; ++i)
        (void)Add(db, leaves, mesh, glm::dvec3(64 * i, 0, 0));
    Check(leaves.Flush(db), "cand.slot-flush");
    const auto tickets = leaves.Tickets(db);
    const auto select = [&](std::span<const LeafTicket> input) {
        return SelectPassedInstanceRangesFrame(
            db, input, Cube(glm::dvec3(0)), CandidateMode::PassAll);
    };
    Check(select(tickets).candidateCount == 193, "cand.bitmap-word-boundaries");
    std::array<LeafTicket, 2> sparse{tickets.front(), tickets.back()};
    Check(select(sparse).candidateCount == 2, "cand.sparse-slots");
    sparse[0] = sparse[1];
    Check(select(sparse).status == CandidateStatus::InvalidSnapshot, "cand.sparse-duplicate");
    auto invalid = tickets;
    invalid[64] = tickets[63];
    Check(select(invalid).status == CandidateStatus::InvalidSnapshot, "cand.bitmap-duplicate");
    ++invalid[64].leaf.generation;
    Check(select(invalid).status == CandidateStatus::InvalidSnapshot,
          "cand.bitmap-mixed-generation");
    invalid[64] = tickets[64];
    ++invalid[64].leaf.generation;
    Check(select(invalid).status == CandidateStatus::InvalidSnapshot, "cand.bitmap-stale");
    invalid[64].leaf.slot = 1000000;
    Check(select(invalid).status == CandidateStatus::InvalidSnapshot, "cand.bitmap-out-of-table");
}

// Compare every range with a fresh flat selection. A short tail, an
// incomplete group, and very large coordinates all share one publication.
void CheckPublishedIndex() {
    RenderDatabase db{};
    LeafRegistry leaves;
    PublishedLeafIndex index;
    const auto complete = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    const auto unknown = db.meshes.Insert(Mesh{0, 1, 1, 0});
    const glm::dvec3 origin(1.e12, 0.0, -1.e12);
    std::vector<Handle<Instance>> ids;
    for (int i = 0; i < 515; ++i) {
        const auto p = origin + glm::dvec3((i / 9) * 64.0, i % 3, (i % 9) * 64.0);
        ids.push_back(Add(db, leaves, i == 17 ? unknown : complete, p, i % 5 + .5f));
    }
    Check(leaves.Flush(db), "cand.group-flush");
    const auto compare =
        [&](const RelativeFrustum& view, uint32_t maxRanges = 4096, uint32_t maxCandidates = 4096) {
            const auto all = leaves.Tickets(db);
            const auto ref = SelectPassedInstanceRangesFrame(
                db, all, view, CandidateMode::Frustum, maxRanges, maxCandidates);
            const auto got = index.Select(db, leaves, view, maxRanges, maxCandidates);
            Check(ref.status == got.status && ref.candidateCount == got.candidateCount &&
                      ref.rejectedLeaves == got.rejectedLeaves &&
                      ref.unculledLeaves == got.unculledLeaves &&
                      std::equal(ref.ranges.begin(),
                                 ref.ranges.end(),
                                 got.ranges.begin(),
                                 got.ranges.end(),
                                 [](const auto& a, const auto& b) {
                                     return a.leaf == b.leaf && a.members == b.members;
                                 }),
                  "cand.group-parity");
            return got;
        };
    for (int i = 0; i < 96; ++i) {
        auto view = Cube(origin + glm::dvec3(42.0 * i - 256, 1, 270), 192);
        if (i & 1) {
            view.planes[1] = {-0.8, 0, 0.6, 164};
            view.planes[5] = {0, 0, 0, 1.e30};
        }
        compare(view);
    }
    const auto all = Cube(origin, 8192);
    Check(compare(all, 3).status == CandidateStatus::CapacityExceeded, "cand.group-range-overflow");
    Check(compare(all, 4096, 3).status == CandidateStatus::CapacityExceeded,
          "cand.group-member-overflow");
    Check(compare(all).candidateCount == ids.size(), "cand.group-all");
    auto invalid = all;
    invalid.planes[2] = {};
    Check(compare(invalid).status == CandidateStatus::InvalidView, "cand.group-invalid");
    const auto off = Cube(origin + glm::dvec3(-2048, 0, 0));
    Check(compare(off).unculledLeaves == 1, "cand.group-incomplete");

    // Same cell and same ticket count, but an expanded bound must break a cached rejection.
    auto moved = *db.instances.Get(ids.back());
    moved.localSphere.w = 10000.f;
    Check(db.instances.Update(ids.back(), moved), "cand.group-grow");
    leaves.Upsert(ids.back(), db);
    Check(leaves.Flush(db), "cand.group-republish");
    for (int i = 0; i < 4; ++i)
        Check(compare(off).candidateCount == 2, "cand.group-update-reaches-eye");
    leaves.Remove(ids.back());
    Check(leaves.Flush(db), "cand.group-remove");
    for (int i = 0; i < 4; ++i)
        Check(compare(off).candidateCount == 1, "cand.group-tail-rebuilt");

    // A corrupt member range is an error even in a fully invisible block.
    const auto handle = leaves.LeafForInstance(ids[118]);
    auto bad = *db.leaves.Get(handle);
    bad.range.x = UINT32_MAX;
    Check(db.leaves.Update(handle, bad), "cand.group-corrupt");
    Check(compare(off).status == CandidateStatus::InvalidSnapshot, "cand.group-error-not-culled");
    leaves.Clear(db);
    index.Clear();
    Check(compare(all).ranges.empty(), "cand.group-reset");
}

void CheckLargeWorld() {
    RenderDatabase db{};
    LeafRegistry leaves{};
    const auto complete = db.meshes.Insert(Mesh{0, 1, 1, MeshFlagCompleteBounds});
    const glm::dvec3 eye(1.0e12, 0, -1.0e12);
    const auto visible = Add(db, leaves, complete, eye + glm::dvec3(0.25, 0, -2.0));
    (void)Add(db, leaves, complete, eye + glm::dvec3(256, 0, 0));
    Check(leaves.Flush(db), "cand.large-flush");
    const auto view = Cube(eye);
    const auto out = SelectPassedInstanceRanges(db, leaves.Tickets(db), view);
    Check(out.Valid() && out.candidateCount == 1, "cand.large-one-candidate");
    Check(out.rejectedLeaves == 1, "cand.large-one-rejected");
    Check(ReferenceInstanceVisible(db, visible, view), "cand.large-visible");
    Check(tour::JoinDoubleFloat(db.instances.Get(visible)->worldPosition).x > 9.0e11,
          "cand.large-precision-kept");
}
} // namespace

int main() {
    CheckCoarse();
    CheckEmptyShadowView();
    CheckSlotValidation();
    CheckLargeWorld();
    CheckPublishedIndex();
    std::printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

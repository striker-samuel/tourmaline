// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// GPUIR-style spatial leaf membership. CPU owns the leaf topology; GPU
// receives a persistent Leaf table and contiguous generational instance refs.
// No view-frustum test or GPU culling is performed in this phase.
#include <Engine/Memory/arena.h>
#include <Engine/Renderer/gpu_scene_upload.h>
#include <Engine/Utils/parallel.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace tour::gpu_scene {

struct LeafCell {
    int64_t x = 0;
    int64_t z = 0;
    // Nonzero keys are fixed membership chunks of a movable instance block.
    // Their bounds follow their contents, independently of the spatial grid.
    uint32_t chunk = 0;
    bool operator==(const LeafCell&) const = default;
    auto operator<=>(const LeafCell&) const = default;
};

struct LeafTicket {
    LeafCell cell{};
    Handle<Leaf> leaf{};
    uint32_t firstMember = InvalidIndex;
    uint32_t memberCount = 0;
    bool boundsComplete = false;
};

// 64m XZ subdivisions match Tourmaline's documented world partition
// subcells. A membership cell is chosen using instance TRANSLATION, but
// the published leaf bound expands to cover whole transformed meshes;
// crossing the tile border is not a visibility error.
inline constexpr double kLeafCellMeters = 64.0;

class LeafRegistry {
  public:
    using InstanceId = Handle<Instance>;

    // On a changed instance, update only its old/new leaf. IDs contain
    // the generation: reusing a GPU slot cannot inherit stale membership.
    void Upsert(InstanceId id, const RenderDatabase& db, uint32_t chunk = 0) {
        const Instance* instance = db.instances.Get(id);
        if (!instance) {
            Remove(id);
            return;
        }
        const LeafCell next = chunk ? LeafCell{0, 0, chunk} : CellFor(*instance);
        if (id.slot >= membership_.size())
            membership_.resize(size_t(id.slot) + 1);
        auto& member = membership_[id.slot];
        if (member.index != InvalidIndex) {
            if (member.generation == id.generation && states_[member.index].cell == next) {
                MarkDirty(member.index); // bounds may have moved inside cell
                return;
            }
            EraseFromCell(member);
        }

        const auto index = StateFor(next);
        auto& state = states_[index];
        member = {index, uint32_t(state.members.size()), id.generation};
        state.reorder |= !state.members.empty() && Less(id, state.members.back());
        state.members.push_back(id);
        MarkDirty(member.index);
    }

    void RefitChunk(uint32_t chunk) {
        if (auto it = leaves_.find({0, 0, chunk}); it != leaves_.end())
            MarkDirty(it->second);
    }

    void Remove(InstanceId id) {
        if (id.slot >= membership_.size())
            return;
        auto& member = membership_[id.slot];
        if (member.index != InvalidIndex && member.generation == id.generation) {
            EraseFromCell(member);
            member = {};
        }
    }

    // A geometry residency/LOD metadata change can change whether a leaf
    // is cull-safe; mesh metadata does NOT have to move its instances.
    void RefreshSafety() {
        for (const auto& entry : leaves_)
            MarkDirty(entry.second);
    }

    // Publish in cell order as before, independent of edit order. A failure
    // leaves this cell and all following ones queued for the next attempt.
    [[nodiscard]] bool Flush(RenderDatabase& db) {
        if (dirty_.empty())
            return true;
        std::sort(dirty_.begin(), dirty_.end(), [this](uint32_t a, uint32_t b) {
            return states_[a].cell > states_[b].cell;
        });
        // Each slot belongs to at most one cell, so workers can
        // sort and repair offsets without sharing a membership row. Join
        // before any table writes or state recycling. Small edits stay inline.
        constexpr size_t batchLimit = 8192; // at most 512 KiB of frame scratch
        constexpr size_t cellsPerPart = 512, maxParts = 8;
        const size_t capacity = std::min(dirty_.size(), batchLimit);
        const size_t parts = parallel::partCount(std::min(maxParts, capacity / cellsPerPart));
        Leaf* scratch = nullptr;
        if (parts > 1)
            scratch = static_cast<Leaf*>(
                smvk::FrameArena().Allocate(capacity * sizeof(Leaf), alignof(Leaf)));
        while (!dirty_.empty()) {
            const size_t count = std::min(dirty_.size(), batchLimit);
            const size_t end = dirty_.size();
            const size_t jobs = std::min(parts, count / cellsPerPart);
            if (jobs > 1) {
                parallel::runParts(jobs, [&](size_t p) {
                    const size_t last = count * (p + 1) / jobs;
                    for (size_t i = count * p / jobs; i < last; ++i)
                        std::construct_at(scratch + i,
                                          PrepareCell(states_[dirty_[end - 1 - i]], db));
                });
            }
            for (size_t i = 0; i < count; ++i) {
                const uint32_t index = dirty_.back();
                auto& state = states_[index];
                if (!PublishCell(state, db, jobs > 1 ? scratch[i] : PrepareCell(state, db)))
                    return false;
                state.dirty = false;
                if (state.members.empty()) {
                    leaves_.erase(state.cell);
                    state = {};
                    free_.push_back(index);
                }
                dirty_.pop_back();
            }
        }
        return true;
    }

    void Clear(RenderDatabase& db) {
        for (const auto& state : states_) {
            for (auto member : state.memberRows)
                (void)db.leafMembers.Erase(member);
            if (state.leaf)
                (void)db.leaves.Erase(state.leaf);
        }
        ticketDatabase_ = nullptr;
        tickets_.clear();
        leaves_.clear();
        states_.clear();
        free_.clear();
        membership_.clear();
        dirty_.clear();
    }

    [[nodiscard]] size_t LeafCount() const noexcept {
        return leaves_.size();
    }
    // The leaf a live instance currently belongs to (empty if the instance has
    // no published leaf membership). The returned Handle<Leaf>.slot is the
    // dense Database.leaves slot; generation validates the row on the GPU.
    [[nodiscard]] Handle<Leaf> LeafForInstance(InstanceId id) const {
        if (id.slot >= membership_.size())
            return {};
        const auto& member = membership_[id.slot];
        if (member.index == InvalidIndex || member.generation != id.generation)
            return {};
        return states_[member.index].leaf;
    }
    [[nodiscard]] size_t PendingLeafCount() const noexcept {
        return dirty_.size();
    }
    [[nodiscard]] std::vector<LeafTicket> Tickets(const RenderDatabase& db) const {
        std::vector<LeafTicket> result;
        result.reserve(leaves_.size());
        ForEachTicket(db, [&](LeafTicket ticket) { result.push_back(ticket); });
        return result;
    }

    // Borrow after Flush, until the next publication or Clear. Tickets
    // describe membership only. Each view still tests current leaf bounds.
    [[nodiscard]] std::span<const LeafTicket> PublishedTickets(const RenderDatabase& db) {
        if (ticketDatabase_ != &db || ticketRevision_ != db.leaves.Revision()) {
            tickets_.clear();
            tickets_.reserve(leaves_.size());
            ForEachTicket(db, [&](LeafTicket ticket) { tickets_.push_back(ticket); });
            ticketDatabase_ = &db;
            ticketRevision_ = db.leaves.Revision();
        }
        return tickets_;
    }

    // Independent snapshot for callers that retain tickets across edits
    // within a frame. The returned span is invalid after ResetFrameArena.
    [[nodiscard]] std::span<const LeafTicket> TicketsFrame(const RenderDatabase& db) const {
        if (leaves_.empty())
            return {};
        auto* storage = static_cast<LeafTicket*>(
            smvk::FrameArena().Allocate(leaves_.size() * sizeof(LeafTicket), alignof(LeafTicket)));
        size_t written = 0;
        ForEachTicket(db,
                      [&](LeafTicket ticket) { std::construct_at(storage + written++, ticket); });
        return {storage, written};
    }

    [[nodiscard]] static LeafCell CellFor(const Instance& instance) {
        const glm::dvec3 absolute = tour::JoinDoubleFloat(instance.worldPosition);
        const double x = std::floor(absolute.x / kLeafCellMeters);
        const double z = std::floor(absolute.z / kLeafCellMeters);
        // Never invoke undefined double->int64 conversion on NaNs, infinities
        // or coordinates outside the 64-bit tile grid. Overflow objects
        // enter a non-cullable sentinel leaf, rather than disappearing.
        constexpr double safe = 9.0e18;
        if (!std::isfinite(x) || !std::isfinite(z) || x <= -safe || x >= safe || z <= -safe ||
            z >= safe)
            return {INT64_MIN, INT64_MIN};
        return {int64_t(x), int64_t(z)};
    }

  private:
    struct LeafState {
        LeafCell cell{};
        Handle<Leaf> leaf{};
        std::vector<InstanceId> members; // sorted by (slot,generation) on publication
        std::vector<Handle<LeafMember>> memberRows;
        bool dirty = false;
        bool reorder = false;
    };

    // Instance slots index a dense GPU table. Never accept a recycled slot
    // without matching its generation. Indices survive state vector growth.
    struct Membership {
        uint32_t index = InvalidIndex;
        uint32_t offset = 0;
        uint32_t generation = 0;
    };

    static bool Less(InstanceId a, InstanceId b) {
        return a.slot != b.slot ? a.slot < b.slot : a.generation < b.generation;
    }

    uint32_t StateFor(const LeafCell& next) {
        // Nearby instances often enter the same destination cell. This is
        // only a hint into states_: compare the full signed cell key and
        // reject empty slots, including indices recycled since the last hit.
        const auto bucket = uint64_t(next.x) * 73u + uint64_t(next.z) + next.chunk;
        auto& recent = recent_[bucket % recent_.size()];
        if (recent < states_.size() && !states_[recent].members.empty() &&
            states_[recent].cell == next)
            return recent;
        auto [it, created] = leaves_.try_emplace(next);
        if (created) {
            if (free_.empty()) {
                it->second = uint32_t(states_.size());
                states_.emplace_back();
            } else {
                it->second = free_.back();
                free_.pop_back();
            }
            states_[it->second].cell = next;
        }
        recent = it->second;
        return recent;
    }

    void MarkDirty(uint32_t index) {
        if (!states_[index].dirty) {
            dirty_.push_back(index);
            states_[index].dirty = true;
        }
    }

    // Keep removals constant-time even if every tree leaves the same cell.
    // Rebuild sorted order once per affected cell before publishing its rows.
    void EraseFromCell(const Membership& member) {
        auto& state = states_[member.index];
        auto& ids = state.members;
        if (member.offset + 1 != ids.size()) {
            ids[member.offset] = ids.back();
            membership_[ids.back().slot].offset = member.offset;
            state.reorder = true;
        }
        ids.pop_back();
        MarkDirty(member.index);
    }

    // Conservative transform of a local sphere. Frobenius norm bounds
    // arbitrary shear as well as rotation/nonuniform scale.
    static bool WorldSphere(const Instance& instance, glm::dvec3& center, double& radius) {
        const glm::dvec3 p = tour::JoinDoubleFloat(instance.worldPosition);
        const glm::dvec3 bx(instance.basisX), by(instance.basisY), bz(instance.basisZ);
        const glm::dvec3 local(instance.localSphere);
        center = p + bx * local.x + by * local.y + bz * local.z;
        const double f = std::sqrt(glm::dot(bx, bx) + glm::dot(by, by) + glm::dot(bz, bz));
        radius = f * double(instance.localSphere.w);
        return std::isfinite(center.x) && std::isfinite(center.y) && std::isfinite(center.z) &&
               std::isfinite(radius) && radius >= 0.0;
    }

    [[nodiscard]] Leaf PrepareCell(LeafState& state, const RenderDatabase& db) {
        if (state.members.empty())
            return {};
        const auto cell = state.cell;
        if (state.reorder) {
            std::sort(state.members.begin(), state.members.end(), Less);
            for (size_t i = 0; i < state.members.size(); ++i)
                membership_[state.members[i].slot].offset = uint32_t(i);
            state.reorder = false;
        }
        // Incomplete source mesh bounds MUST disable future whole-leaf
        // frustum rejection. A false negative here would drop every member.
        bool complete = cell.x != INT64_MIN; // sentinel must never be culled
        bool haveBounds = false;
        glm::dvec3 mn(0.0), mx(0.0);
        for (InstanceId id : state.members) {
            const Instance* inst = db.instances.Get(id);
            if (!inst || inst->refs.x == InvalidIndex || inst->refs.x >= db.meshes.Rows().size()) {
                complete = false;
                continue;
            }
            const auto& mesh = db.meshes.Rows()[inst->refs.x];
            if (!mesh.identity.y || mesh.identity.x != inst->refs.y ||
                !(mesh.value.flags & MeshFlagCompleteBounds)) {
                complete = false;
                continue;
            }
            glm::dvec3 center(0.0);
            double radius = 0.0;
            if (!WorldSphere(*inst, center, radius)) {
                complete = false;
                continue;
            }
            const glm::dvec3 lo = center - glm::dvec3(radius);
            const glm::dvec3 hi = center + glm::dvec3(radius);
            if (!haveBounds) {
                mn = lo;
                mx = hi;
                haveBounds = true;
            } else {
                mn = glm::min(mn, lo);
                mx = glm::max(mx, hi);
            }
        }
        complete &= haveBounds;
        Leaf record{};
        if (haveBounds) {
            const glm::dvec3 center = mn + (mx - mn) * 0.5;
            const glm::dvec3 extents = mx - center;
            record.worldCenter = tour::SplitDoubleFloat(center);
            const glm::dvec3 restored = tour::JoinDoubleFloat(record.worldCenter);
            for (int axis = 0; axis < 3; ++axis) {
                // Round up + compensate center splitting; do not quietly
                // shrink a published bound at large absolute positions.
                const double margin =
                    std::abs(restored[axis] - center[axis]) + std::max(0.001, extents[axis] * 1e-6);
                const float inflated = float(extents[axis] + margin);
                if (!std::isfinite(inflated) || inflated < 0.0f) {
                    complete = false;
                    record.halfExtents[axis] = 0.0f;
                } else {
                    record.halfExtents[axis] =
                        std::nextafter(inflated, std::numeric_limits<float>::infinity());
                }
            }
        } else if (cell.x != INT64_MIN) {
            record.worldCenter =
                tour::SplitDoubleFloat(glm::dvec3((double(cell.x) + 0.5) * kLeafCellMeters,
                                                  0.0,
                                                  (double(cell.z) + 0.5) * kLeafCellMeters));
        }
        record.range.y = uint32_t(state.members.size());
        record.range.z = complete ? LeafFlagBoundsComplete : 0u;
        return record;
    }

    [[nodiscard]] bool PublishCell(LeafState& state, RenderDatabase& db, Leaf record) {
        if (state.members.empty()) {
            for (auto row : state.memberRows)
                (void)db.leafMembers.Erase(row);
            state.memberRows.clear();
            if (state.leaf)
                (void)db.leaves.Erase(state.leaf);
            state.leaf = {};
            return true;
        }
        if (state.members.size() > UINT32_MAX)
            return false;
        const size_t count = state.members.size();
        // Always allocate NEW member rows before releasing an old range.
        // This preserves the old snapshot if allocation ever fails.
        if (state.memberRows.size() != count) {
            // Only the handles survive publication. Borrow scratch for
            // the payloads and construct the next persistent range in place.
            std::vector<Handle<LeafMember>> fresh(count);
            if (count == 1) {
                // A singleton never needs the contiguous free-list search.
                const InstanceId id = state.members.front();
                fresh[0] = db.leafMembers.Insert({glm::uvec4(id.slot, id.generation, 0u, 0u)});
                if (!fresh[0])
                    return false;
            } else {
                auto* values = static_cast<LeafMember*>(
                    smvk::FrameArena().Allocate(count * sizeof(LeafMember), alignof(LeafMember)));
                for (size_t i = 0; i < count; ++i) {
                    const InstanceId id = state.members[i];
                    std::construct_at(values + i,
                                      LeafMember{glm::uvec4(id.slot, id.generation, 0u, 0u)});
                }
                if (!db.leafMembers.InsertContiguous(values, count, fresh.data()))
                    return false;
            }
            for (auto old : state.memberRows)
                (void)db.leafMembers.Erase(old);
            state.memberRows = std::move(fresh);
        } else {
            for (size_t i = 0; i < count; ++i) {
                const InstanceId id = state.members[i];
                LeafMember value{glm::uvec4(id.slot, id.generation, 0u, 0u)};
                const LeafMember* existing = db.leafMembers.Get(state.memberRows[i]);
                if (!existing || existing->ref.x != value.ref.x || existing->ref.y != value.ref.y)
                    (void)db.leafMembers.Update(state.memberRows[i], value);
            }
        }

        record.range.x = state.memberRows.front().slot;
        if (!state.leaf) {
            state.leaf = db.leaves.Insert(record);
            return bool(state.leaf);
        }
        const Leaf* old = db.leaves.Get(state.leaf);
        if (!old)
            return false;
        // Compare only meaningful fields, avoiding padding byte reads.
        bool changed = false;
        for (int axis = 0; axis < 4; ++axis) {
            changed |= old->range[axis] != record.range[axis];
            changed |= old->worldCenter.high[axis] != record.worldCenter.high[axis];
            changed |= old->worldCenter.low[axis] != record.worldCenter.low[axis];
            changed |= old->halfExtents[axis] != record.halfExtents[axis];
        }
        if (changed)
            (void)db.leaves.Update(state.leaf, record);
        return true;
    }

    template <class Emit> void ForEachTicket(const RenderDatabase& db, Emit emit) const {
        for (const auto& [cell, index] : leaves_) {
            const auto leaf = states_[index].leaf;
            const Leaf* row = db.leaves.Get(leaf);
            if (row && row->range.y)
                emit(LeafTicket{cell,
                                leaf,
                                row->range.x,
                                row->range.y,
                                (row->range.z & LeafFlagBoundsComplete) != 0});
        }
    }

    const RenderDatabase* ticketDatabase_ = nullptr;
    uint64_t ticketRevision_ = 0;
    std::vector<LeafTicket> tickets_;
    std::map<LeafCell, uint32_t> leaves_;
    std::vector<LeafState> states_;
    std::array<uint32_t, 1024> recent_{};
    std::vector<uint32_t> free_;
    std::vector<Membership> membership_;
    std::vector<uint32_t> dirty_;
};

// Dense leaf view for the flat GPU classifier (#372,
// docs/gpu_scene_visibility_hierarchy_proposal.md). The slot-indexed
// Database.leaves table is repacked into a contiguous, ticket-ordered span so
// the classifier addresses leaves as rows[0..count-1] (one thread per leaf)
// instead of scanning the free-list slot space. Dense index i corresponds to
// tickets[i]; denseToSlot[i] recovers the leaf slot for the fused pass's
// generation validation. Each dense row carries its original generational
// identity so stale dense references are still rejected on the GPU.
struct DenseLeaves {
    std::span<Row<Leaf>> rows{};       // dense, ticket order
    std::span<uint32_t> denseToSlot{}; // dense index -> leaf slot
    uint32_t count = 0;
};

// Frame-arena scratch (consumed before frame reset). Fails closed (empty
// result) on a snapshot mismatch: a ticket whose leaf is missing or whose
// generation does not match must abort, never emit a partial dense array.
// An empty ticket set is a valid zero-leaf result, not an error.
[[nodiscard]] inline bool BuildDenseLeaves(const RenderDatabase& db,
                                           std::span<const LeafTicket> tickets,
                                           DenseLeaves& out) {
    if (tickets.empty()) {
        out = {};
        return true;
    }
    auto* rows = static_cast<Row<Leaf>*>(
        smvk::FrameArena().Allocate(tickets.size() * sizeof(Row<Leaf>), alignof(Row<Leaf>)));
    auto* slots = static_cast<uint32_t*>(
        smvk::FrameArena().Allocate(tickets.size() * sizeof(uint32_t), alignof(uint32_t)));
    for (size_t i = 0; i < tickets.size(); ++i) {
        if (!db.leaves.Contains(tickets[i].leaf)) {
            out = {};
            return false;
        }
        const uint32_t slot = tickets[i].leaf.slot;
        std::construct_at(rows + i, db.leaves.Rows()[slot]);
        slots[i] = slot;
    }
    out.rows = std::span<Row<Leaf>>(rows, tickets.size());
    out.denseToSlot = std::span<uint32_t>(slots, tickets.size());
    out.count = static_cast<uint32_t>(tickets.size());
    return true;
}

} // namespace tour::gpu_scene

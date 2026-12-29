// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// GPUIR candidate selection: CPU frustum-tests COARSE leaves and exports
// compact ranges. It does NOT touch individual instances on the hot path.
// The next compute stage consumes the member ranges and performs per-instance
// tests. Neither stage replaces GfxDraw/seed/HZB yet.

#include <Engine/Memory/arena.h>
#include <Engine/Renderer/gpu_scene_leaf.h>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace tour::gpu_scene {

inline constexpr uint32_t MaxPassedLeafRanges = 65536;
inline constexpr uint32_t MaxPassedInstanceCandidates = 1048576;
// Keep the same per-dispatch budget for the shared selection and its
// per-cascade retries. A larger shadow view spans multiple dispatches.
inline constexpr uint32_t MaxShadowBatchCandidates = 1048560u;
static_assert(MaxShadowBatchCandidates <= MaxPassedInstanceCandidates);

// Opt-in fused compact-count (candidate B): the cull workgroup publishes the
// per-64-candidate-group visible counts directly, so the separate
// compact-count kernel is skipped. Default OFF (the count kernel runs) until
// parity + performance are established. Read once; not toggled per frame.
inline bool GpuSceneFusedCount() {
    static const bool fused = [] {
        const char* e = std::getenv("TOURMALINE_GPU_SCENE_FUSED_COUNT");
        return e && e[0] == '1' && e[1] == '\0';
    }();
    return fused;
}

// Opt-in fused prefix-add + work-scatter (candidate C): the scatter computes
// localOffset + groupBase on the fly and the groups scan publishes the
// terminal total, so the separate prefix-add kernel is skipped. Default OFF
// (the add kernel runs) until parity + performance are established.
inline bool GpuSceneFusedWorkAdd() {
    static const bool fused = [] {
        const char* e = std::getenv("TOURMALINE_GPU_SCENE_FUSED_WORK_ADD");
        return e && e[0] == '1' && e[1] == '\0';
    }();
    return fused;
}

// Opt-in wave-aggregated atomic append (candidate E): the task/mesh group
// producer's count -> prefix-scan -> scatter chain collapses to a counter
// clear + one atomic-append dispatch. Default OFF (the atomics-free prefix
// runs) until parity + performance are established. Requires the append +
// clear kernels to be present; otherwise the prefix path is retained.
inline bool GpuSceneAtomicAppend() {
    static const bool enabled = [] {
        const char* e = std::getenv("TOURMALINE_GPU_SCENE_ATOMIC_APPEND");
        return e && e[0] == '1' && e[1] == '\0';
    }();
    return enabled;
}

// GPU binary-searches ranges[].members.z (candidateBase), then resolves
// leaves -> members -> instances using *generational* row references.
// GPU-compatible HLSL mirror: gpu_scene_instance_cull.cs.hlsl.
struct alignas(16) PassedInstanceRange {
    glm::uvec4 members{0u}; // x first LeafMember row, y count, z prefix, w reserved
    glm::uvec4 leaf{0u};    // x leaf slot, y leaf generation, z/w reserved
};
struct alignas(16) InstanceCullVerdict {
    glm::uvec4 value{InvalidIndex, 0u, 0u, 0u};
    // x instance slot, y generation, z visible, w bypass/error flags
};
static_assert(sizeof(PassedInstanceRange) == 32);
static_assert(sizeof(InstanceCullVerdict) == 16);

// Binary CPU/HLSL ABI. The first 128 bytes of the BDA view hold the
// frustum. Instance culling appends the PCF receiver planes using
// HierarchyCullGpuView. The push range stays unchanged.
//
// PACKING RULE (the all-zero-verdict bug): DXC packs a
// [[vk::push_constant]] ConstantBuffer<T> member at the next 8-byte
// boundary after vk::BufferPointer scalars - a following uint4 is NOT
// rounded up to 16. The C++ mirror must therefore pack TIGHT after an odd
// pointer run: 7 pointers end at 56, so counts sits at 56 (never
// alignas(16) here - that inserts 8 padding bytes the shader does not see
// and shifts every count the kernel reads).
struct InstanceCullGpuView {
    tour::DoubleFloat3 origin;
    glm::vec4 inwardPlanes[6]{};
};
struct InstanceCullGpuPush {
    uint64_t ranges = 0;
    uint64_t leaves = 0;
    uint64_t members = 0;
    uint64_t instances = 0;
    uint64_t meshes = 0;
    uint64_t view = 0;
    uint64_t verdicts = 0;
    glm::uvec4 counts{0u};
    glm::uvec4 counts2{0u};
    // Zero for validation/pass-all; nonzero BDA of per-instance slot ->
    // admitted generation. Only exact generation matches may rasterize.
    uint64_t ownerGenerations = 0;
    // Shadow-caster early-out (shadow passes only): xyz = main camera
    // forward (unit), w = the furthest visible view depth (m), or 0 to
    // disable. The CPU only sets w > 0 when the sun travels away from the
    // camera, so a caster deeper than w can never shadow a visible surface
    // and is culled before any HZB work.
    glm::vec4 shadowCullParams{0.0f, 0.0f, 0.0f, 0.0f};
    // BDA of a GpuSceneShadowHizView (per frame, shared across cascades).
    // Nonzero enables the swept-volume HZB occlusion test on shadow casters.
    uint64_t shadowHiz = 0;
    // BDA of the per-group visible-count buffer (GpuSceneGroupCounts). The
    // cull workgroup publishes the fused compact-count so the caller skips
    // the separate compact-count kernel. Created alongside the verdicts.
    uint64_t groupCounts = 0;
};
static_assert(sizeof(InstanceCullGpuView) == 128);
static_assert(offsetof(InstanceCullGpuView, inwardPlanes) == 32);
static_assert(sizeof(InstanceCullGpuPush) == 128);
static_assert(offsetof(InstanceCullGpuPush, counts) == 56);
static_assert(offsetof(InstanceCullGpuPush, counts2) == 72);
static_assert(offsetof(InstanceCullGpuPush, ownerGenerations) == 88);
static_assert(offsetof(InstanceCullGpuPush, shadowCullParams) == 96);
static_assert(offsetof(InstanceCullGpuPush, shadowHiz) == 112);
static_assert(offsetof(InstanceCullGpuPush, groupCounts) == 120);

// Shadow-caster HZB occlusion context (one per frame, shared across all
// cascades). The cascade cull projects each caster's swept shadow volume
// (its bounding sphere extruded along the sun) into the MAIN view and tests
// it against the reversed-Z MIN pyramid; a fully-occluded swept volume casts
// no visible shadow and the caster is dropped. HLSL mirror:
// GpuSceneShadowHizView in gpu_scene_instance_cull.cs.hlsl.
struct GpuSceneShadowHizView {
    glm::mat4 mainViewProj{1.0f};   // main view, camera-relative VP (Y-flipped)
    glm::vec4 sunDirAndSweep{0.0f}; // xyz = light dir (unit, sun->scene), w = sweep cap (m)
    glm::vec4 depthRange{0.0f};     // x = near clip (m), y = furthest visible depth (m)
    glm::uvec4 hzbDesc{0u};         // x width, y height, z mips, w valid (0 = off)
    uint64_t hzb = 0;               // HZB buffer BDA
    uint32_t pad0 = 0;
    uint32_t pad1 = 0;
};
static_assert(sizeof(GpuSceneShadowHizView) == 128);
static_assert(offsetof(GpuSceneShadowHizView, hzb) == 112);

struct RelativeFrustum {
    // The origin and six inward half-spaces must be in the SAME frame as
    // the shaders' per-view origin. Planes: dot(normal, relative) + w >= 0.
    glm::dvec3 originWorld{0.0};
    std::array<glm::dvec4, 6> planes{};

    [[nodiscard]] bool Valid() const {
        for (int k = 0; k < 3; ++k)
            if (!std::isfinite(originWorld[k]))
                return false;
        for (const auto& p : planes) {
            for (int k = 0; k < 4; ++k)
                if (!std::isfinite(p[k]))
                    return false;
            // A disabled infinite-far plane is (0,0,0,+1e30).
            // Zero normal + positive w rejects nothing; zero plane
            // with w<=0 is malformed, not a valid cull frustum.
            if (!(glm::dot(glm::dvec3(p), glm::dvec3(p)) > 1e-20) && !(p.w > 0.0))
                return false;
        }
        return true;
    }
};

enum class CandidateStatus : uint32_t { Ok, InvalidView, InvalidSnapshot, CapacityExceeded };
// An overflow is recoverable with narrower frusta. A corrupt snapshot or
// invalid view must stay on the direct path even when retry is forced.
[[nodiscard]] constexpr bool SelectShadowLeavesPerCascade(CandidateStatus status,
                                                          bool force,
                                                          bool disableRetry) {
    return status == CandidateStatus::CapacityExceeded ? !disableRetry
                                                       : status == CandidateStatus::Ok && force;
}
enum class CandidateMode : uint32_t {
    Frustum,
    PassAll // debug/parity: identical candidates, no coarse rejection
};
struct CandidateSelection {
    CandidateStatus status = CandidateStatus::Ok;
    std::vector<PassedInstanceRange> ranges;
    uint32_t candidateCount = 0;
    uint32_t rejectedLeaves = 0;
    uint32_t unculledLeaves = 0; // incomplete bounds => must pass
    [[nodiscard]] bool Valid() const {
        return status == CandidateStatus::Ok;
    }
};

namespace leaf_detail {
struct LeafGroup {
    static constexpr size_t Width = 16;
    glm::dvec3 center{}, extents{};
    bool complete = false;
};

inline bool ValidLeafBox(glm::dvec3 center, glm::dvec3 extents) {
    for (int k = 0; k < 3; ++k)
        if (!std::isfinite(center[k]) || !std::isfinite(extents[k]) || extents[k] < 0.0)
            return false;
    return true;
}
inline bool PossibleLeafBox(glm::dvec3 center, glm::dvec3 extents, const RelativeFrustum& view) {
    for (const auto& p : view.planes) {
        const glm::dvec3 n(p);
        const double reach = glm::dot(glm::abs(n), extents);
        const double signedDistance = glm::dot(n, center) + p.w;
        if (!std::isfinite(signedDistance) || !std::isfinite(reach))
            return true;
        // Outward slack for finite float32 leaf bounds/view reconstruction.
        // The actual future render-view guard is an additional dilation.
        const double slack = 0.01 + 2e-6 * (std::abs(signedDistance) + reach + 1.0);
        if (signedDistance + reach < -slack)
            return false;
    }
    return true;
}

} // namespace leaf_detail

[[nodiscard]] inline bool PossibleLeafInFrustum(const Leaf& leaf, const RelativeFrustum& view) {
    // Fail open: invalid/incomplete bounds must NEVER drop geometry.
    if ((leaf.range.z & LeafFlagBoundsComplete) == 0)
        return true;
    const glm::dvec3 center = tour::JoinDoubleFloat(leaf.worldCenter) - view.originWorld;
    const glm::dvec3 extents(leaf.halfExtents);
    return !leaf_detail::ValidLeafBox(center, extents) ||
           leaf_detail::PossibleLeafBox(center, extents, view);
}

// The selector processes one ticket per CPU leaf, not each instance.
// Missing/incomplete bounds bypass group culling, retaining members for
// GPU validation. A bad snapshot or capacity overflow aborts the ENTIRE
// selection: callers must fall back to the legacy draw path.
[[nodiscard]] inline CandidateSelection SelectPassedInstanceRanges(
    const RenderDatabase& db,
    std::span<const LeafTicket> tickets,
    const RelativeFrustum& view,
    CandidateMode mode = CandidateMode::Frustum,
    uint32_t maxRanges = MaxPassedLeafRanges,
    uint32_t maxCandidates = MaxPassedInstanceCandidates) {
    CandidateSelection out{};
    const auto fail = [&](CandidateStatus error) {
        out = {};
        out.status = error;
        return out;
    };
    if (mode == CandidateMode::Frustum && !view.Valid())
        return fail(CandidateStatus::InvalidView);
    maxRanges = std::min(maxRanges, MaxPassedLeafRanges);
    maxCandidates = std::min(maxCandidates, MaxPassedInstanceCandidates);

    std::set<std::pair<uint32_t, uint32_t>> seen;
    for (const LeafTicket& ticket : tickets) {
        if (!ticket.leaf || !seen.emplace(ticket.leaf.slot, ticket.leaf.generation).second)
            return fail(CandidateStatus::InvalidSnapshot);
        const Leaf* leaf = db.leaves.Get(ticket.leaf);
        if (!leaf || leaf->range.x != ticket.firstMember || leaf->range.y != ticket.memberCount ||
            ticket.memberCount == 0 ||
            uint64_t(ticket.firstMember) + ticket.memberCount > db.leafMembers.Size())
            return fail(CandidateStatus::InvalidSnapshot);
        const bool safe = (leaf->range.z & LeafFlagBoundsComplete) != 0;
        if (!safe)
            ++out.unculledLeaves;
        if (mode == CandidateMode::Frustum && safe && !PossibleLeafInFrustum(*leaf, view)) {
            ++out.rejectedLeaves;
            continue;
        }
        if (out.ranges.size() >= maxRanges ||
            uint64_t(out.candidateCount) + ticket.memberCount > maxCandidates)
            return fail(CandidateStatus::CapacityExceeded);
        PassedInstanceRange range{};
        range.members = glm::uvec4(ticket.firstMember, ticket.memberCount, out.candidateCount, 0u);
        range.leaf = glm::uvec4(ticket.leaf.slot, ticket.leaf.generation, 0u, 0u);
        out.ranges.push_back(range);
        out.candidateCount += ticket.memberCount;
    }
    return out;
}

// No-heap production candidate selector. All scratch and output ranges
// belong to FrameArena; the caller must consume them before frame reset.
// Duplicate leaf identities and all snapshot errors fail closed at the
// selection level, enabling the renderer's complete legacy fallback.
struct FrameCandidateSelection {
    CandidateStatus status = CandidateStatus::Ok;
    std::span<const PassedInstanceRange> ranges{};
    uint32_t candidateCount = 0;
    uint32_t rejectedLeaves = 0;
    uint32_t unculledLeaves = 0;
    [[nodiscard]] bool Valid() const {
        return status == CandidateStatus::Ok;
    }
};

namespace leaf_detail {
[[nodiscard]] inline FrameCandidateSelection SelectCheckedLeaves(
    const RenderDatabase& db,
    std::span<const LeafTicket> tickets,
    const RelativeFrustum& view,
    CandidateMode mode,
    uint32_t maxRanges,
    uint32_t maxCandidates,
    std::span<const LeafGroup> groups = {}) {
    FrameCandidateSelection out{};
    const size_t capacity = std::min<size_t>(tickets.size(), maxRanges);
    auto* ranges = capacity
                       ? static_cast<PassedInstanceRange*>(smvk::FrameArena().Allocate(
                             capacity * sizeof(PassedInstanceRange), alignof(PassedInstanceRange)))
                       : nullptr;
    size_t used = 0;
    for (size_t i = 0; i < tickets.size();) {
        if (!groups.empty() && i % LeafGroup::Width == 0) {
            const auto& group = groups[i / LeafGroup::Width];
            if (group.complete &&
                !PossibleLeafBox(group.center - view.originWorld, group.extents, view)) {
                const auto n = std::min(LeafGroup::Width, tickets.size() - i);
                out.rejectedLeaves += uint32_t(n);
                i += n;
                continue;
            }
        }
        const auto& ticket = tickets[i++];
        const Leaf* leaf = db.leaves.Get(ticket.leaf);
        if (!leaf || leaf->range.x != ticket.firstMember || leaf->range.y != ticket.memberCount ||
            ticket.memberCount == 0 ||
            uint64_t(ticket.firstMember) + ticket.memberCount > db.leafMembers.Size())
            return {CandidateStatus::InvalidSnapshot};
        const bool safe = (leaf->range.z & LeafFlagBoundsComplete) != 0;
        if (!safe)
            ++out.unculledLeaves;
        if (mode == CandidateMode::Frustum && safe && !PossibleLeafInFrustum(*leaf, view)) {
            ++out.rejectedLeaves;
            continue;
        }
        if (used >= capacity || uint64_t(out.candidateCount) + ticket.memberCount > maxCandidates)
            return {CandidateStatus::CapacityExceeded};
        PassedInstanceRange range{};
        range.members = glm::uvec4(ticket.firstMember, ticket.memberCount, out.candidateCount, 0u);
        range.leaf = glm::uvec4(ticket.leaf.slot, ticket.leaf.generation, 0u, 0u);
        std::construct_at(ranges + used++, range);
        out.candidateCount += ticket.memberCount;
    }
    out.ranges = std::span<const PassedInstanceRange>(ranges, used);
    return out;
}
} // namespace leaf_detail

[[nodiscard]] inline FrameCandidateSelection SelectPassedInstanceRangesFrame(
    const RenderDatabase& db,
    std::span<const LeafTicket> tickets,
    const RelativeFrustum& view,
    CandidateMode mode = CandidateMode::Frustum,
    uint32_t maxRanges = MaxPassedLeafRanges,
    uint32_t maxCandidates = MaxPassedInstanceCandidates) {
    const auto fail = [&](CandidateStatus error) {
        FrameCandidateSelection failed{};
        failed.status = error;
        return failed;
    };
    if (mode == CandidateMode::Frustum && !view.Valid())
        return fail(CandidateStatus::InvalidView);
    maxRanges = std::min(maxRanges, MaxPassedLeafRanges);
    maxCandidates = std::min(maxCandidates, MaxPassedInstanceCandidates);

    // Validate the entire input before splitting an overflowing shadow batch.
    // Only one generation per slot can be live. Get below still checks each
    // generation. A slot bitmap preserves ticket order without sorting every
    // camera and cascade. Bound scratch by the ticket count for sparse slices.
    const size_t slots = db.leaves.Size();
    const size_t words = (slots + 63) / 64;
    if (tickets.size() > slots)
        return fail(CandidateStatus::InvalidSnapshot);
    if (!tickets.empty() && words <= tickets.size()) {
        auto* seen =
            static_cast<uint64_t*>(smvk::FrameArena().Allocate(words * sizeof(uint64_t), 16));
        std::fill_n(seen, words, uint64_t{0});
        for (const auto& ticket : tickets) {
            const auto id = ticket.leaf;
            if (!id || id.slot >= slots)
                return fail(CandidateStatus::InvalidSnapshot);
            auto& word = seen[id.slot / 64];
            const uint64_t bit = uint64_t{1} << (id.slot % 64);
            if (word & bit)
                return fail(CandidateStatus::InvalidSnapshot);
            word |= bit;
        }
    } else if (!tickets.empty()) {
        auto* keys = static_cast<uint32_t*>(
            smvk::FrameArena().Allocate(tickets.size() * sizeof(uint32_t), 16));
        for (size_t i = 0; i < tickets.size(); ++i) {
            const auto id = tickets[i].leaf;
            if (!id || id.slot >= slots)
                return fail(CandidateStatus::InvalidSnapshot);
            keys[i] = id.slot;
        }
        std::sort(keys, keys + tickets.size());
        if (std::adjacent_find(keys, keys + tickets.size()) != keys + tickets.size())
            return fail(CandidateStatus::InvalidSnapshot);
    }

    return leaf_detail::SelectCheckedLeaves(db, tickets, view, mode, maxRanges, maxCandidates);
}

// Consecutive tickets are ordered by 64 m cell. Bound small runs so a
// camera or sun view can reject distant rows without touching each leaf.
// Only a successful full selection certifies a publication. Arbitrary
// ticket spans (including overflow retries) always use the checked path.
class PublishedLeafIndex {
  public:
    void Clear() {
        key_ = {};
        checkedViews_ = 0;
        groups_.clear();
    }

    [[nodiscard]] FrameCandidateSelection Select(
        const RenderDatabase& db,
        LeafRegistry& registry,
        const RelativeFrustum& view,
        uint32_t maxRanges = MaxPassedLeafRanges,
        uint32_t maxCandidates = MaxPassedInstanceCandidates) {
        const auto tickets = registry.PublishedTickets(db);
        const Key key{&db,
                      &registry,
                      db.leaves.Revision(),
                      db.leafMembers.Revision(),
                      tickets.data(),
                      tickets.size()};
        if (key != key_)
            Clear();
        // Camera and cascades commonly share two calls in a frame. Avoid
        // rebuilding the index if the publication changes on every tick.
        if (checkedViews_ < 2 || tickets.size() < 256) {
            auto out = SelectPassedInstanceRangesFrame(
                db, tickets, view, CandidateMode::Frustum, maxRanges, maxCandidates);
            if (out.Valid() && tickets.size() >= 256) {
                key_ = key;
                ++checkedViews_;
            }
            return out;
        }
        if (!view.Valid())
            return {CandidateStatus::InvalidView};
        if (groups_.empty())
            Build(db, tickets);
        return leaf_detail::SelectCheckedLeaves(
            db,
            tickets,
            view,
            CandidateMode::Frustum,
            std::min(maxRanges, MaxPassedLeafRanges),
            std::min(maxCandidates, MaxPassedInstanceCandidates),
            groups_);
    }

  private:
    struct Key {
        const RenderDatabase* database{};
        const LeafRegistry* registry{};
        uint64_t leaves{}, members{};
        const LeafTicket* tickets{};
        size_t count{};
        bool operator==(const Key&) const = default;
    };
    void Build(const RenderDatabase& db, std::span<const LeafTicket> tickets) {
        constexpr size_t width = leaf_detail::LeafGroup::Width;
        groups_.resize((tickets.size() + width - 1) / width);
        for (size_t i = 0; i < tickets.size(); i += width) {
            auto& group = groups_[i / width];
            glm::dvec3 lo(std::numeric_limits<double>::max()), hi(-lo);
            group.complete = true;
            for (const auto& t : tickets.subspan(i, std::min(width, tickets.size() - i))) {
                const auto& leaf = *db.leaves.Get(t.leaf);
                const auto center = tour::JoinDoubleFloat(leaf.worldCenter);
                const glm::dvec3 extent(leaf.halfExtents);
                if (!t.boundsComplete || !leaf_detail::ValidLeafBox(center, extent)) {
                    group.complete = false;
                    break;
                }
                lo = glm::min(lo, center - extent);
                hi = glm::max(hi, center + extent);
            }
            if (group.complete) {
                group.center = (lo + hi) * 0.5;
                // Enclose the child bounds even when far from world zero.
                const auto rounding = (glm::abs(lo) + glm::abs(hi) + 1.0) *
                                      (32.0 * std::numeric_limits<double>::epsilon());
                group.extents = (hi - lo) * 0.5 + rounding;
            }
        }
    }
    Key key_;
    unsigned checkedViews_ = 0;
    std::vector<leaf_detail::LeafGroup> groups_;
};

// Retry a validated but oversized view as independent, complete leaf lists.
// Each dispatch gets a zero-based candidate prefix. Never split one leaf:
// the GPU checks its member range against the database exactly. Keep the
// original ticket order and reject duplicate identities even across batches.
template <typename Batches>
[[nodiscard]] inline CandidateStatus SelectShadowBatchesFrame(
    const RenderDatabase& db,
    std::span<const LeafTicket> tickets,
    const RelativeFrustum& view,
    Batches& batches,
    uint32_t maxRanges = MaxPassedLeafRanges,
    uint32_t maxCandidates = MaxShadowBatchCandidates) {
    batches.clear();
    const auto select = [&](auto&& recurse, std::span<const LeafTicket> span) -> CandidateStatus {
        const auto part = SelectPassedInstanceRangesFrame(
            db, span, view, CandidateMode::Frustum, maxRanges, maxCandidates);
        if (part.Valid()) {
            if (part.candidateCount)
                batches.push_back(part);
            return CandidateStatus::Ok;
        }
        // Selection validates all ticket IDs before testing capacity.
        if (part.status != CandidateStatus::CapacityExceeded || span.size() < 2)
            return part.status;
        const size_t middle = span.size() / 2;
        const auto left = recurse(recurse, span.first(middle));
        return left == CandidateStatus::Ok ? recurse(recurse, span.subspan(middle)) : left;
    };
    const auto status = select(select, tickets);
    if (status != CandidateStatus::Ok)
        batches.clear();
    return status;
}

// CPU-only per-instance reference oracle for validation of the GPU kernel.
// It inspects a single candidate, not a hot-path prerequisite of leaf cull.
// Invalid generational handles are rejected; incomplete geometry bounds
// conservatively pass (the later renderer must resolve residency/LOD).
[[nodiscard]] inline bool ReferenceInstanceVisible(const RenderDatabase& db,
                                                   Handle<Instance> id,
                                                   const RelativeFrustum& view) {
    const Instance* inst = db.instances.Get(id);
    if (!inst)
        return false;
    if (!view.Valid())
        return true;
    if (inst->refs.x >= db.meshes.Rows().size())
        return true; // unknown geometry cannot justify occlusion
    const auto& mesh = db.meshes.Rows()[inst->refs.x];
    if (!mesh.identity.y || mesh.identity.x != inst->refs.y ||
        (mesh.value.flags & MeshFlagCompleteBounds) == 0)
        return true;

    const glm::dvec3 translation = tour::JoinDoubleFloat(inst->worldPosition) - view.originWorld;
    const glm::dvec3 bx(inst->basisX), by(inst->basisY), bz(inst->basisZ);
    const glm::dvec3 local(inst->localSphere);
    const glm::dvec3 center = translation + bx * local.x + by * local.y + bz * local.z;
    const double localRadius = inst->localSphere.w;
    if (!std::isfinite(localRadius) || localRadius < 0.0)
        return true;
    for (int k = 0; k < 3; ++k)
        if (!std::isfinite(center[k]))
            return true;

    for (const auto& p : view.planes) {
        const double signedDistance = glm::dot(glm::dvec3(p), center) + p.w;
        if (!std::isfinite(signedDistance))
            return true;
        if (signedDistance >= 0.0)
            continue;
        // Match GpuScenePlaneReach in gpu_scene_cull_view.hlsli. Project
        // the transformed sphere onto this plane's normal. The looser
        // all-directions bound used to build leaves overestimates even
        // an identity transform by sqrt(3), producing false mismatches.
        const glm::dvec3 normal(p);
        const glm::dvec3 axis(glm::dot(bx, normal), glm::dot(by, normal), glm::dot(bz, normal));
        const double reach = localRadius * glm::length(axis);
        if (!std::isfinite(reach))
            return true;
        const double slack = 0.02 + 2e-6 * (std::abs(signedDistance) + reach + 1.0);
        if (signedDistance < -(reach + slack))
            return false;
    }
    return true;
}

} // namespace tour::gpu_scene

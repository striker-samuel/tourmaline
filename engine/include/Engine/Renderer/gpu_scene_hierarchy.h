// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Hierarchical instancing. Select whole placements once for all views,
// then expand compact ranges and cull individual rows per view on the GPU.
#include <Engine/Renderer/gpu_scene_candidates.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>
#include <vector>

// The HLSL push-constant blocks use scalar (4-byte) layout, so the C++ count
// fields are uint32_t[4] (NOT glm::uvec4, which is 16-aligned and would pad
// the block out of step with the shader).

#include <cstddef>
#include <cstdint>

namespace tour::gpu_scene {

// HLSL uint2. During expansion, start is relative to the synthetic rows.
struct HierarchyRange {
    uint32_t slot;
    uint32_t start;
};
static_assert(sizeof(HierarchyRange) == 8);

// A placement owns a sphere centred on its origin. Scale first, then rotate.
// The root-local box includes the transformed mesh spheres of every child.
[[nodiscard]] inline double HierarchyRadius(const HierarchyInstance& p) {
    const glm::dvec3 lo(p.boundsMin), hi(p.boundsMax);
    if (!glm::all(glm::lessThanEqual(lo, hi)))
        return std::numeric_limits<double>::infinity();
    return glm::length(glm::max(glm::abs(lo), glm::abs(hi)) * glm::dvec3(p.scale));
}

[[nodiscard]] inline bool HierarchySphereInView(glm::dvec3 position,
                                                double radius,
                                                const RelativeFrustum& view) {
    if (!std::isfinite(radius))
        return true;
    const auto relative = position - view.originWorld;
    for (const auto& plane : view.planes) {
        const glm::dvec3 normal(plane);
        const double distance = glm::dot(normal, relative) + plane.w;
        const double reach = radius * glm::length(normal);
        const double slack = 0.02 + 2e-6 * (std::abs(distance) + reach + 1.0);
        if (distance + reach < -slack)
            return false;
    }
    return true;
}

[[nodiscard]] inline bool HierarchyMayContribute(const HierarchyInstance& p,
                                                 std::span<const RelativeFrustum> views) {
    const double radius = HierarchyRadius(p);
    return views.empty() || std::any_of(views.begin(), views.end(), [&](const auto& view) {
               return HierarchySphereInView(glm::dvec3(p.translate), radius, view);
           });
}

// If this tile contains an entire camera slice, receivers in that slice
// will find a valid sample at or before this tile. Test all eight corners
// against all six light planes, including the receiver normal offset.
// On any uncertainty leave the next cascade open toward the camera.
[[nodiscard]] inline bool HierarchyTileCoversSlice(const RelativeFrustum& camera,
                                                   const RelativeFrustum& tile,
                                                   glm::dvec4 depth,
                                                   double start,
                                                   double end,
                                                   double margin) {
    if (!camera.Valid() || !tile.Valid() || camera.originWorld != tile.originWorld ||
        !(start >= 0.0 && end > start) || !(margin >= 0.0))
        return false;
    for (int x : {0, 1})
        for (int y : {2, 3}) {
            const auto& a = camera.planes[x];
            const auto& b = camera.planes[y];
            // Intersect two camera side planes and the view-depth plane.
            const glm::dmat3 rows =
                glm::transpose(glm::dmat3(glm::dvec3(a), glm::dvec3(b), glm::dvec3(depth)));
            if (!(std::abs(glm::determinant(rows)) > 1e-8))
                return false;
            const auto inverse = glm::inverse(rows);
            for (double d : {start, end}) {
                const auto corner = inverse * glm::dvec3(-a.w, -b.w, d - depth.w);
                for (const auto& p : tile.planes) {
                    const glm::dvec3 normal(p);
                    const double distance = glm::dot(normal, corner) + p.w;
                    if (!(distance > margin * glm::length(normal)))
                        return false;
                }
            }
        }
    return true;
}

// Sweep the camera's receiver volume toward the sun. For a caster at x,
// some point x + t * lightDir, t >= 0, must be inside every receiver plane.
// A negative slope sets an upper bound on t. Pairing it with each positive
// slope eliminates t and gives the silhouette planes of the swept volume.
// Only a guaranteed earlier sample can exclude the near side.
// The last cascade can be sampled beyond its camera split, but PCF
// receivers still have to fall inside the light tile's clip depth.
struct HierarchyReceiverHull {
    // At most six input planes. With k non-positive slopes there are at
    // most k original and k*(6-k) silhouette planes, at most 12 in total.
    std::array<glm::vec4, 12> planes{};
    uint32_t count = 0;
    uint32_t padding[3]{};

    [[nodiscard]] bool MayCast(glm::dvec3 relative, double radius) const {
        for (uint32_t i = 0; i < count; ++i) {
            const auto& p = planes[i];
            const double d = glm::dot(glm::dvec3(p), relative) + p.w;
            if (d + radius < -(0.02 + 2e-6 * (std::abs(d) + radius + 1.0)))
                return false;
        }
        return true;
    }
};
static_assert(offsetof(HierarchyReceiverHull, count) == 192);
static_assert(sizeof(HierarchyReceiverHull) == 208);

struct HierarchyCullGpuView {
    InstanceCullGpuView frustum;
    HierarchyReceiverHull receivers;
};
static_assert(offsetof(HierarchyCullGpuView, receivers) == 128);
static_assert(sizeof(HierarchyCullGpuView) == 336);

[[nodiscard]] inline HierarchyReceiverHull MakeHierarchyReceiverHull(
    const RelativeFrustum& camera,
    glm::dvec3 lightDir,
    glm::dvec4 viewDepth,
    double splitEnd,
    bool lastCascade,
    double guardWorld,
    double coveredDepth = 0.0,
    const RelativeFrustum* tile = nullptr) {
    HierarchyReceiverHull out{};
    const double length = glm::length(lightDir);
    if (!camera.Valid() || !std::isfinite(length) || length < 1e-6 || !std::isfinite(guardWorld) ||
        guardWorld < 0.0 || (!lastCascade && (!(splitEnd > 0) || !std::isfinite(splitEnd))))
        return out;

    lightDir /= length;
    auto bounds = camera.planes;
    int n = 4;
    if (!lastCascade) {
        bounds[n++] = glm::dvec4(0, 0, 0, splitEnd) - viewDepth;
    } else if (tile && tile->originWorld == camera.originWorld && tile->Valid()) {
        // Both SampleCascadeTile and SampleFogSunCSM reject z outside
        // (0,w). Use the plane that ends the ray, also for reversed Z.
        // Expand it BEFORE the sweep: a receiver just beyond it can
        // sample after normal bias. At grazing angles a small bias can
        // move the silhouette by much more than the filter footprint.
        for (int i : {4, 5}) {
            auto p = tile->planes[i];
            const double norm = glm::length(glm::dvec3(p));
            if (norm > 1e-8 && glm::dot(glm::dvec3(p), lightDir) < 0.0) {
                p.w += guardWorld * norm;
                bounds[n++] = p;
                break;
            }
        }
    }
    if (coveredDepth > 0.0 && std::isfinite(coveredDepth) &&
        (lastCascade || coveredDepth < splitEnd))
        bounds[n++] = viewDepth - glm::dvec4(0, 0, 0, coveredDepth);
    double slope[6]{};
    for (int i = 0; i < n; ++i) {
        const double norm = glm::length(glm::dvec3(bounds[i]));
        if (!(norm > 1e-8) || !std::isfinite(norm) || !std::isfinite(bounds[i].w))
            return {};
        bounds[i] /= norm;
        slope[i] = glm::dot(glm::dvec3(bounds[i]), lightDir);
    }
    const auto append = [&](glm::dvec4 p) {
        const double norm = glm::length(glm::dvec3(p));
        if (!(norm > 1e-8))
            return;
        p /= norm;
        p.w += guardWorld;
        if (std::abs(p.w) <= std::numeric_limits<float>::max())
            out.planes[out.count++] = glm::vec4(p);
    };
    for (int i = 0; i < n; ++i) {
        if (slope[i] > 0.0)
            continue;
        append(bounds[i]);
        if (slope[i] == 0.0)
            continue;
        for (int j = 0; j < n; ++j)
            if (slope[j] > 0.0)
                append(bounds[i] * slope[j] - bounds[j] * slope[i]);
    }
    return out;
}

// A topology snapshot of placement slots, never of the expanded meshes.
// A median split keeps leaf work bounded even for coincident placements.
// Preorder escape indices let a rejected node skip its entire subtree.
class HierarchySpatialIndex {
    struct Node {
        glm::dvec3 center, extent;
        uint32_t first, count, escape;
    };
    std::vector<Node> nodes_;
    std::vector<uint32_t> slots_;
    size_t snapshotSize_ = 0;
    uint32_t boundedCount_ = 0;

    void Build(std::span<const Row<HierarchyInstance>> rows, uint32_t first, uint32_t end) {
        glm::dvec3 lo(std::numeric_limits<double>::max()), hi(-lo);
        for (uint32_t i = first; i < end; ++i) {
            const auto& p = rows[slots_[i]].value;
            const glm::dvec3 center(p.translate);
            const double radius = HierarchyRadius(p);
            lo = glm::min(lo, center - radius);
            hi = glm::max(hi, center + radius);
        }
        const uint32_t root = uint32_t(nodes_.size());
        const glm::dvec3 extent = (hi - lo) * 0.5;
        nodes_.push_back({(lo + hi) * 0.5, extent, first, end - first, 0u});
        if (end - first > 16u) {
            nodes_[root].count = 0;
            const uint32_t mid = first + (end - first) / 2u;
            int axis = extent.y > extent.x ? 1 : 0;
            if (extent.z > extent[axis])
                axis = 2;
            std::nth_element(slots_.begin() + first,
                             slots_.begin() + mid,
                             slots_.begin() + end,
                             [&](uint32_t a, uint32_t b) {
                                 return rows[a].value.translate[axis] <
                                        rows[b].value.translate[axis];
                             });
            Build(rows, first, mid);
            Build(rows, mid, end);
        }
        nodes_[root].escape = uint32_t(nodes_.size());
    }

    static bool Intersects(const Node& node, const RelativeFrustum& view) {
        const auto center = node.center - view.originWorld;
        for (const auto& plane : view.planes) {
            const glm::dvec3 n(plane);
            const double d = glm::dot(n, center) + plane.w;
            const double reach = glm::dot(glm::abs(n), node.extent);
            if (d + reach < -(0.02 + 2e-6 * (std::abs(d) + reach + 1.0)))
                return false;
        }
        return true;
    }

  public:
    void Rebuild(std::span<const Row<HierarchyInstance>> rows) {
        nodes_.clear();
        slots_.clear();
        snapshotSize_ = rows.size();
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i].identity.y == 1u && rows[i].value.hierarchyCount)
                slots_.push_back(uint32_t(i));
        const auto split = std::partition(slots_.begin(), slots_.end(), [&](uint32_t slot) {
            const auto& p = rows[slot].value;
            return std::isfinite(HierarchyRadius(p)) && std::isfinite(p.translate.x) &&
                   std::isfinite(p.translate.y) && std::isfinite(p.translate.z);
        });
        boundedCount_ = uint32_t(split - slots_.begin());
        if (boundedCount_)
            Build(rows, 0u, boundedCount_);
    }

    [[nodiscard]] size_t SnapshotSize() const {
        return snapshotSize_;
    }

  private:
    // Only Select calls Query, after checking the mask width and all views.
    friend struct HierarchySelection;
    template <class Visit> void Query(std::span<const RelativeFrustum> views, Visit visit) const {
        for (size_t i = 0; i < nodes_.size();) {
            const auto& node = nodes_[i];
            uint32_t mask = 0;
            for (size_t v = 0; v < views.size(); ++v)
                if (Intersects(node, views[v]))
                    mask |= 1u << v;
            if (!mask) {
                i = node.escape;
                continue;
            }
            for (uint32_t k = 0; k < node.count; ++k)
                visit(slots_[node.first + k], mask);
            ++i;
        }
        for (size_t i = boundedCount_; i < slots_.size(); ++i)
            visit(slots_[i], UINT32_MAX);
    }
};

// The per-view table reuses the uint2 range layout. Here slot is an expanded
// row and start is its dense candidate index. Adjacent runs coalesce.
struct HierarchyView {
    uint32_t first = 0, rangeCount = 0, candidates = 0;
};

struct HierarchySelection {
    std::vector<HierarchyRange> ranges;
    std::vector<HierarchyRange> viewRanges;
    uint32_t totalRows = 0;
    uint32_t uniformStride = 0;
    uint32_t overflow = 0;
    uint32_t testedPlacements = 0;

    [[nodiscard]] HierarchyView View(size_t index) const {
        return index < views_.size() ? views_[index] : HierarchyView{0, 0, totalRows};
    }

    // Persistent slots retain their identities. The work limit applies to
    // this frame's emitted rows, never to the size of the authored world.
    [[nodiscard]] bool Select(std::span<const Row<HierarchyInstance>> placements,
                              std::span<const RelativeFrustum> views,
                              uint32_t persistent,
                              uint32_t limit = MaxPassedInstanceCandidates,
                              const HierarchySpatialIndex* spatial = nullptr,
                              std::span<const HierarchyReceiverHull> receivers = {}) {
        hits_.clear();
        ranges.clear();
        views_.clear();
        viewRanges.clear();
        totalRows = uniformStride = overflow = testedPlacements = 0;
        if (persistent > limit || placements.size() > UINT32_MAX)
            return false;
        const bool validViews =
            std::all_of(views.begin(), views.end(), [](const auto& v) { return v.Valid(); });
        const bool useMasks = validViews && !views.empty() && views.size() <= 32;
        uint64_t required = persistent;
        const auto test = [&](uint32_t slot, uint32_t possible) {
            const auto& row = placements[slot];
            if (row.identity.y != 1u || !row.value.hierarchyCount)
                return;
            ++testedPlacements;
            uint32_t mask = 0;
            if (useMasks) {
                const double radius = HierarchyRadius(row.value);
                const glm::dvec3 center(row.value.translate);
                for (size_t v = 0; v < views.size(); ++v)
                    if ((possible & (1u << v)) && HierarchySphereInView(center, radius, views[v]) &&
                        (v >= receivers.size() ||
                         receivers[v].MayCast(center - views[v].originWorld, radius)))
                        mask |= 1u << v;
                if (!mask)
                    return;
            } else if (validViews && !HierarchyMayContribute(row.value, views)) {
                return;
            }
            hits_.push_back({slot, mask});
            required += row.value.hierarchyCount;
        };
        const bool indexed = useMasks && spatial && spatial->SnapshotSize() == placements.size();
        if (indexed)
            spatial->Query(views, test);
        else
            for (size_t slot = 0; slot < placements.size(); ++slot)
                test(uint32_t(slot), UINT32_MAX);

        // Preserve the original expanded order and nearest-first overflow policy.
        if (required > limit && validViews && !views.empty()) {
            const auto distance = [&](uint32_t slot) {
                const auto d =
                    glm::dvec3(placements[slot].value.translate) - views.front().originWorld;
                const double squared = glm::dot(d, d);
                return std::isfinite(squared) ? squared : 0.0;
            };
            std::sort(hits_.begin(), hits_.end(), [&](auto a, auto b) {
                const double da = distance(a.slot), db = distance(b.slot);
                return da == db ? a.slot < b.slot : da < db;
            });
        } else if (indexed) {
            std::sort(hits_.begin(), hits_.end(), [](auto a, auto b) { return a.slot < b.slot; });
        }
        totalRows = persistent;
        // Compact masks alongside the admitted placement ranges.
        for (const auto hit : hits_) {
            const uint32_t count = placements[hit.slot].value.hierarchyCount;
            if (count > limit - totalRows) {
                ++overflow;
                continue;
            }
            if (ranges.empty())
                uniformStride = count;
            else if (count != uniformStride)
                uniformStride = 0;
            hits_[ranges.size()] = hit;
            ranges.push_back({hit.slot, totalRows - persistent});
            totalRows += count;
        }
        if (useMasks)
            for (size_t v = 0; v < views.size(); ++v)
                BuildView(persistent, 1u << v);
        return totalRows != 0;
    }

  private:
    struct Hit {
        uint32_t slot, mask;
    };
    std::vector<Hit> hits_;
    std::vector<HierarchyView> views_;

    void BuildView(uint32_t persistent, uint32_t bit) {
        const uint32_t first = uint32_t(viewRanges.size());
        uint32_t candidates = persistent;
        if (persistent)
            viewRanges.push_back({0u, 0u});
        bool contiguous = persistent != 0;
        for (size_t i = 0; i < ranges.size(); ++i) {
            if (!(hits_[i].mask & bit)) {
                contiguous = false;
                continue;
            }
            const uint32_t slot = persistent + ranges[i].start;
            if (!contiguous)
                viewRanges.push_back({slot, candidates});
            const uint32_t end =
                i + 1 < ranges.size() ? persistent + ranges[i + 1].start : totalRows;
            candidates += end - slot;
            contiguous = true;
        }
        // No mapping needed for an unbroken prefix. Empty views use the
        // full cull so the pass still publishes empty indirect commands.
        if (!candidates || (viewRanges.size() == first + 1u && viewRanges[first].slot == 0u))
            viewRanges.resize(first);
        views_.push_back(
            {first, uint32_t(viewRanges.size()) - first, candidates ? candidates : totalRows});
    }
};

// HLSL: GpuSceneHierarchyExpandPush. placements + nodes + ranges + persistent
// + expanded BDAs, then countsInfo (x range count, y uniform stride or 0, z persistent rows, w
// total rows).
struct HierarchyExpandPush {
    uint64_t placements = 0;
    uint64_t nodes = 0;
    uint64_t ranges = 0;
    uint64_t persistent = 0;
    uint64_t expanded = 0;
    uint32_t countsInfo[4] = {0u, 0u, 0u, 0u};
};
static_assert(sizeof(HierarchyExpandPush) == 56);
static_assert(offsetof(HierarchyExpandPush, countsInfo) == 40);

// HLSL: expanded rows, verdicts, view and optional dense-to-expanded runs.
// counts = expanded slots, candidate count, shadow filter, run count.
struct HierarchyInstanceCullPush {
    uint64_t instances = 0;
    uint64_t verdicts = 0;
    uint64_t view = 0;
    uint64_t ranges = 0;
    uint32_t counts[4] = {0u, 0u, 0u, 0u};
};
static_assert(sizeof(HierarchyInstanceCullPush) == 48);
static_assert(offsetof(HierarchyInstanceCullPush, counts) == 32);

// Both arrays occupy the acquired flight's range buffer. No address is
// dereferenced for a dense prefix (rangeCount == 0).
[[nodiscard]] inline HierarchyInstanceCullPush MakeHierarchyCullPush(
    uint64_t expanded,
    uint64_t verdicts,
    uint64_t view,
    uint64_t ranges,
    const HierarchySelection& selection,
    HierarchyView window,
    bool shadow) {
    const uint64_t runs = window.rangeCount ? ranges + (selection.ranges.size() + window.first) *
                                                           sizeof(HierarchyRange)
                                            : 0u;
    return {expanded,
            verdicts,
            view,
            runs,
            {selection.totalRows, window.candidates, shadow ? 1u : 0u, window.rangeCount}};
}

} // namespace tour::gpu_scene

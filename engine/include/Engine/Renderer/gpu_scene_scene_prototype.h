// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
// Hierarchical (sub-hierarchy) instancing reference oracle.
//
// DISTINCT from the PLACEMENT instancer (Engine/Placement: point-cloud /
// single-surface prototypes, no hierarchy). This instancer reuses a CONTIGUOUS
// RANGE of the node hierarchy across many placements — a grid's 1024 identical
// cells are one shared [hierarchyStart, +count) node range plus 1024 placement
// records. The GPU resolves worldTransform = placement * localTransform
// (localTransform = the node's own transform within the range) instead of
// reading a pre-baked per-cell world basis.
//
// Device-free composition, validation and range publication. The raster
// ownership and GPU expansion/dispatch are deliberately not part of this helper.

#include <Engine/Renderer/gpu_scene.h>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <span>
#include <vector>

namespace tour::gpu_scene::hierarchy {

inline constexpr uint32_t Invalid = UINT32_MAX;

using HierarchyInstance = tour::gpu_scene::HierarchyInstance;

// Compose the placement matrix: T * Rx * Ry * Rz * S (rotate in Euler degrees).
// This is the "instance transform" the GPU multiplies by the node's local
// transform to get world: world = placement * local.
[[nodiscard]] inline glm::dmat4 ComposePlacement(const HierarchyInstance& inst) {
    glm::dmat4 m(1.0);
    m = glm::translate(m, glm::dvec3(inst.translate));
    m = glm::rotate(m, glm::radians(double(inst.rotate.x)), glm::dvec3(1.0, 0.0, 0.0));
    m = glm::rotate(m, glm::radians(double(inst.rotate.y)), glm::dvec3(0.0, 1.0, 0.0));
    m = glm::rotate(m, glm::radians(double(inst.rotate.z)), glm::dvec3(0.0, 0.0, 1.0));
    m = glm::scale(m, glm::dvec3(inst.scale));
    return m;
}

// The same multiplication order is used by GpuSceneComposeHierarchyInstance
// in gpu_scene.hlsli. Keep local translations in double until the final split.
[[nodiscard]] inline glm::dmat4 ComposeWorld(const HierarchyInstance& placement,
                                             const HierarchyTransform& transform) {
    return ComposePlacement(placement) * glm::dmat4(transform.local);
}

// A source range is only directly addressable when EVERY mapped slot is live
// and consecutive. Resolve the placeholder separately: merged - 1 is not an
// identity after page merges or slot reuse.
[[nodiscard]] inline bool MapContiguousRange(const uint32_t* mapped,
                                              size_t mappedCount,
                                              uint32_t start,
                                              uint32_t count,
                                              size_t worldCount,
                                              uint32_t& root,
                                              uint32_t& first) {
    if (!mapped || start == 0u || start >= mappedCount || count == 0u ||
        count > mappedCount - start)
        return false;
    root = mapped[start - 1u];
    first = mapped[start];
    if (root == Invalid || first == Invalid || root >= worldCount ||
        first >= worldCount || count > worldCount - first ||
        uint64_t(first) + count > Invalid ||
        (root >= first && root - first < count))
        return false;
    for (uint32_t k = 0; k < count; ++k)
        if (mapped[start + k] != first + k)
            return false;
    return true;
}

// The current authored record carries local TRS, not an arbitrary parent
// affine. A transformed parent or edited root must retain flat ownership
// rather than publish a placement whose matrix cannot reconstruct the world.
[[nodiscard]] inline bool PlacementMatchesRoot(const HierarchyInstance& placement,
                                                const glm::dmat4& root) {
    const glm::dmat4 expected = ComposePlacement(placement);
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            const double tolerance = c == 3 ? 1e-4 :
                1e-6 * std::max(1.0, std::abs(expected[c][r]));
            if (!std::isfinite(root[c][r]) || !std::isfinite(expected[c][r]) ||
                std::abs(root[c][r] - expected[c][r]) > tolerance)
                return false;
        }
    return true;
}

// Structural validation of the instance definitions against the hierarchy's
// node count. A zero-length or out-of-range node span, or a nonfinite
// translate/rotate/scale, fails closed.
[[nodiscard]] inline bool Validate(std::span<const HierarchyInstance> instances, size_t nodeCount) {
    const auto finiteV = [](const glm::vec4& v) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    for (const HierarchyInstance& i : instances) {
        if (i.hierarchyCount == 0u)
            return false;
        if (i.hierarchyStart >= nodeCount || i.hierarchyCount > nodeCount - i.hierarchyStart)
            return false;
        if (!finiteV(i.translate) || !finiteV(i.rotate) || !finiteV(i.scale))
            return false;
    }
    return true;
}

// ---- Read-only grid detection (diagnostic; no DB mutation) ----
// Finds repeated identical subtrees (grid cells) WITHOUT relying on node names
// (cooked paks strip them). A bottom-up structure hash per node (mesh +
// material + local transform + sorted child hashes) makes two nodes with the
// same child-structure signature identical cells; the cell root's own transform
// is the placement, so it is deliberately EXCLUDED from the signature. Used to
// log the potential reduction before any emission is wired.

// A node for read-only grid detection.
struct GridNode {
    uint32_t parent = Invalid;
    uint32_t mesh = Invalid; // mesh location index (Invalid = group node)
    uint32_t material = Invalid;
    glm::dmat4 local{1.0}; // local transform (relative to parent)
};

struct GridDetection {
    uint32_t cellCount = 0;      // repeated cells in the dominant structure
    uint32_t prototypeCount = 0; // distinct repeated structures (>=2 members)
    uint32_t meshPerCell = 0;    // renderable nodes in the dominant cell
    uint32_t flatInstances = 0;  // total renderable nodes (pre-dedup)
    bool detected = false;
};

[[nodiscard]] inline uint64_t HashU64(uint64_t h, uint64_t v) {
    return (h ^ v) * 0x100000001b3ull;
}
[[nodiscard]] inline uint64_t HashDouble(uint64_t h, double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    return HashU64(h, bits);
}
[[nodiscard]] inline uint64_t HashMat4(uint64_t h, const glm::dmat4& m) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            h = HashDouble(h, m[c][r]);
    return h;
}

// Topology rebuilds retire both tables in dependency order. Do not assign a
// fresh Table: in-flight mirrors need dirty tombstones and generations.
template <uint32_t FrameCount>
inline void RetireHierarchyRows(Database<FrameCount>& db) {
    for (uint32_t i = 0; i < db.hierarchyInstances.Size(); ++i) {
        const auto identity = db.hierarchyInstances.Rows()[i].identity;
        if (identity.y == 1u)
            (void)db.hierarchyInstances.Erase({i, identity.x});
    }
    for (uint32_t i = 0; i < db.hierarchyTransforms.Size(); ++i) {
        const auto identity = db.hierarchyTransforms.Rows()[i].identity;
        if (identity.y == 1u)
            (void)db.hierarchyTransforms.Erase({i, identity.x});
    }
}

// One rebuild-local transform interner. Sharing a transform range does NOT
// establish mesh/subtree identity: hierarchyStart still identifies the
// caller's own nodes until the cooker supplies explicit prototype identity.
template <uint32_t FrameCount> class TransformRangePublisher {
  public:
    [[nodiscard]] bool Publish(Database<FrameCount>& db,
                               HierarchyInstance row,
                               const HierarchyTransform* transforms,
                               uint32_t count,
                               size_t worldCount) {
        if (!transforms || count != row.hierarchyCount ||
            !Validate(std::span<const HierarchyInstance>(&row, 1), worldCount))
            return false;

        uint64_t hash = HashU64(0xcbf29ce484222325ull, count);
        for (uint32_t k = 0; k < count; ++k)
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r) {
                    const float v = transforms[k].local[c][r];
                    if (!std::isfinite(v))
                        return false;
                    hash = HashDouble(hash, v == 0.0f ? 0.0 : double(v));
                }

        // Hash collisions are never identity. Compare all components before
        // sharing; distinct or differently sized prototypes cannot alias.
        const auto candidates = ranges_.equal_range(hash);
        for (auto it = candidates.first; it != candidates.second; ++it) {
            const Range range = it->second;
            if (range.count != count)
                continue;
            bool equal = true;
            for (uint32_t k = 0; k < count && equal; ++k) {
                const auto& stored = db.hierarchyTransforms.Rows()[range.first + k];
                if (stored.identity.y != 1u) {
                    equal = false;
                    break;
                }
                for (int c = 0; c < 4 && equal; ++c)
                    for (int r = 0; r < 4; ++r)
                        if (stored.value.local[c][r] != transforms[k].local[c][r]) {
                            equal = false;
                            break;
                        }
            }
            if (equal) {
                row.transformStart = range.first;
                return bool(db.hierarchyInstances.Insert(row));
            }
        }

        // A normal Insert can recycle nonadjacent slots. Consumers index
        // transformStart + nodeOffset, so contiguous allocation is mandatory.
        auto* ids = static_cast<Handle<HierarchyTransform>*>(
            smvk::FrameArena().Allocate(size_t(count) * sizeof(Handle<HierarchyTransform>),
                                        alignof(Handle<HierarchyTransform>)));
        if (!db.hierarchyTransforms.InsertContiguous(
                std::span<const HierarchyTransform>(transforms, count),
                std::span<Handle<HierarchyTransform>>(ids, count)))
            return false;
        row.transformStart = ids[0].slot;
        if (!db.hierarchyInstances.Insert(row)) {
            for (uint32_t k = 0; k < count; ++k)
                (void)db.hierarchyTransforms.Erase(ids[k]);
            return false;
        }
        ranges_.emplace(hash, Range{row.transformStart, count});
        return true;
    }

  private:
    struct Range {
        uint32_t first;
        uint32_t count;
    };
    // Topology-only metadata, one entry per distinct transform range.
    std::multimap<uint64_t, Range> ranges_;
};

[[nodiscard]] inline GridDetection DetectGrid(std::span<const GridNode> nodes) {
    GridDetection out{};
    const size_t n = nodes.size();
    if (n == 0)
        return out;

    std::vector<std::vector<uint32_t>> children(n);
    for (uint32_t i = 0; i < n; ++i) {
        if (nodes[i].mesh != Invalid)
            ++out.flatInstances;
        if (nodes[i].parent != Invalid && nodes[i].parent < n)
            children[nodes[i].parent].push_back(i);
    }

    std::vector<uint64_t> subtreeHash(n, 0);
    std::vector<uint32_t> renderable(n, 0);
    std::vector<uint64_t> cellSig(n, 0);
    std::vector<uint8_t> visited(n, 0);

    const auto postOrder = [&](auto&& self, uint32_t node) -> void {
        if (visited[node])
            return;
        visited[node] = 1;
        std::vector<uint64_t> childHashes;
        childHashes.reserve(children[node].size());
        renderable[node] = (nodes[node].mesh != Invalid) ? 1u : 0u;
        for (uint32_t c : children[node]) {
            self(self, c);
            childHashes.push_back(subtreeHash[c]);
            renderable[node] += renderable[c];
        }
        std::sort(childHashes.begin(), childHashes.end());
        // Structure signature EXCLUDES the node's own transform (that is the
        // placement), so identical cells with different placements still match.
        uint64_t cs = 0xcbf29ce484222325ull;
        for (uint64_t ch : childHashes)
            cs = HashU64(cs, ch);
        cellSig[node] = cs;
        uint64_t h = 0xcbf29ce484222325ull;
        h = HashU64(h, nodes[node].mesh);
        h = HashU64(h, nodes[node].material);
        h = HashMat4(h, nodes[node].local);
        for (uint64_t ch : childHashes)
            h = HashU64(h, ch);
        subtreeHash[node] = h;
    };
    for (uint32_t i = 0; i < n; ++i)
        if (nodes[i].parent == Invalid)
            postOrder(postOrder, i);

    std::map<uint64_t, std::vector<uint32_t>> byCellSig;
    for (uint32_t i = 0; i < n; ++i)
        if (!children[i].empty()) // a cell must own a subtree; leaves are not cells
            byCellSig[cellSig[i]].push_back(i);

    for (const auto& [sig, members] : byCellSig) {
        if (members.size() < 2)
            continue;
        ++out.prototypeCount;
        if (members.size() > out.cellCount) {
            out.cellCount = static_cast<uint32_t>(members.size());
            out.meshPerCell = renderable[members[0]];
        }
    }
    out.detected = out.cellCount >= 2;
    return out;
}

} // namespace tour::gpu_scene::hierarchy

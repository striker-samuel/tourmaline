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
// This is a device-free reference oracle, not a draw consumer. No raster
// ownership, GPU upload, or sync wiring yet.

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

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/region_registry.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace editor {

// Single-page editor loads copy the imported hierarchy. Reserve a small
// amount of editing space before that copy, while there is nothing to move.
// Keep the three arenas owned by this document so closing a map releases them.
inline void ReserveAuthoringSlots(tour::TransformHierarchy& scene,
                                  const tour::TransformHierarchy& source) {
    constexpr size_t limit = tour::kNodeSlotCountMax - 1;
    const auto count = source.hierarchy.size();
    if (scene.nodeSlotBudget || source.nodeSlotBudget || count >= limit ||
        !scene.hierarchy.empty() || scene.hierarchy.IsExternal() ||
        scene.localTransform.IsExternal() || scene.globalTransform.IsExternal())
        return;
    const auto extra = std::min(limit - count, std::clamp<size_t>(count / 100, 64, 4096));
    const auto capacity = count + extra;
    scene.hierarchy.reserve(capacity);
    scene.localTransform.reserve(capacity);
    scene.globalTransform.reserve(capacity);
    scene.ReserveNodeCapacity(capacity);
    scene.nodeNames.reserve(source.nodeNames.size() + extra * 2);
}

// One reversible move of disjoint subtrees. The document still uses ordinary
// parent commands. Only roots changing coordinate systems need matrix storage.
struct HierarchyGesture {
    struct Move {
        uint32_t node;
        int parent, previous = -1;
        uint32_t beforeName, afterName;
        size_t local = SIZE_MAX;
    };
    struct Local {
        glm::dmat4 before, after;
    };
    std::vector<Move> moves;
    std::vector<Local> locals;
    std::vector<uint32_t> selection;
    uint32_t primary = UINT32_MAX;
    uint32_t parent = UINT32_MAX; // Destination, or parent of a new identity group.
    std::vector<size_t> restoreOrder;
    int previousTail = -1;

    // Preflight the entire selection before creating a group or recording
    // history. A selected ancestor carries its descendants, including on P.
    bool prepare(const tour::TransformHierarchy& scene,
                 const tour::RegionRegistry& regions,
                 const std::vector<uint32_t>& nodes,
                 uint32_t active,
                 uint32_t destination,
                 const glm::dmat4* replay = nullptr) {
        const auto& links = scene.hierarchy;
        const bool group = destination == UINT32_MAX;
        if (nodes.empty() || (!group && !tour::IsLiveSlot(scene, destination)))
            return false;
        std::unordered_set<uint32_t> selected;
        for (auto node : nodes) {
            if (!tour::IsLiveSlot(scene, node) || !selected.insert(node).second)
                return false;
        }
        selected.erase(destination);
        parent = destination;
        // For a group use the nearest shared ancestor, including in an
        // imported subtree whose ownership boundary is below the world root.
        for (auto node : nodes) {
            if (node == destination)
                continue;
            const int source = links[node].parent;
            if (node == 0 || source < 0)
                return false;
            bool hasSelectedAncestor = false;
            for (int p = source; p >= 0; p = links[p].parent) {
                if (selected.contains(uint32_t(p))) {
                    hasSelectedAncestor = true;
                    break;
                }
            }
            if (hasSelectedAncestor || uint32_t(source) == destination)
                continue;
            if (group) {
                if (moves.empty())
                    parent = uint32_t(source);
                while (parent != UINT32_MAX) {
                    int p = source;
                    while (p >= 0 && uint32_t(p) != parent)
                        p = links[p].parent;
                    if (p >= 0)
                        break;
                    parent = uint32_t(links[parent].parent);
                }
                if (parent == UINT32_MAX)
                    return false;
            }
            const auto name = tour::GetNodeNameIndex(scene, node);
            moves.push_back({node, source, -1, name, name});
        }
        if (moves.empty())
            return false;
        for (int p = int(parent); p >= 0; p = links[p].parent)
            if (selected.contains(uint32_t(p)))
                return false;
        const int level = links[parent].level + (group ? 2 : 1);
        auto fits = [&](auto&& recurse, int node, int depth) -> bool {
            if (depth >= tour::MAX_NODE_LEVEL)
                return false;
            for (int c = links[node].firstChild; c >= 0; c = links[c].nextSibling)
                if (!recurse(recurse, c, depth + 1))
                    return false;
            return true;
        };
        const auto target = tour::GlobalTransformDouble(scene, parent);
        glm::dmat4 inverse(1.0);
        for (auto& m : moves) {
            if (!regions.CanReparent(scene, m.node, parent) || !fits(fits, int(m.node), level))
                return false;
            if (parent == uint32_t(m.parent))
                continue;
            if (!replay && locals.empty()) {
                if (glm::determinant(target) == 0.0)
                    return false;
                inverse = glm::inverse(target);
            }
            const auto local =
                replay ? *replay : inverse * tour::GlobalTransformDouble(scene, m.node);
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 4; ++row)
                    if (!std::isfinite(local[col][row]) ||
                        std::abs(local[col][row]) > std::numeric_limits<float>::max())
                        return false;
            m.local = locals.size();
            const auto before = m.node < scene.localTransformDouble.size()
                                    ? scene.localTransformDouble[m.node]
                                    : glm::dmat4(scene.localTransform[m.node]);
            locals.push_back({before, local});
        }
        primary = active;
        selection = nodes;
        return true;
    }

    void apply(tour::TransformHierarchy& scene, uint32_t target, bool forward) {
        auto& links = scene.hierarchy;
        auto& dest = links[target];
        if (forward) {
            // Visit each source list once. Store a bookmark at the previous
            // surviving sibling for each contiguous run. Reverse insertion
            // at those bookmarks restores order even for unordered clicks.
            std::unordered_map<int, size_t> moving;
            std::unordered_set<int> sources;
            for (size_t i = 0; i < moves.size(); ++i) {
                moving.emplace(int(moves[i].node), i);
                sources.insert(moves[i].parent);
            }
            restoreOrder.clear();
            for (int source : sources) {
                auto& first = links[source].firstChild;
                int prev = -1;
                for (int n = first; n >= 0; n = links[n].nextSibling) {
                    auto it = moving.find(n);
                    if (it == moving.end()) {
                        prev = n;
                        continue;
                    }
                    moves[it->second].previous = prev;
                    restoreOrder.push_back(it->second);
                    (prev < 0 ? first : links[prev].nextSibling) = links[n].nextSibling;
                }
                if (first >= 0)
                    links[first].lastSibling = prev;
            }
            previousTail = -1;
            std::unordered_set<std::string> names;
            for (int n = dest.firstChild; n >= 0; n = links[n].nextSibling) {
                previousTail = n;
                names.insert(tour::getNodeName(scene, n));
            }
            for (auto& m : moves) {
                tour::AppendChildLink(scene, int(m.node), int(target));
                const auto name = tour::getNodeName(scene, int(m.node));
                if (!names.insert(name).second) {
                    if (m.afterName == m.beforeName) {
                        auto unique = tour::UniqueSiblingNodeName(scene, int(m.node), name);
                        tour::setNodeName(scene, int(m.node), unique, false);
                        m.afterName = tour::GetNodeNameIndex(scene, m.node);
                    } else
                        tour::SetNodeNameIndex(scene, m.node, m.afterName);
                    names.insert(tour::getNodeName(scene, int(m.node)));
                }
            }
        } else {
            // The new children form one suffix on the destination.
            if (previousTail < 0)
                dest.firstChild = -1;
            else {
                links[previousTail].nextSibling = -1;
                links[dest.firstChild].lastSibling = previousTail;
            }
            for (auto it = restoreOrder.rbegin(); it != restoreOrder.rend(); ++it) {
                const auto& m = moves[*it];
                auto& first = links[m.parent].firstChild;
                auto& next = m.previous < 0 ? first : links[m.previous].nextSibling;
                auto& node = links[m.node];
                node.parent = m.parent;
                node.nextSibling = next;
                node.lastSibling = -1;
                if (m.previous < 0 && next >= 0) {
                    node.lastSibling = links[next].lastSibling;
                    links[next].lastSibling = -1;
                }
                next = int(m.node);
                if (node.nextSibling < 0)
                    links[first].lastSibling = int(m.node);
                if (m.beforeName != m.afterName)
                    tour::SetNodeNameIndex(scene, m.node, m.beforeName);
            }
        }
        auto fixLevel = [&](auto&& recurse, int node, int level) -> void {
            links[node].level = level;
            for (int c = links[node].firstChild; c >= 0; c = links[c].nextSibling)
                recurse(recurse, c, level + 1);
        };
        for (const auto& m : moves) {
            fixLevel(fixLevel, int(m.node), links[links[m.node].parent].level + 1);
            if (m.local == SIZE_MAX)
                tour::markAsChanged(scene, int(m.node));
            else {
                const auto& t = locals[m.local];
                tour::SetLocalTransform(
                    scene, tour::MakeNodeHandle(scene, m.node), forward ? t.after : t.before);
            }
        }
        tour::RebuildStaticCache(scene);
        tour::recalculateGlobalTransforms(scene);
    }
};

} // namespace editor

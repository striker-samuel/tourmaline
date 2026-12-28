// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/scene.h>
#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace editor {
inline bool NameMatches(std::string_view value, std::string_view query) {
    auto fold = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : int(c); };
    return query.empty() || std::search(value.begin(),
                                        value.end(),
                                        query.begin(),
                                        query.end(),
                                        [&](unsigned char a, unsigned char b) {
                                            return fold(a) == fold(b);
                                        }) != value.end();
}

// Display-only qualification. In particular, never change the names used by tour replay.
inline std::string_view OutlinerName(const tour::TransformHierarchy& scene,
                                     uint32_t n,
                                     std::string& scratch) {
    const auto index = tour::GetNodeNameIndex(scene, n);
    if (index >= scene.nodeNames.size() || scene.nodeNames[index].empty()) {
        scratch = "globals:node" + std::to_string(n);
        return scratch;
    }
    const auto& name = scene.nodeNames[index];
    if (name.find(':') != std::string::npos)
        return name;
    scratch = "globals:";
    scratch += name;
    return scratch;
}

// The logical tree order, independent of the window's scroll range. A clipped
// widget list alone cannot resolve Shift selections or reveal a distant pick.
class OutlinerRows {
    using Clock = std::chrono::steady_clock;
    using Nodes = std::unordered_set<uint32_t>;
    std::unordered_map<uint32_t, uint32_t> expanded;
    std::vector<uint32_t> roots;
    std::string query;
    size_t slots = 0, holes = 0, names = 0, deletedCount = 0, scanned = 0;
    uint64_t topology = 0;
    bool structureDirty = true, orderDirty = true;

  public:
    std::vector<uint32_t> order;
    void invalidate() {
        structureDirty = true;
    }
    bool open(const tour::TransformHierarchy& scene, uint32_t n) const {
        const auto it = expanded.find(n);
        return it != expanded.end() && it->second == tour::NodeGenerationOf(scene, n);
    }
    template <class Fn> void forEachOpen(const tour::TransformHierarchy& scene, Fn fn) const {
        for (const auto& [node, generation] : expanded)
            if (node < scene.hierarchy.size() && generation == tour::NodeGenerationOf(scene, node))
                fn(node);
    }
    void setOpen(const tour::TransformHierarchy& scene, uint32_t n, bool value) {
        if (value == open(scene, n))
            return;
        if (value)
            expanded[n] = tour::NodeGenerationOf(scene, n);
        else
            expanded.erase(n);
        orderDirty = true;
    }
    bool searching() const {
        return !query.empty() && scanned < slots;
    }

    // Returns true only for a new query. A long incremental search can be
    // replaced on the next keystroke without waiting on the previous scan.
    bool update(const tour::TransformHierarchy& scene,
                uint64_t revision,
                const Nodes& deleted,
                const Nodes& disabled,
                std::string_view filter,
                uint32_t reveal,
                Clock::duration budget = std::chrono::milliseconds(2)) {
        const auto& links = scene.hierarchy;
        const bool changed = filter != query;
        if (changed) {
            query = filter;
            orderDirty = true;
        }
        if (structureDirty || topology != revision || slots != links.size() ||
            holes != scene.nodeFreeList.size() || deletedCount != deleted.size()) {
            structureDirty = false;
            slots = links.size();
            holes = scene.nodeFreeList.size();
            deletedCount = deleted.size();
            topology = revision;
            roots.clear();
            for (uint32_t n = 0; n < slots; ++n)
                if (links[n].parent == -1 && tour::IsLiveSlot(scene, n))
                    roots.push_back(n);
            orderDirty = true;
        }
        if (names != scene.nodeNames.size()) {
            names = scene.nodeNames.size();
            if (!query.empty())
                orderDirty = true;
        }
        if (query.empty() && tour::IsLiveSlot(scene, reveal)) {
            for (uint32_t p = links[reveal].parent; p < slots; p = links[p].parent)
                setOpen(scene, p, true);
        }
        if (orderDirty) {
            orderDirty = false;
            order.clear();
            scanned = 0;
            if (query.empty()) {
                // Walk open branches in sibling order, without recursive UI
                // calls or a temporary stack the width of the forest.
                for (uint32_t root : roots) {
                    uint32_t n = root;
                    while (n < slots) {
                        if (tour::IsLiveSlot(scene, n) && !deleted.contains(n)) {
                            order.push_back(n);
                            if (links[n].firstChild >= 0 && open(scene, n) &&
                                !disabled.contains(n)) {
                                n = links[n].firstChild;
                                continue;
                            }
                        }
                        while (n < slots && n != root && links[n].nextSibling < 0)
                            n = links[n].parent;
                        if (n >= slots || n == root)
                            break;
                        n = links[n].nextSibling;
                    }
                }
            }
        }
        if (searching()) {
            const auto deadline = Clock::now() + budget;
            std::string scratch;
            do {
                const auto end = std::min(scanned + 1024, slots);
                for (; scanned < end; ++scanned) {
                    const uint32_t n = uint32_t(scanned);
                    if (!tour::IsLiveSlot(scene, n) || deleted.contains(n))
                        continue;
                    if (!disabled.empty()) {
                        uint32_t p = links[n].parent;
                        while (p < slots && !disabled.contains(p))
                            p = links[p].parent;
                        if (p < slots)
                            continue;
                    }
                    if (NameMatches(OutlinerName(scene, n, scratch), query))
                        order.push_back(n);
                }
            } while (scanned < slots && Clock::now() < deadline);
        }
        return changed;
    }
};
} // namespace editor

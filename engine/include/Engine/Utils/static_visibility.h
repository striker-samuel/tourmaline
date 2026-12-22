// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <future>
#include <vector>

namespace tour {
inline constexpr size_t kStaticCullParallelThreshold = 4096;
inline constexpr size_t kStaticCullMaxWorkers = 3;

// Split the upper levels of even a single city tree. Large forests already
// supply independent tasks. Only the caller enqueues, and it drains work too.
// The predicate and tree must remain immutable until all jobs have joined.
template <class Tree, class Pool, class Intersects>
bool CullStaticForest(const Tree& tree, const uint32_t* roots, size_t count, Pool* pool,
                      Intersects intersects, uint8_t* mask, size_t maskSize) {
    std::array<uint32_t, 32> frontier;
    size_t tasks = count;
    if (pool && count && count < frontier.size()) {
        size_t head = 0, tail = count;
        std::copy_n(roots, count, frontier.begin());
        while (head < tail && tail + 2 <= frontier.size()) {
            const auto id = frontier[head];
            if (id == UINT32_MAX) {
                ++head;
                continue;
            }
            const auto& node = tree.nodes[id];
            ++head;
            if (node.isLeaf()) {
                // A tiny page must not prevent splitting a large sibling.
                frontier[tail++] = id;
                continue;
            }
            if (intersects(node.bounds)) {
                frontier[tail++] = node.leftFirst;
                frontier[tail++] = node.right;
            }
        }
        roots = frontier.data() + head;
        tasks = tail - head;
    }
    if (!tasks)
        return true;

    std::atomic<size_t> next{0};
    std::atomic<bool> valid{true};
    auto drain = [&] {
        std::array<uint32_t, 128> stack;
        for (;;) {
            const auto task = next.fetch_add(1, std::memory_order_relaxed);
            if (task >= tasks)
                return;
            if (roots[task] == UINT32_MAX)
                continue;
            size_t depth = 1;
            stack[0] = roots[task];
            while (depth) {
                const auto& node = tree.nodes[stack[--depth]];
                if (!intersects(node.bounds))
                    continue;
                if (!node.isLeaf()) {
                    if (depth + 2 > stack.size()) {
                        valid = false; // pathological depth: draw conservatively
                        return;
                    }
                    stack[depth++] = node.leftFirst;
                    stack[depth++] = node.right;
                    continue;
                }
                for (uint32_t i = 0; i < node.count; ++i) {
                    const auto id = tree.primToNode[node.leftFirst + i];
                    if (id >= maskSize) {
                        valid = false;
                        return;
                    }
                    // More than one mesh may stamp the same scene node.
                    std::atomic_ref<uint8_t>(mask[id]).store(1, std::memory_order_relaxed);
                }
            }
        }
    };
    std::array<std::future<void>, kStaticCullMaxWorkers> jobs;
    const size_t workers = pool ? std::min({pool->size(), tasks - 1, kStaticCullMaxWorkers}) : 0;
    for (size_t i = 0; i < workers; ++i) {
        try {
            jobs[i] = pool->enqueue(drain);
        } catch (...) {
            break; // caller can finish all remaining work
        }
    }
    drain();
    for (auto& job : jobs)
        if (job.valid())
            job.wait();
    return valid.load();
}

// Cooked trees are flattened parent-first. Validate coverage before publishing
// anything, then refit bottom-up. A page may be placed anywhere in the world.
// localToPrim maps page-local node IDs to the current page's primitive order.
template <class Tree, class Partition>
bool RefitStaticPage(Tree& baked, const Partition* prims, size_t count,
                     uint32_t* localToPrim, size_t localCount) {
    if (!count || baked.nodes.empty() || baked.primToNode.size() != count ||
        baked.primIndices.size() != count)
        return false;
    for (size_t i = 0; i < count; ++i) {
        auto local = baked.primToNode[i];
        if (local >= localCount || localToPrim[local] >= count)
            return false;
        baked.primIndices[i] = localToPrim[local];
        localToPrim[local] = UINT32_MAX;
    }
    // Require one parent per non-root node and exactly one leaf per slot.
    std::vector<uint8_t> seen(baked.nodes.size() + count, 0);
    for (size_t i = baked.nodes.size(); i-- > 0;) {
        auto& n = baked.nodes[i];
        if (n.isLeaf()) {
            if (uint64_t(n.leftFirst) + n.count > count)
                return false;
            n.bounds = prims[baked.primIndices[n.leftFirst]].bounds;
            for (size_t j = n.leftFirst; j < size_t(n.leftFirst) + n.count; ++j) {
                if (seen[baked.nodes.size() + j]++)
                    return false;
                n.bounds.expand(prims[baked.primIndices[j]].bounds);
            }
        } else {
            for (auto child : {n.leftFirst, n.right})
                if (child <= i || child >= baked.nodes.size() || seen[child]++)
                    return false;
            n.bounds = baked.nodes[n.leftFirst].bounds;
            n.bounds.expand(baked.nodes[n.right].bounds);
        }
    }
    return std::find(seen.begin() + 1, seen.end(), 0) == seen.end();
}
} // namespace tour

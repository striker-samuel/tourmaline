// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "tiny_bvh_kernel.inl"
#include <Engine/Utils/bvh.h>

namespace tour {
uint32_t buildRecursive(BvhTree& tree,
                        const std::vector<Partition>& prims,
                        uint32_t first,
                        uint32_t count,
                        uint32_t maxLeafSize) {
    if (!count || !maxLeafSize || count > UINT32_MAX / 2 ||
        size_t(first) + count > tree.primIndices.size())
        throw std::invalid_argument("Invalid scene BVH range");
    // Input slots can be a permutation, and incremental page builds start
    // at a nonzero offset. TinyBVH's primitive IDs are local to this batch.
    std::vector<uint32_t> ids(tree.primIndices.begin() + first,
                              tree.primIndices.begin() + first + count);
    std::vector<tinybvh::bvhvec4> boxes;
    boxes.reserve(2 * size_t(count));
    for (auto id : ids) {
        const auto& b = prims.at(id).bounds;
        boxes.emplace_back(b.mn.x, b.mn.y, b.mn.z, 0);
        boxes.emplace_back(b.mx.x, b.mx.y, b.mx.z, 0);
    }
    tinybvh::BVH bvh;
    bvh.BuildAABB(boxes.data(), count);
    bvh.SplitLeafs(maxLeafSize);
    for (uint32_t i = 0; i < count; ++i)
        tree.primIndices[first + i] = ids[bvh.primIdx[i]];
    // Flatten reachable nodes in deterministic depth-first order. The
    // serialized format uses absolute slots and explicit child indices.
    auto emit = [&](auto&& self, uint32_t i) -> uint32_t {
        const auto& src = bvh.bvhNode[i];
        const uint32_t dst = uint32_t(tree.nodes.size());
        BvhNode node{};
        node.bounds.mn = {src.aabbMin.x, src.aabbMin.y, src.aabbMin.z};
        node.bounds.mx = {src.aabbMax.x, src.aabbMax.y, src.aabbMax.z};
        node.count = src.triCount;
        node.leftFirst = first + src.leftFirst;
        tree.nodes.push_back(node);
        if (!src.isLeaf()) {
            const auto left = self(self, src.leftFirst);
            const auto right = self(self, src.leftFirst + 1);
            tree.nodes[dst].leftFirst = left;
            tree.nodes[dst].right = right;
        }
        return dst;
    };
    return emit(emit, 0);
}
} // namespace tour

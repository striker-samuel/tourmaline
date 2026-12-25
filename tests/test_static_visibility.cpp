// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Utils/static_visibility.h>
#include <cassert>
#include <stdexcept>

namespace {
struct Box {
    int lo, hi;
    void expand(Box b) {
        lo = std::min(lo, b.lo);
        hi = std::max(hi, b.hi);
    }
};
struct Node {
    Box bounds{};
    uint32_t leftFirst = 0, count = 0, right = 0;
    bool isLeaf() const { return count != 0; }
};
struct Tree {
    std::vector<Node> nodes;
    std::vector<uint32_t> primIndices, primToNode;
};
struct Pool {
    int submitted = 0;
    int limit = 3;
    size_t size() const { return 3; }
    template <class F> std::future<void> enqueue(F f) {
        if (submitted == limit)
            throw std::runtime_error("unavailable");
        ++submitted;
        return std::async(std::launch::async, f);
    }
};

uint32_t Build(Tree& tree, int lo, int hi) {
    auto id = uint32_t(tree.nodes.size());
    Node node{{lo, hi}};
    tree.nodes.push_back(node);
    if (lo == hi) {
        node.leftFirst = uint32_t(tree.primToNode.size());
        tree.primToNode.push_back(uint32_t(lo % 4096));
        node.count = 1;
    } else {
        node.leftFirst = Build(tree, lo, (lo + hi) / 2);
        node.right = Build(tree, (lo + hi) / 2 + 1, hi);
    }
    tree.nodes[id] = node;
    return id;
}
} // namespace

int main() {
    using namespace tour;
    Tree tree;
    uint32_t roots[] = {Build(tree, 0, 8191), UINT32_MAX, Build(tree, 8192, 10239)};
    for (size_t pages : {1u, 3u}) {
        for (int start : {-5000, 0, 123, 7000, 8300, 11000}) {
            for (int limit : {-1, 0, 1, 3}) {
                Pool pool{0, limit};
                std::vector<uint8_t> mask(4097), expected(4097);
                mask.back() = expected.back() = 1; // dynamic pass-through
                auto test = [=](Box box) { return box.hi >= start && box.lo <= start + 3100; };
                for (int i = 0; i < (pages == 1 ? 8192 : 10240); ++i)
                    if (test({i, i}))
                        expected[i % 4096] = 1;
                assert(CullStaticForest(tree, roots, pages, limit < 0 ? nullptr : &pool,
                            test, mask.data(), mask.size()));
                assert(mask == expected);
                if (start == 123 && limit == 3)
                    assert(pool.submitted == 3);
            }
        }
    }

    Tree baked{{{{0, 0}, 1, 0, 2}, {{0, 0}, 0, 1}, {{0, 0}, 1, 1}}, {0, 1}, {2, 1}};
    Node prims[] = {{{10, 12}}, {{70, 90}}};
    uint32_t map[] = {UINT32_MAX, 0, 1};
    assert(RefitStaticPage(baked, prims, 2, map, 3));
    assert(baked.nodes[0].bounds.lo == 10 && baked.nodes[0].bounds.hi == 90);
    assert(baked.nodes[1].bounds.lo == 70 && baked.nodes[2].bounds.hi == 12);
    assert(!RefitStaticPage(baked, prims, 2, map, 3)); // missing rows
    map[1] = 0;
    map[2] = 1;
    baked.nodes[0].right = 1;
    assert(!RefitStaticPage(baked, prims, 2, map, 3)); // overlapping children
}

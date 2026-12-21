// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "../../engine/shaders/gpu_algorithms.hlsli"

#include <algorithm>
#include <array>
#include <barrier>
#include <cstdlib>
#include <functional>
#include <thread>
#include <vector>

namespace {
using namespace tour::gpu;
using Item = SortItem<uint, uint>;

void Require(bool condition) {
    if (!condition) std::abort();
}

template<class T> struct Scratch {
    T* slots;
    std::barrier<>* fence;
    void Store(uint i, T v) { slots[i] = v; }
    T Load(uint i) { return slots[i]; }
    void Sync() { fence->arrive_and_wait(); }
};

struct Source {
    const uint* keys;
    uint size;
    uint Load(uint i) {
        Require(i < size);
        return keys[i];
    }
};

template<class Order, class Compare>
void CheckSearch(Order order, Compare cmp) {
    std::array<uint, 8> keys{0, 0, 1, 4, 4, 4, 7, ~0u};
    std::sort(keys.begin(), keys.end(), cmp);
    for (uint n = 0; n <= keys.size(); ++n) {
        for (uint key : {0u, 1u, 2u, 4u, 6u, 7u, 8u, ~0u}) {
            Source src{keys.data(), n};
            auto first = keys.begin();
            Require(LowerBound(src, n, key, order) ==
                    std::lower_bound(first, first + n, key, cmp) - first);
            Require(UpperBound(src, n, key, order) ==
                    std::upper_bound(first, first + n, key, cmp) - first);
        }
    }
}

// Composition of integer affine transforms is associative, but reversing
// the two arguments changes the result. Unsigned arithmetic wraps.
struct Transform {
    uint a, b;
    bool operator==(const Transform&) const = default;
};
struct Compose {
    Transform Combine(Transform x, Transform y) {
        return {y.a * x.a, y.a * x.b + y.b};
    }
};

template<uint Width, class Order, class Compare>
void CheckGroups(Order order, Compare cmp) {
    constexpr Transform identity{1u, 0u};
    const uint keys[] = {~0u, 4u, 0u, 4u, ~0u, 4u, 1u, 0u};
    std::barrier fence(Width);
    std::array<Transform, Width> values{};
    std::array<Item, Width> items{};
    Scratch<Transform> data{values.data(), &fence};
    Scratch<Item> pairs{items.data(), &fence};
    struct Output {
        Prefix<Transform> prefix;
        Transform reduction;
        Item sorted;
    };
    std::array<std::array<Output, Width>, Width + 1> outputs{};
    std::vector<std::jthread> lanes;
    for (uint i = 0; i < Width; ++i) {
        lanes.emplace_back([&, i] {
            for (uint n = 0; n <= Width; ++n) {
                auto& out = outputs[n][i];
                Transform v{2u + i, 3u * i + 1u};
                out.prefix = GroupScan(i, Width, n, v, identity, data, Compose{});
                out.reduction = GroupReduce(i, Width, n, v, identity, data, Compose{});
                if constexpr ((Width & (Width - 1)) == 0)
                    out.sorted = GroupStableSort(i, Width, n, keys[i % 8],
                                                 100u + i, pairs, order);
            }
        });
    }
    lanes.clear(); // Join all lanes before reading results.
    for (uint n = 0; n <= Width; ++n) {
        Transform acc = identity;
        std::vector<uint> indices;
        for (uint i = 0; i < Width; ++i) {
            const auto& p = outputs[n][i].prefix;
            Require(p.exclusive == acc);
            if (i < n) {
                acc = Compose{}.Combine(acc, {2u + i, 3u * i + 1u});
                indices.push_back(i);
            }
            Require(p.inclusive == acc);
        }
        std::stable_sort(indices.begin(), indices.end(),
                         [&](uint a, uint b) { return cmp(keys[a % 8], keys[b % 8]); });
        for (uint i = 0; i < Width; ++i) {
            const auto& out = outputs[n][i];
            Require(out.reduction == acc && out.prefix.total == acc);
            if constexpr ((Width & (Width - 1)) == 0) {
                if (i < n) {
                    const uint src = indices[i];
                    Require(out.sorted.key == keys[src % 8] && out.sorted.original == src &&
                            out.sorted.payload == 100u + src);
                } else Require(out.sorted.original >= n);
            }
        }
    }
}
} // namespace

void CheckAlgorithms() {
    CheckSearch(Less<uint>{}, std::less<>{});
    CheckSearch(Greater<uint>{}, std::greater<>{});
    CheckGroups<1>(Less<uint>{}, std::less<>{});
    CheckGroups<7>(Less<uint>{}, std::less<>{});
    CheckGroups<8>(Less<uint>{}, std::less<>{});
    CheckGroups<8>(Greater<uint>{}, std::greater<>{});
}

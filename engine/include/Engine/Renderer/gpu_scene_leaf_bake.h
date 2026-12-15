// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Offline static leaf partition and conservative PVS reference. No live GPU
// slots, instance generations or pointers are part of the cooked identity.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <string>
#include <vector>

namespace tour::gpu_scene::leaf_bake {

using Vec = std::array<double, 3>;
struct Bounds {
    Vec lo{}, hi{};
    bool valid() const {
        for (unsigned a = 0; a < 3; ++a)
            if (!std::isfinite(lo[a]) || !std::isfinite(hi[a]) || lo[a] > hi[a])
                return false;
        return true;
    }
    bool contains(const Vec& p) const {
        for (unsigned a = 0; a < 3; ++a)
            if (!std::isfinite(p[a]) || p[a] < lo[a] || p[a] > hi[a])
                return false;
        return true;
    }
};
inline Bounds Union(Bounds a, const Bounds& b) {
    for (unsigned i = 0; i < 3; ++i) {
        a.lo[i] = std::min(a.lo[i], b.lo[i]);
        a.hi[i] = std::max(a.hi[i], b.hi[i]);
    }
    return a;
}
struct Member {
    uint32_t node = 0; // scene-blob dense node ordinal, not a live GPU slot
    Bounds bounds{};
};
struct Leaf {
    Bounds bounds{};
    uint32_t first = 0, count = 0;
};
// A certificate is an independently verified, fully opaque, permanent,
// two-sided rectangle. It is NOT the bounding box of an arbitrary mesh.
// No sampled ray or alpha-tested surface can create a certificate.
struct Wall {
    uint32_t axis = 0;
    double plane = 0;
    std::array<double, 2> lo{}, hi{};
};
struct Data {
    uint64_t stateHash = 0;
    uint32_t nodeCount = 0;
    std::vector<Leaf> leaves;
    std::vector<uint32_t> members;
    // Sorted directed (source, target) exclusions. Absent = potentially visible.
    std::vector<uint64_t> hidden;
};
inline constexpr uint32_t MaxMembers = 4u * 1024u * 1024u;
inline constexpr uint32_t MaxHidden = 1024u * 1024u;
inline constexpr uint32_t MaxPvsLeaves = 1024;
inline constexpr uint32_t MaxProofWalls = 64;
inline std::string Path(const std::string& scenePath) {
    return "#gpu-leaves/" + scenePath;
}
inline uint64_t Pair(uint32_t source, uint32_t target) {
    return (uint64_t(source) << 32) | target;
}

// Every segment between the two boxes crosses the plane; its two lateral
// coordinates lie inside the union of the boxes' projected intervals. If
// that entire rectangle is strictly inside the certified wall, all segments
// hit it. Deliberately weaker than optimal, but never a center-ray heuristic.
inline bool ProvesHidden(const Bounds& a, const Bounds& b, const Wall& w) {
    if (!a.valid() || !b.valid() || w.axis >= 3 || !std::isfinite(w.plane))
        return false;
    const auto k = w.axis;
    const double slack = 0.001 + 1e-10 * std::max(
        {std::abs(w.plane), std::abs(a.lo[k]), std::abs(a.hi[k]),
         std::abs(b.lo[k]), std::abs(b.hi[k])});
    if (!((a.hi[k] < w.plane - slack && b.lo[k] > w.plane + slack) ||
          (b.hi[k] < w.plane - slack && a.lo[k] > w.plane + slack)))
        return false;
    unsigned j = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (i == k) continue;
        if (!std::isfinite(w.lo[j]) || !std::isfinite(w.hi[j])) return false;
        const double lo = std::min(a.lo[i], b.lo[i]);
        const double hi = std::max(a.hi[i], b.hi[i]);
        const double eps = 0.001 + 1e-10 *
            std::max({std::abs(lo), std::abs(hi), std::abs(w.lo[j]), std::abs(w.hi[j])});
        if (!(lo > w.lo[j] + eps && hi < w.hi[j] - eps)) return false;
        ++j;
    }
    return true;
}

// Adaptive count-bounded XZ median partition. Full 3D member bounds are
// retained, including objects crossing the split. Dense node ordinals are
// stable within the hashed scene snapshot. Unusable input disables the bake.
inline bool Build(std::span<const Member> input, uint32_t nodeCount,
                  uint64_t stateHash, Data& out,
                  std::span<const Wall> walls = {}, uint32_t leafSize = 128) {
    out = {};
    if (!leafSize || input.size() > MaxMembers) return false;
    std::vector<Member> work(input.begin(), input.end());
    std::sort(work.begin(), work.end(),
              [](const Member& a, const Member& b) { return a.node < b.node; });
    for (size_t i = 0; i < work.size(); ++i)
        if (!work[i].bounds.valid() || work[i].node >= nodeCount ||
            (i && work[i-1].node == work[i].node)) return false;
    Data result;
    result.stateHash = stateHash;
    result.nodeCount = nodeCount;
    const auto split = [&](auto&& self, size_t first, size_t last) -> void {
        Bounds bounds = work[first].bounds;
        for (size_t i = first + 1; i < last; ++i) bounds = Union(bounds, work[i].bounds);
        if (last - first <= leafSize) {
            result.leaves.push_back({bounds, uint32_t(result.members.size()),
                                     uint32_t(last - first)});
            for (size_t i = first; i < last; ++i) result.members.push_back(work[i].node);
            return;
        }
        // Half-scaled endpoints avoid overflow in center computation.
        const auto center = [](const Member& m, unsigned axis) {
            return m.bounds.lo[axis] * 0.5 + m.bounds.hi[axis] * 0.5;
        };
        Vec lo{}, hi{};
        for (unsigned axis : {0u, 2u}) {
            lo[axis] = hi[axis] = center(work[first], axis);
            for (size_t i = first + 1; i < last; ++i) {
                lo[axis] = std::min(lo[axis], center(work[i], axis));
                hi[axis] = std::max(hi[axis], center(work[i], axis));
            }
        }
        const unsigned axis = hi[0] - lo[0] >= hi[2] - lo[2] ? 0u : 2u;
        const size_t mid = first + (last - first) / 2;
        std::nth_element(work.begin() + first, work.begin() + mid, work.begin() + last,
                         [&](const Member& a, const Member& b) {
            const double x = center(a, axis), y = center(b, axis);
            return x == y ? a.node < b.node : x < y;
        });
        self(self, first, mid);
        self(self, mid, last);
    };
    if (!work.empty()) split(split, 0, work.size());
    // Canonical member ordering inside a leaf, independent of nth_element.
    for (const Leaf& l : result.leaves)
        std::sort(result.members.begin() + l.first, result.members.begin() + l.first + l.count);
    // Bounded proof work. Over-budget or uncertified scenes retain all-visible PVS.
    if (!walls.empty() && walls.size() <= MaxProofWalls && result.leaves.size() <= MaxPvsLeaves) {
        for (uint32_t a = 0; a < result.leaves.size(); ++a)
            for (uint32_t b = a + 1; b < result.leaves.size(); ++b)
                for (const Wall& w : walls)
                    if (ProvesHidden(result.leaves[a].bounds, result.leaves[b].bounds, w)) {
                        result.hidden.push_back(Pair(a, b));
                        result.hidden.push_back(Pair(b, a));
                        break;
                    }
        std::sort(result.hidden.begin(), result.hidden.end());
    }
    out = std::move(result);
    return true;
}

inline bool Validate(const Data& d) {
    if (d.members.size() > MaxMembers || d.leaves.size() > d.members.size() ||
        d.hidden.size() > MaxHidden) return false;
    size_t cursor = 0;
    for (const Leaf& l : d.leaves) {
        if (!l.bounds.valid() || !l.count || l.first != cursor ||
            l.count > d.members.size() - cursor) return false;
        cursor += l.count;
    }
    if (cursor != d.members.size()) return false;
    auto ids = d.members;
    std::sort(ids.begin(), ids.end());
    for (size_t i = 0; i < ids.size(); ++i)
        if (ids[i] >= d.nodeCount || (i && ids[i] == ids[i-1])) return false;
    for (size_t i = 0; i < d.hidden.size(); ++i) {
        const auto p = d.hidden[i];
        const uint32_t a = uint32_t(p >> 32), b = uint32_t(p);
        if (a == b || a >= d.leaves.size() || b >= d.leaves.size() ||
            (i && p <= d.hidden[i-1])) return false;
    }
    return true;
}

// Query only after the caller has established the exact scene/occluder
// identity, transform and residency contract. No camera source box => visible.
// Never use this Main-view query for shadow/reflection/ray visibility.
inline bool PotentiallyVisible(const Data& d, const Vec& camera, uint32_t target,
                               bool trusted) {
    if (!trusted || target >= d.leaves.size()) return true;
    bool covered = false;
    for (uint32_t a = 0; a < d.leaves.size(); ++a) {
        if (!d.leaves[a].bounds.contains(camera)) continue;
        covered = true;
        if (!std::binary_search(d.hidden.begin(), d.hidden.end(), Pair(a, target)))
            return true;
    }
    return !covered;
}

// Versioned LE payload, separate optional SMP8 Plan blob. No padding or
// native struct dumps. Parser bounds every allocation by the exact size.
inline std::vector<uint8_t> Pack(const Data& d) {
    if (!Validate(d)) return {};
    std::vector<uint8_t> bytes;
    const auto put = [&](uint64_t x, unsigned n) {
        for (unsigned i = 0; i < n; ++i) bytes.push_back(uint8_t(x >> (8*i)));
    };
    put(0x31464c47u, 4); // GLF1
    put(d.stateHash, 8); put(d.nodeCount, 4);
    put(d.leaves.size(), 4); put(d.members.size(), 4); put(d.hidden.size(), 4);
    for (const Leaf& l : d.leaves) {
        for (double v : l.bounds.lo) put(std::bit_cast<uint64_t>(v), 8);
        for (double v : l.bounds.hi) put(std::bit_cast<uint64_t>(v), 8);
        put(l.first, 4); put(l.count, 4);
    }
    for (auto v : d.members) put(v, 4);
    for (auto v : d.hidden) put(v, 8);
    return bytes;
}
inline bool Parse(std::span<const uint8_t> bytes, Data& out) {
    out = {};
    if (bytes.size() < 28) return false;
    size_t pos = 0;
    const auto get = [&](unsigned n) {
        uint64_t v = 0;
        for (unsigned i = 0; i < n; ++i) v |= uint64_t(bytes[pos++]) << (8*i);
        return v;
    };
    if (get(4) != 0x31464c47u) return false;
    Data d;
    d.stateHash = get(8); d.nodeCount = uint32_t(get(4));
    const auto nl = get(4), nm = get(4), nh = get(4);
    if (nm > MaxMembers || nl > nm || nh > MaxHidden ||
        28 + nl*56 + nm*4 + nh*8 != bytes.size()) return false;
    d.leaves.resize(size_t(nl)); d.members.resize(size_t(nm)); d.hidden.resize(size_t(nh));
    for (Leaf& l : d.leaves) {
        for (double& v : l.bounds.lo) v = std::bit_cast<double>(get(8));
        for (double& v : l.bounds.hi) v = std::bit_cast<double>(get(8));
        l.first = uint32_t(get(4)); l.count = uint32_t(get(4));
    }
    for (auto& v : d.members) v = uint32_t(get(4));
    for (auto& v : d.hidden) v = get(8);
    if (!Validate(d)) return false;
    out = std::move(d);
    return true;
}
} // namespace tour::gpu_scene::leaf_bake

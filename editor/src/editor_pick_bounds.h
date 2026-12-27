// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Utils/bvh.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace editor::picking {

// Consecutive draw items often belong to one patch of a forest. Reject
// their union first. Keeping draw order preserves equal-distance picks
// and the primary node of a marquee selection. Scattered items just make
// the block less selective. Dynamic items use the same path as static ones.
class PickBounds {
  public:
    struct Entry {
        uint32_t node, mesh;
        tour::Aabb bounds;
    };

    uint64_t topology = UINT64_MAX, transforms = 0, geometry = 0;

    // Accumulate the bounds in a tight loop over the finished entries.
    // Updating the block on every draw would serialize the transform loop.
    template <class Populate> void Rebuild(size_t capacity, Populate populate) {
        rows.clear();
        rows.reserve(capacity);
        populate(rows);
        blocks.clear();
        blocks.reserve((rows.size() + blockSize - 1) / blockSize);
        for (size_t first = 0; first < rows.size(); first += blockSize) {
            auto box = rows[first].bounds;
            const size_t end = std::min(first + blockSize, rows.size());
            for (size_t i = first + 1; i < end; ++i)
                box.expand(rows[i].bounds);
            blocks.push_back(box);
        }
    }

    // The callback still tests each candidate. The rejection limit can
    // tighten as closer hits are found. Keep the final partial block.
    template <class Intersects, class Visit>
    void ForEachCandidate(Intersects intersects, Visit visit) const {
        size_t first = 0;
        for (const auto& box : blocks) {
            if (intersects(box)) {
                const size_t end = std::min(first + blockSize, rows.size());
                for (size_t i = first; i < end; ++i)
                    visit(rows[i]);
            }
            first += blockSize;
        }
    }

  private:
    static constexpr size_t blockSize = 16;
    std::vector<Entry> rows;
    std::vector<tour::Aabb> blocks;
};

} // namespace editor::picking

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Utils/bvh.h>
#include <Engine/Utils/parallel.h>
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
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
        uint32_t item = UINT32_MAX;
    };

    uint64_t topology = UINT64_MAX, transforms = 0, geometry = 0;

    // Accumulate the bounds in a tight loop over the finished entries.
    // Updating the block on every draw would serialize the transform loop.
    template <class Populate> void Rebuild(size_t capacity, Populate populate) {
        valid = false;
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

    // Camera-space rendering needs draw indices, including repeated meshes
    // of the same node. Keep the original material order and test visibility
    // at draw time, since hide/isolate changes don't rebuild these bounds.
    void ClipDraws(const glm::mat4& viewProj, std::vector<uint32_t>& out) const {
        out.clear();
        const auto m = glm::transpose(viewProj);
        // Vulkan depth spans [0,w] even when the projection uses reverse Z.
        const glm::vec4 planes[] = {
            m[3] + m[0], m[3] - m[0], m[3] + m[1], m[3] - m[1], m[2], m[3] - m[2]};
        auto visible = [&](const tour::Aabb& b) { return tour::aabbInFrustum(planes, 6, b); };
        ForEachCandidate(visible, [&](const Entry& entry) {
            if (visible(entry.bounds))
                out.push_back(entry.item);
        });
    }

    struct BoxQuery {
        glm::mat4 viewProj;
        glm::vec4 pixels; // sorted left, top, right, bottom
        glm::uvec2 extent;
        size_t nodeCount;
        bool operator==(const BoxQuery&) const = default;
    };

    // The TCP cursor and the viewport consume the same ordered list. A
    // rebuild invalidates it. Hidden flags also change without rebuilding
    // spatial data, including isolate and edits to meshless ancestors.
    // The returned span is borrowed until the next query or rebuild.
    template <class Match>
    std::span<const uint32_t> BoxNodes(const BoxQuery& query,
                                       const std::vector<uint8_t>& hidden,
                                       Match match) const {
        if (valid && query == last && hidden == lastHidden)
            return hits;
        valid = false;
        hits.clear();
        const auto width = query.extent.x, height = query.extent.y;
        if (!width || !height)
            return {};
        const auto matrix = glm::transpose(query.viewProj);
        const auto x = [&](float px) { return matrix[0] - (2.f * px / width - 1.f) * matrix[3]; };
        const auto y = [&](float py) { return matrix[1] - (2.f * py / height - 1.f) * matrix[3]; };
        const auto& r = query.pixels;
        const glm::vec4 planes[] = {x(r.x),
                                    -x(std::min(r.z, float(width))),
                                    y(r.y),
                                    -y(std::min(r.w, float(height))),
                                    matrix[2],
                                    matrix[3] - matrix[2]};
        // Only surviving blocks need work. If the opposite extreme is
        // inside too, every member fits and only visibility needs testing.
        std::vector<Block> candidates;
        candidates.reserve(blocks.size());
        for (size_t i = 0; i < blocks.size(); ++i) {
            const auto& b = blocks[i];
            if (!tour::aabbInFrustum(planes, 6, b))
                continue;
            bool inside = true;
            for (const auto& plane : planes) {
                const glm::vec3 nearest(plane.x >= 0 ? b.mn.x : b.mx.x,
                                        plane.y >= 0 ? b.mn.y : b.mx.y,
                                        plane.z >= 0 ? b.mn.z : b.mx.z);
                if (glm::dot(glm::vec3(plane), nearest) + plane.w <= 0.f) {
                    inside = false;
                    break;
                }
            }
            candidates.push_back({i * blockSize, inside});
        }
        // Independent, disjoint masks. Resolve duplicates serially in draw
        // order so parallel completion never changes the primary node.
        const auto parts = tour::parallel::partCount(1 + candidates.size() / 1024);
        tour::parallel::runParts(parts, [&](size_t part) {
            for (size_t i = candidates.size() * part / parts;
                 i < candidates.size() * (part + 1) / parts;
                 ++i) {
                auto& block = candidates[i];
                const size_t count = std::min(blockSize, rows.size() - block.first);
                for (size_t j = 0; j < count; ++j) {
                    const auto& row = rows[block.first + j];
                    if (row.node < query.nodeCount && row.bounds.mn.x <= row.bounds.mx.x &&
                        (block.inside || tour::aabbInFrustum(planes, 6, row.bounds)) &&
                        match(row, block.inside))
                        block.mask |= 1u << j;
                }
            }
        });
        std::vector<uint8_t> selected(query.nodeCount);
        for (const auto& block : candidates) {
            for (auto mask = block.mask; mask; mask &= mask - 1) {
                const auto n = rows[block.first + std::countr_zero(mask)].node;
                if (!selected[n]) {
                    selected[n] = 1;
                    hits.push_back(n);
                }
            }
        }
        last = query;
        lastHidden = hidden;
        valid = true;
        return hits;
    }

  private:
    struct Block {
        size_t first;
        bool inside;
        uint32_t mask = 0;
    };
    mutable bool valid = false;
    mutable BoxQuery last{};
    mutable std::vector<uint8_t> lastHidden;
    mutable std::vector<uint32_t> hits;
    static constexpr size_t blockSize = 16;
    static_assert(blockSize <= 32);
    std::vector<Entry> rows;
    std::vector<tour::Aabb> blocks;
};

} // namespace editor::picking

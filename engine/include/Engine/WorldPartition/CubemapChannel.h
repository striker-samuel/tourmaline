// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Renderer/cubemap.h>
#include <Engine/WorldPartition/WorldChannels.h>
#include <span>

namespace tour::worldchannels {

// An immutable snapshot shared by game queries and the renderer. Row IDs
// are manifest ordinals. Only the permutation changes during construction.
// A single BVH serves both automatic reflection selection and all diffuse samples.
class CubemapField {
  public:
    using Row = smvk::CubemapManifestEntry;
    struct Hit {
        uint32_t row;
        float distanceSquared;
        bool covers;

        bool operator<(const Hit& b) const {
            if (covers != b.covers)
                return covers;
            if (distanceSquared != b.distanceSquared)
                return distanceSquared < b.distanceSquared;
            return row < b.row;
        }
    };
    explicit CubemapField(std::vector<Row> rows) : rows_(std::move(rows)) {
        for (uint32_t i = 0; i < rows_.size(); ++i) {
            if (rows_[i].pinned)
                pins_.push_back(i);
            if (!rows_[i].pinned || !rows_[i].diffuse.empty())
                order_.push_back(i);
            if (!rows_[i].pinned && !rows_[i].diffuseOnly)
                streamable_ = true;
        }
        if (!order_.empty())
            Build(0, uint32_t(order_.size()));
    }
    std::span<const Row> Rows() const {
        return rows_;
    }
    std::span<const uint32_t> Pins() const {
        return pins_;
    }

    // Top K streamable probes. A large capture covering the eye outranks
    // a nearer non-covering one. Scratch is bounded by the caller's span.
    std::span<Hit> Query(glm::vec3 eye,
                         std::span<Hit> output,
                         std::span<const uint8_t> failed = {},
                         size_t* tested = nullptr) const {
        return QueryImpl(eye, output, failed, tested, false);
    }

    // Diffuse lighting includes manual captures even when their GGX texture is absent.
    std::span<Hit> QueryDiffuse(glm::vec3 point, std::span<Hit> output) const {
        return QueryImpl(point, output, {}, nullptr, true);
    }

  private:
    bool streamable_ = false;
    std::span<Hit> QueryImpl(glm::vec3 eye,
                             std::span<Hit> output,
                             std::span<const uint8_t> failed,
                             size_t* tested,
                             bool diffuse) const {
        if (tested)
            *tested = 0;
        if ((!diffuse && !streamable_) || nodes_.empty() || output.empty() ||
            !std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z))
            return {};
        size_t count = 0;
        auto lowerBound = [&](const Node& n) {
            const auto v = eye - glm::clamp(eye, n.lo, n.hi);
            const float d2 = glm::dot(v, v);
            // Row 0 is an optimistic tie break, even for coincident probes.
            return Hit{0, d2, d2 <= n.maxReachSquared};
        };
        auto visit = [&](auto&& self, uint32_t index, Hit best) -> void {
            if (count == output.size() && !(best < output.front()))
                return;
            const auto& n = nodes_[index];
            if (n.left) {
                auto a = n.left, b = n.right;
                Hit nearHit = lowerBound(nodes_[a]), farHit = lowerBound(nodes_[b]);
                if (farHit < nearHit) {
                    std::swap(a, b);
                    std::swap(nearHit, farHit);
                }
                self(self, a, nearHit);
                self(self, b, farHit);
                return;
            }
            for (uint32_t j = n.begin; j < n.end; ++j) {
                uint32_t id = order_[j];
                const Row& row = rows_[id];
                if (diffuse ? row.diffuse.empty() : (row.pinned || row.diffuseOnly))
                    continue;
                if (id < failed.size() && failed[id])
                    continue;
                if (tested)
                    ++*tested;
                const auto v = eye - row.position;
                const float d2 = glm::dot(v, v);
                const float reach = row.influenceRadius + row.fadeRadius;
                Hit hit{id, d2, d2 <= reach * reach};
                if (count == output.size()) {
                    if (!(hit < output.front()))
                        continue;
                    std::pop_heap(output.begin(), output.end());
                    --count;
                }
                output[count++] = hit;
                std::push_heap(output.begin(), output.begin() + count);
            }
        };
        visit(visit, 0, lowerBound(nodes_[0]));
        auto hits = output.first(count);
        std::sort_heap(hits.begin(), hits.end());
        return hits;
    }

  private:
    struct Node {
        glm::vec3 lo, hi;
        float maxReachSquared = 0;
        uint32_t begin, end, left = 0, right = 0;
    };
    // Split only occupied ranges along the widest axis. Median splitting
    // bounds recursion even in long corridors or piles of identical centers.
    uint32_t Build(uint32_t begin, uint32_t end) {
        const auto id = uint32_t(nodes_.size());
        Node n{};
        n.begin = begin;
        n.end = end;
        n.lo = n.hi = rows_[order_[begin]].position;
        for (uint32_t i = begin; i < end; ++i) {
            const Row& row = rows_[order_[i]];
            n.lo = glm::min(n.lo, row.position);
            n.hi = glm::max(n.hi, row.position);
            const float reach = row.influenceRadius + row.fadeRadius;
            n.maxReachSquared = std::max(n.maxReachSquared, reach * reach);
        }
        nodes_.push_back(n);
        if (end - begin > 8) {
            const auto extent = n.hi - n.lo;
            int axis = extent.y > extent.x ? 1 : 0;
            if (extent.z > extent[axis])
                axis = 2;
            uint32_t mid = begin + (end - begin) / 2;
            std::nth_element(order_.begin() + begin,
                             order_.begin() + mid,
                             order_.begin() + end,
                             [&](uint32_t a, uint32_t b) {
                                 float x = rows_[a].position[axis], y = rows_[b].position[axis];
                                 return x == y ? a < b : x < y;
                             });
            n.left = Build(begin, mid);
            n.right = Build(mid, end);
            nodes_[id] = n;
        }
        return id;
    }
    std::vector<Row> rows_;
    std::vector<uint32_t> pins_, order_;
    std::vector<Node> nodes_;
};

class CubemapChannel final : public IWorldChannel {
  public:
    static constexpr ChannelId Id = 0x435542454d415053ull; // CUBEMAPS
    explicit CubemapChannel(WorldId world)
        : desc_{Id,
                world,
                "environment.reflections",
                Domain::SpatialObjects,
                ValueKind::Opaque,
                worldpartition::StreamLayer::Environment} {}
    const ChannelDesc& Descriptor() const noexcept override {
        return desc_;
    }
    // Existing views keep their old row ordinals until they reload as well.
    void Publish(std::shared_ptr<const CubemapField> field) {
        field_ = std::move(field);
    }
    std::shared_ptr<const CubemapField> Snapshot() const {
        return field_;
    }

  private:
    ChannelDesc desc_;
    std::shared_ptr<const CubemapField> field_;
};
} // namespace tour::worldchannels

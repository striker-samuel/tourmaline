// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/CubemapChannel.h>
#include <array>
#include <cmath>

namespace tour::worldchannels {

// A fixed working set per view. Cache the four contributing probe IDs at
// each world lattice point, independent of reflection streaming and time.
// Scrolling replaces only the entering slabs. Clock changes touch no BVH.
class DiffuseProbeGrid {
  public:
    static constexpr int X = 12, Y = 6, Z = 12, Count = X * Y * Z, Levels = 2;
    struct Sample {
        float rgb[9][3];
        float coverage;
    };
    struct Block {
        glm::vec4 originStep[Levels];
        Sample samples[Levels * Count];
    };
    static_assert(sizeof(Sample) == 112 && offsetof(Block, samples) == 32);

    explicit DiffuseProbeGrid(const CubemapField& field) {
        std::vector<float> radii;
        for (const auto& r : field.Rows())
            if (!r.diffuse.empty())
                radii.push_back(r.influenceRadius);
        if (!radii.empty()) {
            auto mid = radii.begin() + radii.size() / 2;
            std::nth_element(radii.begin(), mid, radii.end());
            // Even the smallest automatic grid should reach remote terrain.
            // Each outer cell spans four inner steps, with five cells to the edge.
            spacing_ = std::clamp(*mid * 0.5f, 128.f, 4096.f);
        }
    }

    bool Update(const CubemapField& field,
                glm::vec3 eye,
                float metres,
                gi::ProbePair solar,
                float night) {
        if (spacing_ == 0 || !std::isfinite(metres) || metres < 0)
            return false;
        float step = metres > 0 ? std::clamp(metres, 0.25f, 4096.f) : spacing_;
        // The integer ring addressing also needs exact adjacent float positions.
        for (int c = 0; c < 3; ++c)
            if (!std::isfinite(eye[c]) || std::abs(eye[c] / step) > 16000000.f)
                return false;
        bool active = false;
        for (int level = 0; level < Levels; ++level, step *= 4) {
            glm::ivec3 first =
                glm::ivec3(glm::floor(eye / step)) - glm::ivec3(X / 2 - 1, Y / 2 - 1, Z / 2 - 1);
            data_.originStep[level] = glm::vec4(glm::vec3(first) * step, step);
            for (int z = 0; z < Z; ++z)
                for (int y = 0; y < Y; ++y)
                    for (int x = 0; x < X; ++x) {
                        auto cell = first + glm::ivec3(x, y, z);
                        auto wrap = [](int i, int n) { return (i % n + n) % n; };
                        auto& node = nodes_[level * Count + wrap(cell.x, X) +
                                            X * (wrap(cell.y, Y) + Y * wrap(cell.z, Z))];
                        if (node.step != step || node.cell != cell) {
                            node.cell = cell;
                            node.step = step;
                            Gather(field, glm::vec3(cell) * step, node);
                        }
                        auto& dst = data_.samples[level * Count + x + X * (y + Y * z)];
                        dst = {};
                        if (!node.count)
                            continue;
                        active = true;
                        dst.coverage = node.coverage;
                        for (int i = 0; i < node.count; ++i) {
                            const auto& row = field.Rows()[node.ids[i]];
                            const auto pair = row.solar ? solar
                                                        : (row.hasNight ? gi::ProbePair{0, 1, night}
                                                                        : gi::ProbePair{});
                            const auto& a = row.diffuse[pair.a];
                            const auto& b = row.diffuse[pair.b];
                            const float wb = node.weights[i] * pair.weight;
                            const float wa = node.weights[i] - wb;
                            for (int j = 0; j < 9; ++j)
                                for (int k = 0; k < 3; ++k)
                                    dst.rgb[j][k] += wa * a[j][k] + wb * b[j][k];
                        }
                    }
        }
        return active;
    }
    const Block& Data() const {
        return data_;
    }

  private:
    struct Node {
        glm::ivec3 cell{};
        float step = 0;
        uint32_t ids[4]{};
        float weights[4]{};
        int count = 0;
        float coverage = 0;
    };
    static void Gather(const CubemapField& field, glm::vec3 p, Node& node) {
        node.count = 0;
        node.coverage = 0;
        auto candidate = [&](uint32_t id, float d2) {
            const auto& r = field.Rows()[id];
            if (r.diffuse.size() != r.KeyCount())
                return;
            float d = std::sqrt(d2);
            float fade = d <= r.influenceRadius
                             ? 1.f
                             : (r.fadeRadius > 0
                                    ? std::max(0.f, 1.f - (d - r.influenceRadius) / r.fadeRadius)
                                    : 0.f);
            if (fade <= 0)
                return;
            node.coverage = std::max(node.coverage, fade);
            float w = fade / std::max(d2, 0.01f);
            node.ids[node.count] = id;
            node.weights[node.count++] = w;
        };
        std::array<CubemapField::Hit, 4> scratch;
        for (auto hit : field.QueryDiffuse(p, scratch))
            if (hit.covers)
                candidate(hit.row, hit.distanceSquared);
        float total = 0;
        for (int i = 0; i < node.count; ++i)
            total += node.weights[i];
        for (int i = 0; i < node.count; ++i)
            node.weights[i] *= node.coverage / total;
    }
    float spacing_ = 0;
    std::array<Node, Count * Levels> nodes_{};
    Block data_{};
};
} // namespace tour::worldchannels

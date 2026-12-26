// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Asset/tour.h>
#include <Engine/Placement/placement_terrain.h>
#include <Engine/Rendergraph/terrain_height_edit.h>
#include <map>
#include <string_view>

namespace editor::brush {

// A procedural terrain owns a float grid. Save the reproducible stamps and
// keep a sparse, transient before-image for the entire drag. Unlike a patch
// per stamp, overlap never increases the number of undo samples.
struct GroupStroke {
    using Op = tour::TerrainBrushOp;
    using Rect = tour::terrain_lod::HeightEdit;
    struct Dab {
        Op op;
        glm::vec4 at; // XZ, radius, flatten target
        double strength;
        tour::brush::Tip tip;
    };
    struct Block {
        uint32_t x, z, width, height;
        std::vector<float> samples;
    };
    static constexpr std::string_view names[] = {"raise", "lower", "flatten", "smooth", "rake"};
    std::vector<Dab> dabs;
    std::map<uint32_t, Block> before;
    Rect area;

    bool read(const tour::Command& cmd) {
        for (size_t i = 0; i < std::size(names); ++i) {
            if (names[i] == cmd.text) {
                dabs.push_back({Op(i), cmd.vec4, cmd.number, cmd.terrainTip});
                return true;
            }
        }
        return false;
    }

    void write(tour::Command& cmd, size_t i) const {
        const auto& dab = dabs[i];
        cmd.verb = tour::Verb::TerrainPaint;
        cmd.text = names[size_t(dab.op)];
        cmd.vec4 = dab.at;
        cmd.number = dab.strength;
        cmd.terrainTip = dab.tip;
        cmd.flag = i != 0;
    }

    // Only the newly appended dabs are applied during a drag. On redo
    // all dabs run in order, preserving the original undo data.
    Rect apply(tour::TerrainGroupData& g, size_t first = 0) {
        Rect dirty;
        const uint32_t res = g.heights.width;
        constexpr uint32_t side = 16;
        for (size_t i = first; i < dabs.size(); ++i) {
            const auto& dab = dabs[i];
            const auto& p = dab.at;
            uint32_t x0, x1, z0, z1;
            tour::TerrainBrushBox(g, p.x, p.y, p.z, x0, x1, z0, z1);
            dirty.include(x0, z0);
            dirty.include(x1, z1);
            for (auto z = z0 / side * side; z <= z1; z += side) {
                for (auto x = x0 / side * side; x <= x1; x += side) {
                    auto [it, inserted] = before.try_emplace(z * res + x);
                    if (!inserted)
                        continue;
                    auto& block = it->second;
                    block.x = x;
                    block.z = z;
                    tour::TerrainCopyBox(g,
                                         x,
                                         std::min(x + side, res) - 1,
                                         z,
                                         std::min(z + side, res) - 1,
                                         block.samples,
                                         block.width,
                                         block.height);
                }
            }
            tour::TerrainBrushStamp(g, dab.op, p.x, p.y, p.z, float(dab.strength), p.w, dab.tip);
        }
        if (!dirty.empty()) {
            area.include(dirty.x0, dirty.z0);
            area.include(dirty.x1 - 1, dirty.z1 - 1);
        }
        return dirty;
    }

    void restore(tour::TerrainGroupData& g) const {
        for (const auto& [key, b] : before)
            tour::TerrainWriteBox(
                g, b.x, b.x + b.width - 1, b.z, b.z + b.height - 1, b.samples, b.width);
    }
};
} // namespace editor::brush

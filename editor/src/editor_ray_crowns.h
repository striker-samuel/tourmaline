// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Authoring only. Project-local column bundles never enter a scene or pak.
#include <Engine/Renderer/ray_hulls.h>
#include <map>
#include <string_view>

namespace editor::crowns {
using tour::ray_hulls::Bake;
using tour::ray_hulls::Column;
using tour::ray_hulls::Plan;
using tour::ray_hulls::Point;
struct Shape {
    std::vector<Column> columns;
    float reach{};
};
using Library = std::map<std::string, Shape, std::less<>>;
inline constexpr size_t MaxBytes = 16u << 20;

// Match the exact URI first, then the content-relative key used in
// ecotopes.placement. The directory is configured per project.
inline const Shape* Find(const Library& lib, std::string_view uri, std::string_view prefix) {
    auto it = lib.find(uri);
    if (it == lib.end() && !prefix.empty() && uri.starts_with(prefix))
        it = lib.find(uri.substr(prefix.size()));
    return it != lib.end() ? &it->second : nullptr;
}

// tools/isosurface.py write_crowns. Keys are exact asset URIs, never filenames
// to resolve. Decode the entire library before exposing any of it to a bake.
inline bool Decode(std::span<const uint8_t> bytes, Library& dest) {
    uint32_t header[4];
    static_assert(sizeof(Column) == 20);
    if (bytes.size() < sizeof(header) || bytes.size() > MaxBytes)
        return false;
    std::memcpy(header, bytes.data(), sizeof(header));
    const auto [magic, version, checksum, meshes] = header;
    if (magic != 0x4e524354 || version != 1 || !meshes || meshes > 4096 ||
        tour::ray_hulls::wire::Checksum(bytes) != checksum)
        return false;
    bytes = bytes.subspan(sizeof(header));
    Library next;
    for (uint32_t i = 0; i < meshes; ++i) {
        uint32_t record[2];
        if (bytes.size() < sizeof(record))
            return false;
        std::memcpy(record, bytes.data(), sizeof(record));
        bytes = bytes.subspan(sizeof(record));
        const auto [length, count] = record;
        if (!length || length > 4096 || !count || count > 65536 ||
            bytes.size() < length + count * sizeof(Column))
            return false;
        std::string uri(reinterpret_cast<const char*>(bytes.data()), length);
        if (uri.find('\0') != uri.npos || next.contains(uri))
            return false;
        bytes = bytes.subspan(length);
        auto& shape = next[uri];
        shape.columns.resize(count);
        std::memcpy(shape.columns.data(), bytes.data(), count * sizeof(Column));
        bytes = bytes.subspan(count * sizeof(Column));
        for (auto v : shape.columns) {
            const float reach = std::hypot(v.x, v.z) + v.radius;
            if (!(v.radius > 0 && reach <= 256 && v.bottom < v.top && v.bottom >= -1024 &&
                  v.top <= 1024))
                return false;
            shape.reach = std::max(shape.reach, reach);
        }
    }
    if (!bytes.empty())
        return false;
    dest.swap(next);
    return true;
}

// Collapse samples of ONE tree at the chosen bake resolution before
// admitting them to the shared, bounded sort. Keep separate intervals
// for different trees and materials. No grid survives a rebuild.
class Projector {
    struct Interval {
        float lo, hi;
    };
    struct Tile {
        int x, z, step;
        std::array<Interval, 256> cells{};
    };
    Bake scratch;
    std::vector<Tile> tiles;
    size_t visited{};

  public:
    bool add(Bake& dest,
             const Plan& plan,
             const Shape& shape,
             Point root,
             float yaw,
             float scale,
             uint32_t material) {
        if (shape.columns.empty() || !(scale > 0 && scale * shape.reach <= Plan::Width) ||
            !std::isfinite(yaw) || !plan.valid())
            return false;
        return project(dest, plan, shape, material, true, [&](Bake& temp) {
            temp.AddColumns(shape.columns, root, yaw, scale, material, true, &plan);
            return true;
        });
    }

    // The graph path also projects rotated, non-uniformly scaled placements.
    // Share the sample budget across all outputs of the complete job.
    template <class Fill>
    bool project(Bake& dest,
                 const Plan& plan,
                 const Shape& shape,
                 uint32_t material,
                 bool crown,
                 Fill fill) {
        visited += shape.columns.size();
        if (shape.columns.empty() || visited > (32u << 20))
            return false;
        scratch.Reset();
        if (!fill(scratch) || scratch.overflow)
            return false;
        tiles.clear();
        // Reach is at most one tile, hence at most nine small grids.
        for (const auto& e : scratch.entries) {
            auto it = std::find_if(tiles.begin(), tiles.end(), [&](const Tile& t) {
                return t.x == e.x && t.z == e.z;
            });
            auto& t = it != tiles.end()
                          ? *it
                          : tiles.emplace_back(
                                Tile{e.x, e.z, Bake::CellSize(plan.lod, e.x, e.z, plan.x, plan.z)});
            Bake::ForCells(
                e.s, float(e.x * Plan::Width), float(e.z * Plan::Width), t.step, [&](int x, int z) {
                    auto& interval = t.cells[z * 16 + x];
                    if (interval.lo == interval.hi)
                        interval = {e.s.bottom, e.s.top};
                    else {
                        interval.lo = std::min(interval.lo, e.s.bottom);
                        interval.hi = std::max(interval.hi, e.s.top);
                    }
                });
        }
        const auto before = dest.stats.stamps;
        for (const auto& t : tiles) {
            const int n = Plan::Width / t.step;
            for (int z = 0; z < n; ++z)
                for (int x = 0; x < n; ++x) {
                    const auto h = t.cells[z * 16 + x];
                    if (h.hi > h.lo)
                        dest.Add({t.x * Plan::Width + (x + .5f) * t.step,
                                  t.z * Plan::Width + (z + .5f) * t.step,
                                  h.lo,
                                  h.hi,
                                  .5f,
                                  .5f,
                                  material,
                                  crown,
                                  true},
                                 &plan);
                }
        }
        // Statistics count source placements, not temporary cell records.
        dest.stats.stamps = before + (dest.stats.stamps != before);
        return !dest.overflow;
    }
};
} // namespace editor::crowns

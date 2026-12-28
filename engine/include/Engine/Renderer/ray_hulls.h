// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// CPU reference baker. No graphics headers, camera state or frame RNG.
// Coordinates are Y-up metres. The caller owns and reuses the working set.
#include <Engine/Renderer/ray_hull_asset.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <tuple>
#include <vector>

namespace tour::ray_hulls {
struct Stamp {
    float x, z, bottom, top, rx, rz;
    uint32_t material;
    bool crown;
    bool measured{}; // Explicit vertical interval, already cropped in asset space.
};
struct Column {
    float x, z, bottom, top, radius;
};
struct Run {
    uint32_t material, first, count;
    bool upper;
};
struct Cell {
    float lo{}, hi{};
    uint32_t material{};
    bool crown{};
    bool operator==(const Cell&) const = default;
    bool valid() const {
        return hi > lo;
    }
};
struct Entry {
    int x, z;
    Stamp s;
};
inline uint32_t Noise(int x, int z) {
    uint32_t h = uint32_t(x) * 0x9e3779b9u ^ uint32_t(z) * 0x85ebca6bu;
    h = (h ^ (h >> 16)) * 0x7feb352du;
    h = (h ^ (h >> 15)) * 0x846ca68bu;
    return h ^ (h >> 16);
}

// Each footprint belongs to every intersected tile. The half-open grid
// prevents duplicate caps at boundaries, including west/south of zero.
struct Bake {
    static constexpr int Width = Plan::Width;
    static constexpr uint32_t MaxEntries = 1u << 20;
    static constexpr uint32_t MaxVertices = Asset::MaxVertices;
    std::vector<Entry> entries;
    std::vector<Point> vertices;
    std::vector<uint32_t> indices;
    std::vector<Run> runs;
    Stats stats{};
    bool overflow{};

    void Reset() {
        entries.clear();
        vertices.clear();
        indices.clear();
        runs.clear();
        stats = {};
        overflow = false;
    }
    void Add(Stamp s, const Plan* limit = nullptr) {
        if (overflow ||
            !(std::abs(s.x) < 1.e6f && std::abs(s.z) < 1.e6f && std::abs(s.bottom) < 1.e6f &&
              std::abs(s.top) < 1.e6f && s.top > s.bottom && s.rx > 0 && s.rz > 0 &&
              s.rx <= Width && s.rz <= Width))
            return;
        const auto start = entries.size();
        for (int z = int(std::floor((s.z - s.rz) / Width)); z * Width < s.z + s.rz; ++z)
            for (int x = int(std::floor((s.x - s.rx) / Width)); x * Width < s.x + s.rx; ++x) {
                if (limit && (std::abs(z - limit->z) > limit->radius ||
                              std::abs(x - limit->x) > limit->radius))
                    continue;
                if (entries.size() >= MaxEntries) {
                    overflow = true;
                    return;
                }
                entries.push_back({x, z, s});
            }
        stats.stamps += start != entries.size();
    }

    // Shared by the regular tile pass and the offline per-crown reduction.
    template <class Fn>
    static void ForCells(const Stamp& s, float ox, float oz, int step, Fn visit) {
        const int n = Width / step;
        const auto from = [&](float p) { return std::clamp(int(std::floor(p / step)), 0, n); };
        const int x0 = from(s.x - s.rx - ox), z0 = from(s.z - s.rz - oz);
        for (int z = z0; z < n && oz + z * step < s.z + s.rz; ++z)
            for (int x = x0; x < n && ox + x * step < s.x + s.rx; ++x) {
                // Closest point on the cell to the ellipse centre.
                const float dx = std::max(0.f, std::abs(ox + (x + .5f) * step - s.x) - .5f * step);
                const float dz = std::max(0.f, std::abs(oz + (z + .5f) * step - s.z) - .5f * step);
                if (dx * dx / (s.rx * s.rx) + dz * dz / (s.rz * s.rz) >= 1.f)
                    continue;
                visit(x, z);
            }
    }

    // tools/touriso.py columns.inc initializer. Use for selected detailed
    // prototypes only. Every column consumes the normal tile entry budget.
    void AddColumns(std::span<const Column> columns,
                    Point origin,
                    float yaw,
                    float scale,
                    uint32_t material,
                    bool crown,
                    const Plan* limit = nullptr) {
        if (!(scale > 0) || !std::isfinite(scale) || !std::isfinite(yaw))
            return;
        const float c = std::cos(yaw), s = std::sin(yaw);
        for (auto v : columns) {
            if (overflow)
                break;
            Add({origin.x + scale * (c * v.x + s * v.z),
                 origin.z + scale * (c * v.z - s * v.x),
                 origin.y + scale * v.bottom,
                 origin.y + scale * v.top,
                 scale * v.radius,
                 scale * v.radius,
                 material,
                 crown,
                 true},
                limit);
        }
    }

    static int CellSize(int lod, int x, int z, int anchorX, int anchorZ) {
        if (lod)
            return 1 << lod;
        const double d = std::hypot(double(x) - anchorX, double(z) - anchorZ);
        return d < 3 ? 2 : d < 8 ? 4 : 8;
    }

    // Fixed LOD pins make comparisons repeatable. Auto uses the centre of
    // the authored 32 m anchor tile. Camera movement never changes the bake.
    bool Build(int lod, int breach, int eyeX = 0, int eyeZ = 0) {
        if (overflow || lod < 0 || lod > 3 || breach < 0 || breach > 100)
            return false;
        const auto key = [](const Entry& e) {
            const auto& s = e.s;
            return std::tuple(
                e.x, e.z, s.top, s.bottom, s.material, s.x, s.z, s.rx, s.rz, s.crown, s.measured);
        };
        std::sort(entries.begin(), entries.end(), [&](const Entry& a, const Entry& b) {
            return key(a) < key(b);
        });
        for (size_t i = 0; i < entries.size();) {
            const int x = entries[i].x, z = entries[i].z;
            size_t end = i + 1;
            while (end < entries.size() && entries[end].x == x && entries[end].z == z)
                ++end;
            const int step = CellSize(lod, x, z, eyeX, eyeZ);
            Tile(i, end, x * Width, z * Width, step, uint32_t(breach));
            if (overflow)
                return false;
            i = end;
        }
        stats.triangles = uint32_t(indices.size() / 3);
        return true;
    }

  private:
    // The top-down material map is categorical. Each strip uses its winning
    // prototype's hit material, so a metallic rock never averages into leaves.
    void Box(float x, float z, float X, float Z, Cell c, bool upper) {
        if (vertices.size() + 8 > MaxVertices) {
            overflow = true;
            return;
        }
        if (runs.empty() || runs.back().material != c.material || runs.back().upper != upper)
            runs.push_back({c.material, uint32_t(indices.size()), 0, upper});
        const auto base = uint32_t(vertices.size());
        vertices.insert(vertices.end(),
                        {{x, c.lo, z},
                         {X, c.lo, z},
                         {X, c.lo, Z},
                         {x, c.lo, Z},
                         {x, c.hi, z},
                         {X, c.hi, z},
                         {X, c.hi, Z},
                         {x, c.hi, Z}});
        // Outward winding, including the underside seen by probes below.
        constexpr uint32_t faces[] = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1,
                                      1, 5, 6, 1, 6, 2, 2, 6, 7, 2, 7, 3, 3, 7, 4, 3, 4, 0};
        for (auto k : faces)
            indices.push_back(base + k);
        runs.back().count += 36;
    }

    void Tile(size_t first, size_t end, int ox, int oz, int step, uint32_t breach) {
        ++stats.tiles;
        // Two means on local height, never absolute altitude. Reject weak
        // separation so a hillside of equal trees stays one crown layer.
        float a = 1.e9f, b = 0;
        for (size_t i = first; i < end; ++i) {
            const auto& s = entries[i].s;
            if (s.measured)
                continue;
            a = std::min(a, s.top - s.bottom);
            b = std::max(b, s.top - s.bottom);
        }
        for (int pass = 0; pass < 4; ++pass) {
            double sums[2]{};
            unsigned n[2]{};
            for (size_t i = first; i < end; ++i) {
                const auto& s = entries[i].s;
                if (s.measured)
                    continue;
                const float h = s.top - s.bottom;
                const int k = h > (a + b) * .5f;
                sums[k] += h;
                ++n[k];
            }
            if (!n[0] || !n[1])
                break;
            a = float(sums[0] / n[0]);
            b = float(sums[1] / n[1]);
        }
        const bool split = b - a >= std::max(2.f, .30f * b);
        stats.splitTiles += split;
        const int n = Width / step;
        std::array<Cell, 256> grid[2]{};
        const float q = step * .25f;
        for (size_t i = first; i < end; ++i) {
            const auto& s = entries[i].s;
            const float h = s.top - s.bottom;
            const bool upper = split && !s.measured ? h > (a + b) * .5f : s.crown;
            ForCells(s, ox, oz, step, [&](int x, int z) {
                float bottom = s.bottom + (s.crown && !s.measured ? .55f * h : 0.f);
                // Several sub-cell samples cover one output prism. The
                // sorted last sample owns its top, retain the lowest base.
                const auto prev = grid[upper][z * n + x];
                if (s.measured && prev.valid() && prev.material == s.material &&
                    prev.crown == s.crown)
                    bottom = std::min(bottom, prev.lo);
                grid[upper][z * n + x] = {
                    std::floor(bottom / q) * q, std::ceil(s.top / q) * q, s.material, s.crown};
            });
        }
        for (int i = 0; i < n * n; ++i) {
            auto& high = grid[1][i];
            auto& low = grid[0][i];
            // Punch the whole column, including the bottom face. A rejected
            // cap alone would immediately self-occlude on the underside.
            if (high.valid() && high.crown &&
                Noise(ox / step + i % n, oz / step + i / n) % 100 < breach) {
                high = {};
                ++stats.holes;
            }
            if (high.valid() && low.valid() && high.lo < low.hi && high.hi > low.lo)
                low.hi = high.lo;
        }
        // Greedy equal-height rectangles keep disconnected islands and holes.
        for (int layer = 0; layer < 2; ++layer) {
            auto& cells = grid[layer];
            for (int z = 0; z < n; ++z)
                for (int x = 0; x < n; ++x) {
                    const Cell c = cells[z * n + x];
                    if (!c.valid())
                        continue;
                    int X = x + 1, Z = z + 1;
                    while (X < n && cells[z * n + X] == c)
                        ++X;
                    while (Z < n && std::all_of(
                                        cells.begin() + Z * n + x,
                                        cells.begin() + Z * n + X,
                                        [c](Cell v) { return v == c; }))
                        ++Z;
                    // Count the occupied area from the rectangles that actually
                    // survive clipping, independent of the hole-punching pass.
                    (layer ? stats.upper : stats.lower) += uint32_t((X - x) * (Z - z));
                    Box(float(ox + x * step),
                        float(oz + z * step),
                        float(ox + X * step),
                        float(oz + Z * step),
                        c,
                        layer != 0);
                    for (int row = z; row < Z; ++row)
                        std::fill(cells.begin() + row * n + x, cells.begin() + row * n + X, Cell{});
                }
        }
    }
};

// Group by layer and material offline, including index remapping. The
// runtime consumes these positions and indices in their final draw order.
inline bool Encode(Bake& bake,
                   const Plan& plan,
                   std::span<const std::string> palette,
                   std::vector<uint8_t>& output) {
    if (bake.overflow || !plan.valid() || !bake.stats.stamps ||
        bake.vertices.size() > Asset::MaxVertices ||
        bake.indices.size() != bake.vertices.size() / 8 * 36 ||
        bake.stats.triangles != bake.indices.size() / 3)
        return false;
    std::sort(bake.runs.begin(), bake.runs.end(), [](Run a, Run b) {
        return std::tie(a.upper, a.material, a.first) < std::tie(b.upper, b.material, b.first);
    });
    wire::Header h{wire::Magic,
                   1,
                   0,
                   plan,
                   bake.stats,
                   uint32_t(bake.vertices.size()),
                   uint32_t(bake.indices.size()),
                   0};
    std::vector<uint8_t> bytes(sizeof(h));
    const auto append = [&](const void* data, size_t count) {
        if (count) {
            const auto* start = static_cast<const uint8_t*>(data);
            bytes.insert(bytes.end(), start, start + count);
        }
    };
    for (size_t i = 0; i < bake.runs.size();) {
        const auto run = bake.runs[i];
        if (run.material >= palette.size() || ++h.ranges > Asset::MaxRanges)
            return false;
        const auto& uri = palette[run.material];
        if (uri.size() > 4096 || uri.find('\0') != std::string::npos)
            return false;
        uint32_t count = 0;
        do {
            const auto r = bake.runs[i++];
            if (r.first > h.indices || !r.count || r.count > h.indices - r.first)
                return false;
            count += r.count;
        } while (i < bake.runs.size() && bake.runs[i].material == run.material &&
                 bake.runs[i].upper == run.upper);
        const uint32_t record[] = {count, uint32_t(run.upper), uint32_t(uri.size())};
        append(record, sizeof(record));
        append(uri.data(), uri.size());
    }
    append(bake.vertices.data(), sizeof(Point) * h.vertices);
    for (const auto& run : bake.runs)
        append(bake.indices.data() + run.first, sizeof(uint32_t) * run.count);
    if (bytes.size() > Asset::MaxBytes)
        return false;
    std::memcpy(bytes.data(), &h, sizeof(h));
    h.checksum = wire::Checksum(bytes);
    std::memcpy(bytes.data(), &h, sizeof(h));
    output = std::move(bytes);
    return true;
}
} // namespace tour::ray_hulls

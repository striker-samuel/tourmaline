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
        patches.clear();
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
        if (!Mesh(lod, eyeX, eyeZ)) {
            overflow = true;
            return false;
        }
        stats.triangles = uint32_t(indices.size() / 3);
        return true;
    }

  private:
    // Build the whole field before welding. Adjacent tiles may have
    // different cell sizes, materials and placement ordering.
    struct Patch {
        Cell c;
        int x, z, step;
        bool upper;
        uint32_t first{}, count{};
    };
    std::vector<Patch> patches;

    // One directed boundary segment per side, split at finer LOD vertices.
    // Only opposite edges glue corners together. Diagonally touching stands
    // keep separate vertex fans, even at exactly the same world coordinate.
    struct Corner {
        int x, z;
        uint32_t next, parent;
        bool exposed = true;
    };
    struct Fit {
        double top{}, bottom{}, dx{}, dz{};
        uint32_t samples{}, index = UINT32_MAX;
        int step = 8;
        bool rim{};
    };
    bool Mesh(int lod, int ax, int az) {
        struct Edge {
            int x, z, kind;
            uint32_t from;
        };
        std::vector<Corner> corners;
        std::vector<Edge> edges;
        for (auto& p : patches) {
            const int d = p.step;
            const int xs[] = {p.x, p.x, p.x + d, p.x + d};
            const int zs[] = {p.z, p.z + d, p.z + d, p.z};
            p.first = uint32_t(corners.size());
            for (int k = 0; k < 4; ++k) {
                const int dx = (xs[(k + 1) % 4] - xs[k]) / d;
                const int dz = (zs[(k + 1) % 4] - zs[k]) / d;
                // Sample just across the edge. Floor is essential west of zero.
                const int tx = int(std::floor((xs[k] + .5 * dx - .5 * dz) / Width));
                const int tz = int(std::floor((zs[k] + .5 * dz + .5 * dx) / Width));
                const int stride = std::min(d, CellSize(lod, tx, tz, ax, az));
                for (int j = 0; j < d; j += stride) {
                    const int x = xs[k] + dx * j, z = zs[k] + dz * j;
                    const auto id = uint32_t(corners.size());
                    corners.push_back({x, z, id + 1, id});
                    // Material boundaries share positions. A rock and a crown
                    // in the same statistical band must remain separate.
                    const int kind = stride * 8 + 4 * p.upper + 2 * p.c.crown + (dx != 0);
                    edges.push_back(
                        {x + std::min(dx, 0) * stride, z + std::min(dz, 0) * stride, kind, id});
                }
            }
            corners.back().next = p.first;
            p.count = uint32_t(corners.size()) - p.first;
        }
        const auto key = [](const Edge& e) { return std::tie(e.x, e.z, e.kind); };
        std::sort(edges.begin(), edges.end(), [&](const Edge& a, const Edge& b) {
            return key(a) < key(b);
        });
        const auto root = [&](uint32_t i) {
            while (corners[i].parent != i)
                i = corners[i].parent;
            return i;
        };
        for (size_t i = 1; i < edges.size(); ++i) {
            if (key(edges[i - 1]) != key(edges[i]))
                continue;
            const auto a = edges[i - 1].from, b = edges[i].from;
            corners[a].exposed = corners[b].exposed = false;
            corners[root(a)].parent = root(corners[b].next);
            corners[root(b)].parent = root(corners[a].next);
        }
        std::vector<Fit> fits(corners.size());
        for (const auto& p : patches) {
            for (uint32_t i = p.first; i < p.first + p.count; ++i) {
                const auto& v = corners[i];
                auto& f = fits[root(i)];
                f.top += p.c.hi;
                f.bottom += p.c.lo;
                f.dx += p.x + p.step * .5 - v.x;
                f.dz += p.z + p.step * .5 - v.z;
                f.step = std::min(f.step, p.step);
                ++f.samples;
                if (v.exposed)
                    f.rim = fits[root(v.next)].rim = true;
            }
        }
        // Each shared vertex has one roof and one underside position. Pull
        // the crown rim down and inward to round the exposed silhouette.
        // Leave the interior free of vertical walls, even across materials.
        for (const auto& p : patches) {
            if (runs.empty() || runs.back().material != p.c.material ||
                runs.back().upper != p.upper)
                runs.push_back({p.c.material, uint32_t(indices.size()), 0, p.upper});
            const auto vertex = [&](uint32_t i) {
                auto& f = fits[root(i)];
                if (f.index == UINT32_MAX) {
                    f.index = uint32_t(vertices.size());
                    const float x = float(corners[i].x), z = float(corners[i].z);
                    const float lo = float(f.bottom / f.samples), hi = float(f.top / f.samples);
                    const float rim = f.rim && p.c.crown ? 1.f : 0.f;
                    const float limit = .5f * f.step;
                    const float dx = rim * std::clamp(float(f.dx / f.samples), -limit, limit);
                    const float dz = rim * std::clamp(float(f.dz / f.samples), -limit, limit);
                    vertices.push_back({x + .36f * dx, hi - rim * .22f * (hi - lo), z + .36f * dz});
                    vertices.push_back({x + .70f * dx, lo, z + .70f * dz});
                }
                return f.index;
            };
            const auto cap = [&](uint32_t a, uint32_t b, uint32_t c) {
                indices.insert(indices.end(), {a, b, c, c + 1, b + 1, a + 1});
            };
            const uint32_t first = p.first;
            // Preserve a local peak on an isolated crown. Without a centre
            // sample all four rim vertices would lower the entire tree.
            const bool island = p.c.crown && std::all_of(corners.begin() + first,
                                                         corners.begin() + first + p.count,
                                                         [](const Corner& c) { return c.exposed; });
            if (p.count == 4 && !island) {
                const auto a = vertex(first), b = vertex(first + 1);
                const auto c = vertex(first + 2), d = vertex(first + 3);
                if (std::abs(vertices[a].y - vertices[c].y) <=
                    std::abs(vertices[b].y - vertices[d].y)) {
                    cap(a, b, c);
                    cap(a, c, d);
                } else {
                    cap(a, b, d);
                    cap(b, c, d);
                }
            } else {
                // Transition fan meets each fine edge without T-junctions.
                const auto center = uint32_t(vertices.size());
                const float x = p.x + .5f * p.step, z = p.z + .5f * p.step;
                vertices.push_back({x, p.c.hi, z});
                vertices.push_back({x, p.c.lo, z});
                for (uint32_t i = first; i < first + p.count; ++i) {
                    const auto a = vertex(i);
                    cap(center, a, vertex(corners[i].next));
                }
            }
            for (uint32_t i = first; i < first + p.count; ++i) {
                if (!corners[i].exposed)
                    continue;
                const auto a = vertex(i), b = vertex(corners[i].next);
                indices.insert(indices.end(), {b, a, a + 1, b, a + 1, b + 1});
            }
            runs.back().count = uint32_t(indices.size()) - runs.back().first;
            if (vertices.size() > MaxVertices || indices.size() > Asset::MaxIndices)
                return false;
        }
        return true;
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
                // Several sub-cell samples cover one patch. The
                // sorted last sample owns its top, retain the lowest base.
                const auto prev = grid[upper][z * n + x];
                if (s.measured && prev.valid() && prev.material == s.material &&
                    prev.crown == s.crown)
                    bottom = std::min(bottom, prev.lo);
                float top = s.top;
                if (s.crown && !s.measured) {
                    // A broad unmeasured tree has a rounded shoulder.
                    // Measured columns already carry their own profile.
                    const float u = (ox + (x + .5f) * step - s.x) / s.rx;
                    const float v = (oz + (z + .5f) * step - s.z) / s.rz;
                    top -= .2f * h * std::min(1.f, u * u + v * v);
                    if (prev.valid() && prev.hi > std::ceil(top / q) * q)
                        return;
                }
                grid[upper][z * n + x] = {
                    std::floor(bottom / q) * q, std::ceil(top / q) * q, s.material, s.crown};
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
        for (int layer = 0; layer < 2; ++layer) {
            for (int i = 0; i < n * n; ++i) {
                const auto& c = grid[layer][i];
                if (!c.valid())
                    continue;
                // Each cell contributes at least one pair of vertices
                // amortized over a regular grid. Bound temporary storage.
                if (patches.size() >= MaxVertices / 2) {
                    overflow = true;
                    return;
                }
                ++(layer ? stats.upper : stats.lower);
                patches.push_back({c, ox + i % n * step, oz + i / n * step, step, layer != 0});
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
        bake.vertices.size() > Asset::MaxVertices || bake.indices.size() > Asset::MaxIndices ||
        bake.indices.size() % 3 || bake.indices.empty() != bake.vertices.empty() ||
        bake.stats.triangles != bake.indices.size() / 3)
        return false;
    for (const auto index : bake.indices)
        if (index >= bake.vertices.size())
            return false;
    uint32_t total = 0;
    for (const auto& run : bake.runs) {
        if (!run.count || run.count % 3 || run.count > bake.indices.size() - total)
            return false;
        total += run.count;
    }
    if (total != bake.indices.size())
        return false;
    std::sort(bake.runs.begin(), bake.runs.end(), [](Run a, Run b) {
        return std::tie(a.upper, a.material, a.first) < std::tie(b.upper, b.material, b.first);
    });
    wire::Header h{wire::Magic,
                   2,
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

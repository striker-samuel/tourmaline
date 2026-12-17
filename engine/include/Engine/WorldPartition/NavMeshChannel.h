// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Asset/navmesh.h>
#include <Engine/WorldPartition/ChannelResolution.h>
#include <Engine/WorldPartition/WorldChannels.h>

namespace tour::worldchannels {

// One synchronous, replaceable, 64 m local patch. The caller supplies CPU
// ground columns during Build only. Missing support never defaults to Y=0.
class NavMeshChannel final : public IWorldChannel {
  public:
    static constexpr ChannelId Id = 0x4e41564d45534801ull;
    static constexpr unsigned Cells = 64;
    static constexpr double Radius = 0.5;
    static constexpr double Height = 2.0;
    static constexpr double ProbeDepth = 0.3;

    struct Column {
        double floor;
        double ceiling = std::numeric_limits<double>::infinity();
    };
    using Sampler = std::function<std::optional<Column>(double x, double z)>;

    explicit NavMeshChannel(WorldId world, ResolutionProfile resolution = {})
        : desc_{Id,
                world,
                "navigation.walkable",
                Domain::Surface2D,
                ValueKind::Opaque,
                worldpartition::StreamLayer::Navigation,
                double(Cells),
                resolution.Cells(Surface::Navigation, Cells) + 1,
                false} {}

    const ChannelDesc& Descriptor() const noexcept override {
        return desc_;
    }
    const NavMeshAsset& Mesh() const noexcept {
        return mesh_;
    }

    // The highest contact supports the upright body. The separate lower
    // cylinder must reach the remaining support samples. The overhead test
    // uses the same foot height across the entire circular footprint.
    static std::optional<double> Probe(const Sampler& sample, double x, double z) {
        if (!sample || !std::isfinite(x) || !std::isfinite(z))
            return std::nullopt;
        constexpr double d = Radius * 0.7071067811865476;
        constexpr double offsets[][2] = {{0, 0},
                                         {Radius, 0},
                                         {-Radius, 0},
                                         {0, Radius},
                                         {0, -Radius},
                                         {d, d},
                                         {-d, d},
                                         {d, -d},
                                         {-d, -d}};
        double low = std::numeric_limits<double>::infinity();
        double high = -low, ceiling = low;
        for (const auto& offset : offsets) {
            const auto c = sample(x + offset[0], z + offset[1]);
            if (!c || !std::isfinite(c->floor) || !(c->ceiling >= c->floor))
                return std::nullopt;
            low = std::min(low, c->floor);
            high = std::max(high, c->floor);
            ceiling = std::min(ceiling, c->ceiling);
        }
        if (high - low > ProbeDepth + 1e-6 || ceiling - high < Height)
            return std::nullopt;
        return high;
    }

    bool Build(double centerX, double centerZ, const Sampler& sample) {
        mesh_ = {};
        if (!Valid(desc_) || !sample || !std::isfinite(centerX) || !std::isfinite(centerZ))
            return false;
        const double x0 = std::floor(centerX) - Cells / 2;
        const double z0 = std::floor(centerZ) - Cells / 2;
        if (x0 + Radius == x0 || z0 + Radius == z0)
            return false;
        const uint32_t side = desc_.samplesPerAxis;
        const unsigned cells = side - 1;
        const double step = double(Cells) / cells;
        std::vector<uint32_t> grid(side * side, UINT32_MAX);
        NavMeshAsset next;
        next.vertices.reserve(grid.size());
        next.triangles.reserve(cells * cells * 2);
        for (unsigned z = 0; z < side; ++z) {
            for (unsigned x = 0; x < side; ++x) {
                if (auto h = Probe(sample, x0 + x * step, z0 + z * step)) {
                    grid[z * side + x] = uint32_t(next.vertices.size());
                    next.vertices.push_back({x0 + x * step, *h, z0 + z * step});
                }
            }
        }
        // Faces split along the (0,1)-(1,0) diagonal. Connect only
        // shared edges, never diagonally touching walkable islands.
        auto link = [&](uint32_t a, uint32_t b) {
            next.triangles[a].neighbors.push_back(b);
            next.triangles[b].neighbors.push_back(a);
        };
        std::array<uint32_t, Cells> previous;
        previous.fill(UINT32_MAX);
        for (unsigned z = 0; z < cells; ++z) {
            uint32_t left = UINT32_MAX;
            for (unsigned x = 0; x < cells; ++x) {
                const unsigned k = z * side + x;
                const auto a = grid[k], b = grid[k + 1], c = grid[k + side], d = grid[k + side + 1];
                const auto above = previous[x];
                previous[x] = UINT32_MAX;
                if (a == UINT32_MAX || b == UINT32_MAX || c == UINT32_MAX || d == UINT32_MAX ||
                    !Probe(sample, x0 + (x + .5) * step, z0 + (z + .5) * step)) {
                    left = UINT32_MAX;
                    continue;
                }
                const auto face = uint32_t(next.triangles.size());
                next.triangles.push_back({{a, c, b}, 1.0, {}});
                next.triangles.push_back({{b, c, d}, 1.0, {}});
                link(face, face + 1);
                if (left != UINT32_MAX)
                    link(face, left);
                if (above != UINT32_MAX)
                    link(face, above);
                previous[x] = left = face + 1;
            }
        }
        if (next.triangles.empty())
            return false;
        mesh_ = std::move(next);
        return true;
    }

    // Return a connected triangle corridor with both endpoints on the mesh.
    bool FindPath(NavPoint start, NavPoint goal, std::vector<NavPoint>& out) const {
        out.clear();
        auto project = [&](NavPoint& p) {
            const auto index = LocateNavTriangle(mesh_, p);
            if (!index)
                return false;
            const auto& v = mesh_.triangles[*index].vertices;
            p.y = *nav_detail::HeightAt(
                mesh_.vertices[v[0]], mesh_.vertices[v[1]], mesh_.vertices[v[2]], p);
            return true;
        };
        return project(start) && project(goal) && FindNavPath(mesh_, start, goal, out);
    }

  private:
    ChannelDesc desc_;
    NavMeshAsset mesh_;
};

} // namespace tour::worldchannels

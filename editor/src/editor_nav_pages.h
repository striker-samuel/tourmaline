// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/navmesh_pages.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <string>

namespace editor::nav {
using tour::NavPageIndex;
using tour::NavPoint;
using tour::NavTile;
namespace fs = std::filesystem;
struct Agent {
    std::string name = "Walker";
    float height = 2, radius = .5f, step = .3f, slope = 40;
    bool valid() const {
        return !name.empty() && height >= .1f && height <= 12 && radius >= .05f && radius <= 5 &&
               step >= 0 && step < height && slope >= 0 && slope < 89;
    }
};
struct Source {
    std::string uuid, name;
    bool block = false;
};
struct Collection {
    std::string name = "Main";
    bool terrain = true;
    std::vector<Source> nodes;
    std::vector<tour::NavConnection> links;
    float x{}, z{};
    int radius = 0, cell = 1; // 0,1,2,3 -> .5,1,2,4 metres
};
struct Recipe {
    std::vector<Agent> agents{Agent{}};
    std::vector<Collection> sets{Collection{}};
    int agent{}, group{};
    auto& profile() {
        return agents[agent];
    }
    auto& collection() {
        return sets[group];
    }
};
inline bool validPoint(NavPoint p) {
    return std::abs(p.x) <= 1e6 && std::abs(p.z) <= 1e6 && std::abs(p.y) <= 1e6;
}
inline bool valid(const Collection& c) {
    if (c.name.empty() || !validPoint({c.x, 0, c.z}) || c.radius < 0 || c.radius > 4 ||
        c.cell < 0 || c.cell > 3 || c.links.size() > 1024 || c.nodes.size() > 65536)
        return false;
    for (auto& l : c.links)
        if (!validPoint(l.a) || !validPoint(l.b) || !(l.width >= .1 && l.width <= 500) ||
            tour::nav_detail::DistXZ(l.a, l.b) < .01)
            return false;
    return true;
}
inline std::string save(const Recipe& r) {
    std::ostringstream s;
    s << std::setprecision(17) << "navigation 1 " << r.agent << ' ' << r.group << ' '
      << r.agents.size() << ' ' << r.sets.size() << '\n';
    for (auto& a : r.agents)
        s << std::quoted(a.name) << ' ' << a.height << ' ' << a.radius << ' ' << a.step << ' '
          << a.slope << '\n';
    for (auto& c : r.sets) {
        s << std::quoted(c.name) << ' ' << c.terrain << ' ' << c.x << ' ' << c.z << ' ' << c.radius
          << ' ' << c.cell << ' ' << c.nodes.size() << ' ' << c.links.size() << '\n';
        for (auto& n : c.nodes)
            s << std::quoted(n.uuid) << ' ' << std::quoted(n.name) << ' ' << n.block << '\n';
        for (auto& l : c.links)
            s << l.a.x << ' ' << l.a.y << ' ' << l.a.z << ' ' << l.b.x << ' ' << l.b.y << ' '
              << l.b.z << ' ' << l.both << ' ' << l.bridge << ' ' << l.width << '\n';
    }
    return s.str();
}
inline bool load(std::istream& s, Recipe& out) {
    Recipe r;
    unsigned a, g;
    std::string magic;
    int version;
    if (!(s >> magic >> version >> r.agent >> r.group >> a >> g) || magic != "navigation" ||
        version != 1 || a > 64 || g > 256 || unsigned(r.agent) >= a || unsigned(r.group) >= g)
        return false;
    r.agents.resize(a);
    r.sets.resize(g);
    for (auto& p : r.agents)
        if (!(s >> std::quoted(p.name) >> p.height >> p.radius >> p.step >> p.slope) || !p.valid())
            return false;
    for (auto& c : r.sets) {
        unsigned n, k;
        if (!(s >> std::quoted(c.name) >> c.terrain >> c.x >> c.z >> c.radius >> c.cell >> n >>
              k) ||
            n > 65536 || k > 1024)
            return false;
        c.nodes.resize(n);
        c.links.resize(k);
        for (auto& src : c.nodes)
            if (!(s >> std::quoted(src.uuid) >> std::quoted(src.name) >> src.block))
                return false;
        for (auto& l : c.links)
            if (!(s >> l.a.x >> l.a.y >> l.a.z >> l.b.x >> l.b.y >> l.b.z >> l.both >> l.bridge >>
                  l.width))
                return false;
        if (!valid(c))
            return false;
    }
    s >> std::ws;
    if (!s.eof())
        return false;
    out = std::move(r);
    return true;
}
struct Face {
    NavPoint a, b, c;
    bool block;
};
struct Bake {
    NavPageIndex index;
    std::map<NavTile, std::string> files;
    size_t triangles = 0;
    std::string manifest() const {
        std::ostringstream out;
        out << std::setprecision(17) << "navpages 1\n";
        for (auto t : index.tiles)
            out << "page " << t.x << ' ' << t.z << '\n';
        for (auto c : index.connections)
            out << (c.bridge ? "bridge " : "portal ") << c.a.x << ' ' << c.a.y << ' ' << c.a.z
                << ' ' << c.b.x << ' ' << c.b.y << ' ' << c.b.z << ' ' << c.both << ' ' << c.width
                << '\n';
        return out.str();
    }
};
inline double distance2(NavPoint a, NavPoint b, NavPoint p) {
    double x = b.x - a.x, z = b.z - a.z;
    double t =
        std::clamp(((p.x - a.x) * x + (p.z - a.z) * z) / std::max(1e-14, x * x + z * z), 0., 1.);
    x = p.x - a.x - t * x;
    z = p.z - a.z - t * z;
    return x * x + z * z;
}
inline bool level(const Face& f, double slope) {
    double x = f.b.x - f.a.x, y = f.b.y - f.a.y, z = f.b.z - f.a.z;
    double u = f.c.x - f.a.x, v = f.c.y - f.a.y, w = f.c.z - f.a.z;
    return std::abs(z * u - x * w) > 1e-10 &&
           std::hypot(y * w - z * v, x * v - y * u) <= slope * std::abs(z * u - x * w);
}
// One walk surface per column. Rasterize the selected walkable triangles,
// then dilate blockers by agent radius, including walls with zero XZ area.
template <class Terrain>
bool cook(Agent a,
          const Collection& c,
          const std::vector<Face>& faces,
          Terrain terrain,
          Bake& result) {
    if (!a.valid() || !valid(c))
        return false;
    const auto center = NavPageIndex::Address(c.x, c.z);
    const int cells = 128 >> c.cell, side = cells + 1;
    const double pitch = 64. / cells;
    const double slope = std::tan(a.slope * 3.141592653589793 / 180.);
    const double empty = -std::numeric_limits<double>::infinity();
    Bake out;
    for (auto l : c.links)
        if (l.width >= 2 * a.radius)
            out.index.connections.push_back(l);
    for (int tz = center.z - c.radius; tz <= center.z + c.radius; ++tz)
        for (int tx = center.x - c.radius; tx <= center.x + c.radius; ++tx) {
            const double x0 = tx * 64., z0 = tz * 64.;
            std::vector<double> h(side * side, empty);
            std::vector<bool> blocked(side * side);
            const auto vertex = [&](int i) {
                return NavPoint{x0 + (i % side) * pitch, h[i], z0 + (i / side) * pitch};
            };
            if (c.terrain)
                for (int i = 0; i < side * side; ++i) {
                    auto p = vertex(i);
                    if (auto y = terrain(p.x, p.z); y && std::isfinite(*y))
                        h[i] = *y;
                }
            for (int pass = 0; pass < 2; ++pass)
                for (auto& f : faces) {
                    if (!validPoint(f.a) || !validPoint(f.b) || !validPoint(f.c))
                        return false;
                    const double r = pass ? a.radius + pitch * .5 : 0.;
                    const int xmin = std::max(
                        0, int(std::ceil((std::min({f.a.x, f.b.x, f.c.x}) - x0 - r) / pitch)));
                    const int xmax = std::min(
                        cells, int(std::floor((std::max({f.a.x, f.b.x, f.c.x}) - x0 + r) / pitch)));
                    const int zmin = std::max(
                        0, int(std::ceil((std::min({f.a.z, f.b.z, f.c.z}) - z0 - r) / pitch)));
                    const int zmax = std::min(
                        cells, int(std::floor((std::max({f.a.z, f.b.z, f.c.z}) - z0 + r) / pitch)));
                    if (xmin > xmax || zmin > zmax)
                        continue;
                    const bool floor = !f.block && level(f, slope);
                    if (floor == bool(pass))
                        continue;
                    for (int z = zmin; z <= zmax; ++z)
                        for (int x = xmin; x <= xmax; ++x) {
                            const int i = z * side + x;
                            NavPoint p = vertex(i);
                            auto at = tour::nav_detail::HeightAt(f.a, f.b, f.c, p);
                            if (!pass) {
                                if (at)
                                    h[i] = std::max(h[i], *at);
                            } else if (h[i] != empty &&
                                       std::max({f.a.y, f.b.y, f.c.y}) > p.y + a.step &&
                                       std::min({f.a.y, f.b.y, f.c.y}) < p.y + a.height &&
                                       (at || std::min({distance2(f.a, f.b, p),
                                                        distance2(f.b, f.c, p),
                                                        distance2(f.c, f.a, p)}) <= r * r))
                                blocked[i] = true;
                        }
                }
            // A bridge is a physical deck. A portal only adds a graph edge.
            for (auto& l : out.index.connections)
                if (l.bridge && l.both) {
                    const double dx = l.b.x - l.a.x, dz = l.b.z - l.a.z, len = std::hypot(dx, dz);
                    for (int i = 0; i < side * side; ++i) {
                        auto p = vertex(i);
                        double t = ((p.x - l.a.x) * dx + (p.z - l.a.z) * dz) / (len * len);
                        if (t < 0 || t > 1 ||
                            std::sqrt(distance2(l.a, l.b, p)) > l.width * .5 - a.radius)
                            continue;
                        h[i] = std::max(h[i], l.a.y + t * (l.b.y - l.a.y));
                    }
                }
            std::ostringstream vertices, tris;
            vertices << std::setprecision(17) << "navmesh 1\n";
            std::vector<int> id(side * side, -1);
            int next = 0;
            const auto emit = [&](int u, int v, int w) {
                if (blocked[u] || blocked[v] || blocked[w] || h[u] == empty || h[v] == empty ||
                    h[w] == empty)
                    return;
                if (!level({vertex(u), vertex(v), vertex(w), false}, slope) &&
                    std::max({h[u], h[v], h[w]}) - std::min({h[u], h[v], h[w]}) > a.step)
                    return;
                for (auto i : {u, v, w})
                    if (id[i] < 0) {
                        auto p = vertex(i);
                        id[i] = next++;
                        vertices << "vertex " << p.x << ' ' << p.y << ' ' << p.z << '\n';
                    }
                tris << "triangle " << id[u] << ' ' << id[v] << ' ' << id[w] << '\n';
                ++out.triangles;
            };
            for (int z = 0; z < cells; ++z)
                for (int x = 0; x < cells; ++x) {
                    int k = z * side + x;
                    emit(k, k + side, k + 1);
                    emit(k + 1, k + side, k + side + 1);
                }
            if (next) {
                out.index.tiles.insert({tx, tz});
                out.files[{tx, tz}] = vertices.str() + tris.str();
            }
        }
    if (!out.triangles)
        return false;
    result = std::move(out);
    return true;
}
} // namespace editor::nav

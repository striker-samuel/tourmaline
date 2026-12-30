// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/navmesh.h>
#include <compare>
#include <map>
#include <set>
#include <tuple>

namespace tour {
// Page addresses are in metres in XZ. The caller supplies payloads by key,
// e.g. from a pak, project source or the world-partition navigation layer.
// Only resident pages contribute triangles. Missing pages never supply ground.
struct NavTile {
    int x{}, z{};
    auto operator<=>(const NavTile&) const = default;
};
struct NavConnection {
    NavPoint a, b;
    bool both = true, bridge = false;
    double width = 2;
};
struct NavPageIndex {
    static constexpr int Side = 64;
    std::set<NavTile> tiles;
    std::vector<NavConnection> connections;
    static std::string Name(NavTile t) {
        return "page_" + std::to_string(t.x) + "_" + std::to_string(t.z) + ".navmesh";
    }
    static NavTile Address(double x, double z) {
        return {int(std::floor(x / Side)), int(std::floor(z / Side))};
    }
    bool parse(std::string_view text) {
        std::istringstream input{std::string(text)};
        NavPageIndex next;
        std::string op;
        if (!(input >> op) || op != "navpages" || !(input >> op) || op != "1")
            return false;
        while (input >> op) {
            if (op == "page") {
                NavTile t;
                if (!(input >> t.x >> t.z) || next.tiles.size() >= 65536 ||
                    !next.tiles.insert(t).second)
                    return false;
            } else if (op == "portal" || op == "bridge") {
                NavConnection c;
                c.bridge = op == "bridge";
                if (!(input >> c.a.x >> c.a.y >> c.a.z >> c.b.x >> c.b.y >> c.b.z >> c.both >>
                      c.width) ||
                    !(c.width > 0) || next.connections.size() >= 4096 ||
                    !std::isfinite(c.a.x + c.a.y + c.a.z + c.b.x + c.b.y + c.b.z + c.width))
                    return false;
                next.connections.push_back(c);
            } else
                return false;
        }
        if (next.tiles.empty())
            return false;
        *this = std::move(next);
        return true;
    }
};

class NavPageWindow {
    std::map<NavTile, NavMeshAsset> resident_;
    NavMeshAsset mesh_;
    size_t links_{};
    // A portal is traversable only with both endpoint surfaces resident.
    // Append two dedicated waypoint faces so a path visits the authored
    // endpoints instead of taking a shortcut through triangle centroids.
    static uint32_t waypoint(NavMeshAsset& m, NavPoint p) {
        auto i = uint32_t(m.vertices.size());
        m.vertices.push_back(p);
        m.triangles.push_back({{i, i, i}, 1, {}});
        return uint32_t(m.triangles.size() - 1);
    }
    void stitch(const NavPageIndex& index) {
        mesh_ = {};
        links_ = 0;
        using Key = std::tuple<double, double, double>;
        std::map<Key, uint32_t> corners;
        std::map<std::pair<uint32_t, uint32_t>, uint32_t> seams;
        for (const auto& [tile, page] : resident_) {
            std::vector<uint32_t> remap;
            const auto first = uint32_t(mesh_.triangles.size());
            const double x = double(tile.x) * NavPageIndex::Side;
            const double z = double(tile.z) * NavPageIndex::Side;
            for (auto v : page.vertices) {
                uint32_t id = uint32_t(mesh_.vertices.size());
                if (v.x == x || v.z == z || v.x == x + NavPageIndex::Side ||
                    v.z == z + NavPageIndex::Side)
                    id = corners.try_emplace({v.x, v.y, v.z}, id).first->second;
                if (id == mesh_.vertices.size())
                    mesh_.vertices.push_back(v);
                remap.push_back(id);
            }
            for (auto& tri : page.triangles) {
                const auto t = uint32_t(mesh_.triangles.size());
                auto& copy = mesh_.triangles.emplace_back(tri);
                for (auto& n : copy.neighbors)
                    n += first;
                for (auto& v : copy.vertices)
                    v = remap[v];
                for (int i = 0; i < 3; ++i) {
                    const auto a = copy.vertices[i], b = copy.vertices[(i + 1) % 3];
                    const auto& u = mesh_.vertices[a];
                    const auto& v = mesh_.vertices[b];
                    if (!((u.x == v.x && (u.x == x || u.x == x + NavPageIndex::Side)) ||
                          (u.z == v.z && (u.z == z || u.z == z + NavPageIndex::Side))))
                        continue;
                    auto [it, fresh] = seams.try_emplace(std::minmax(a, b), t);
                    if (!fresh) {
                        copy.neighbors.push_back(it->second);
                        mesh_.triangles[it->second].neighbors.push_back(t);
                    }
                }
            }
        }
        for (auto c : index.connections) {
            auto a = LocateNavTriangle(mesh_, c.a), b = LocateNavTriangle(mesh_, c.b);
            if (!a || !b || *a == *b)
                continue;
            const auto aligned = [&](uint32_t t, NavPoint p) {
                auto v = mesh_.triangles[t].vertices;
                auto y = nav_detail::HeightAt(
                    mesh_.vertices[v[0]], mesh_.vertices[v[1]], mesh_.vertices[v[2]], p);
                return y && std::abs(*y - p.y) <= .55;
            };
            if (!aligned(*a, c.a) || !aligned(*b, c.b))
                continue;
            const auto u = waypoint(mesh_, c.a), v = waypoint(mesh_, c.b);
            auto join = [&](uint32_t x0, uint32_t x1) {
                mesh_.triangles[x0].neighbors.push_back(x1);
                if (c.both)
                    mesh_.triangles[x1].neighbors.push_back(x0);
            };
            join(*a, u);
            join(u, v);
            join(v, *b);
            ++links_;
        }
    }

  public:
    const NavMeshAsset& mesh() const {
        return mesh_;
    }
    size_t resident() const {
        return resident_.size();
    }
    size_t connected() const {
        return links_;
    }
    // One window belongs to one generation of a single agent/collection.
    // Stage entering pages first. A failed read leaves the previous route intact.
    template <class Read>
    bool move(const NavPageIndex& index, NavTile center, int radius, Read read, std::string& err) {
        if (radius < 0 || radius > 8) {
            err = "Invalid navigation radius";
            return false;
        }
        std::map<NavTile, NavMeshAsset> incoming;
        auto wanted = [&](NavTile p) {
            return std::abs(int64_t(p.x) - center.x) <= radius &&
                   std::abs(int64_t(p.z) - center.z) <= radius && index.tiles.contains(p);
        };
        for (auto tile : index.tiles) {
            if (!wanted(tile) || resident_.contains(tile))
                continue;
            std::string text;
            if (!read(tile, text) || !ParseNavMeshText(text, incoming[tile], err)) {
                if (err.empty())
                    err = "Missing " + NavPageIndex::Name(tile);
                return false;
            }
        }
        const auto removed =
            std::erase_if(resident_, [&](const auto& pair) { return !wanted(pair.first); });
        if (removed || !incoming.empty()) {
            resident_.merge(incoming);
            stitch(index);
        }
        return true;
    }
};
} // namespace tour

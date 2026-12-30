// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "../editor/src/editor_ray_crowns.h"
#include "../tools/pak_cooker/ray_hull_paths.h"
#include <Engine/Renderer/ray_hulls.h>
#ifdef NDEBUG
#undef NDEBUG // Keep the bake and validation calls active in Release.
#endif
#include <Engine/Renderer/ray_terrain.h>
#include <cassert>
#include <cstdio>
#include <limits>
#include <map>
using namespace tour::ray_hulls;

static void Validate(const Bake& b) {
    assert(!b.overflow);
    assert(b.indices.size() == b.stats.triangles * 3);
    size_t cursor = 0;
    for (const auto& r : b.runs) {
        assert(cursor == r.first && r.count && r.count % 3 == 0);
        cursor += r.count;
    }
    assert(cursor == b.indices.size());
    for (auto i : b.indices)
        assert(i < b.vertices.size());
    // A closed stand has two opposite uses of every edge, including
    // mixed-resolution seams. Reject duplicate faces and collapsed triangles.
    std::map<std::pair<uint32_t, uint32_t>, unsigned> edges;
    double volume = 0;
    for (size_t i = 0; i < b.indices.size(); i += 3) {
        for (size_t j = 0; j < 3; ++j)
            ++edges[{b.indices[i + j], b.indices[i + (j + 1) % 3]}];
        const auto p = b.vertices[b.indices[i]];
        const auto q = b.vertices[b.indices[i + 1]];
        const auto r = b.vertices[b.indices[i + 2]];
        const float nx = (q.y - p.y) * (r.z - p.z) - (q.z - p.z) * (r.y - p.y);
        const float ny = (q.z - p.z) * (r.x - p.x) - (q.x - p.x) * (r.z - p.z);
        const float nz = (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
        assert(nx * nx + ny * ny + nz * nz > 0);
        volume += nx * double(p.x) + ny * double(p.y) + nz * double(p.z);
    }
    for (const auto& [edge, count] : edges)
        assert(count == 1 && edges.at({edge.second, edge.first}) == 1);
    assert(b.indices.empty() || volume > 0);
}

static void ConnectedCrowns() {
    Bake b;
    b.Add({1, 1, 0, 10, .8f, .8f, 1, true});
    b.Add({3, 1, 0, 12, .8f, .8f, 2, true});
    assert(b.Build(1, 0));
    Validate(b);
    // Two neighbouring materials share both endpoints of the seam on
    // both surfaces. No interface walls or coincident independent boxes.
    assert(b.vertices.size() == 12 && b.stats.triangles == 20 && b.runs.size() == 2);
    assert(b.vertices[b.indices[0]].y != b.vertices[b.indices[2]].y);
    for (int x : {-256, -96, 96, 256}) {
        b.Reset();
        b.Add({float(x), 16, 0, 15, 11, 12, 0, true});
        assert(b.Build(0, 0));
        Validate(b);
        bool crossed = false;
        for (size_t i = 0; i < b.indices.size(); i += 3) {
            const auto v = [&](int k) { return b.vertices[b.indices[i + k]]; };
            if (v(0).x == x && v(1).x == x && v(2).x == x)
                assert(false && "wall on shared LOD boundary");
            crossed |= v(0).x == x && v(0).z == 16;
        }
        assert(crossed);
    }
    b.Reset();
    for (int z = 1; z < 7; z += 2)
        for (int x = 1; x < 7; x += 2)
            if (x != 3 || z != 3)
                b.Add({float(x), float(z), 0, 10, .8f, .8f, 0, true});
    assert(b.Build(1, 0) && b.stats.upper == 8);
    Validate(b);
    // The central 2 m clearing remains unobstructed on both surfaces.
    for (size_t i = 0; i < b.indices.size(); i += 3) {
        const auto a = b.vertices[b.indices[i]], c = b.vertices[b.indices[i + 1]];
        const auto d = b.vertices[b.indices[i + 2]];
        assert(std::max({a.x, c.x, d.x}) < 3 || std::min({a.x, c.x, d.x}) > 3 ||
               std::max({a.z, c.z, d.z}) < 3 || std::min({a.z, c.z, d.z}) > 3);
    }
}

static void Terrain() {
    Asset g;
    std::vector<unsigned> slots;
    auto height = [](float x, float z) { return x * .25f - z; };
    auto mask = [](float x, float z) { return x < 0 ? 2 : z < 0 ? -1 : 0; };
    assert(Ground(g, slots, -16, -16, 32, 2, height, mask));
    assert(g.vertices.size() == 9 && g.indices.size() == 18);
    assert(g.ranges.size() == 2 && slots[0] == 0 && slots[1] == 2);
    assert(g.ranges[0].count == 6 && g.ranges[1].count == 12);
    std::vector<uint8_t> bytes;
    assert(WriteGround(g, slots, 2, bytes));
    std::vector<uint8_t> shifted{42};
    shifted.insert(shifted.end(), bytes.begin(), bytes.end());
    GroundView view;
    assert(ReadGround(std::span(shifted).subspan(1), view));
    assert(view.header.counts[0] == 6 && view.header.counts[1] == 0 && view.header.counts[2] == 12);
    assert(view.positions.data() == shifted.data() + 1 + sizeof(GroundHeader));
    for (size_t size = 0; size < bytes.size(); ++size)
        assert(!ReadGround(std::span(bytes).first(size), view));
    const auto invalid = [&](size_t at, uint32_t value) {
        auto malformed = bytes;
        std::memcpy(malformed.data() + at, &value, sizeof(value));
        return !GroundPage::Own(std::move(malformed), 0);
    };
    assert(invalid(0, 0) && invalid(4, GroundHeader::Limit + 1) && invalid(8, 3) &&
           invalid(12, ~0u));
    assert(invalid(sizeof(GroundHeader), 0x7fc00000)); // NaN
    assert(invalid(bytes.size() - 4, 9));
    assert(invalid(sizeof(GroundHeader) + 9 * sizeof(Point), 2)); // wraps the row
    auto held = GroundPage::Own(bytes, 123);
    assert(held && held->contentCrc() == 123);
    assert(held && held->mesh().indices.size() == 18 * sizeof(uint32_t));
    assert(!GroundPage::Open(bytes, {}, 0));
    Asset holes;
    std::vector<unsigned> empty;
    assert(Ground(holes, empty, 0, 0, 20, 1, height, [](float, float) { return -1; }));
    assert(WriteGround(holes, empty, 1, bytes));
    assert(ReadGround(bytes, view) && view.indices.empty());
    assert(!WriteGround(g, empty, 2, bytes));
    for (const auto v : g.vertices)
        assert(v.y == height(v.x, v.z));
    for (size_t i = 0; i < g.indices.size(); i += 3) {
        const auto a = g.vertices.at(g.indices[i]), b = g.vertices.at(g.indices[i + 1]);
        const auto c = g.vertices.at(g.indices[i + 2]);
        assert((b.z - a.z) * (c.x - a.x) - (b.x - a.x) * (c.z - a.z) > 0);
        assert(mask((a.x + b.x + c.x) / 3, (a.z + b.z + c.z) / 3) >= 0);
    }
    Asset full;
    slots.clear();
    assert(Ground(full, slots, -2048, -2048, 4096, 256, height, [](float, float) { return 0; }));
    assert(full.vertices.size() == 257 * 257 && full.indices.size() == 131072 * 3);
    assert(full.vertices.front().x == -2048 && full.vertices.back().z == 2048);
}

static void LegacyAsset() {
    // A genuine v1 closed prism remains readable without rebaking.
    wire::Header h{wire::Magic, 1, 0, Plan{}, Stats{1, 1, 0, 0, 1, 0, 12}, 8, 36, 1};
    const uint32_t range[] = {36, 1, 0};
    const Point vertices[] = {
        {0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}};
    const uint32_t faces[] = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1,
                              1, 5, 6, 1, 6, 2, 2, 6, 7, 2, 7, 3, 3, 7, 4, 3, 4, 0};
    std::vector<uint8_t> bytes(sizeof(h));
    const auto put = [&](const auto& data) {
        const auto* p = reinterpret_cast<const uint8_t*>(&data);
        bytes.insert(bytes.end(), p, p + sizeof(data));
    };
    put(range);
    put(vertices);
    put(faces);
    std::memcpy(bytes.data(), &h, sizeof(h));
    h.checksum = wire::Checksum(bytes);
    std::memcpy(bytes.data(), &h, sizeof(h));
    Asset a;
    assert(Decode(bytes, a) && a.vertices.size() == 8 && a.ranges[0].upper);
    h.version = 3;
    std::memcpy(bytes.data(), &h, sizeof(h));
    assert(!Decode(bytes, a));
}

static void OfflineAsset() {
    const Plan area{2, 0, -1, 0, 0};
    Bake bake;
    // A crown rooted in the next tile crosses the negative-coordinate edge.
    bake.Add({1, 16, 0, 14, 7, 7, 1, true}, &area);
    bake.Add({-10, 16, 0, 2, 7, 7, 0, false}, &area);
    bake.Add({-80, 16, 0, 2, 7, 7, 0, false}, &area);
    assert(bake.Build(area.lod, area.openings, area.x, area.z));
    assert(bake.stats.stamps == 2 && bake.stats.tiles == 1);
    const std::array<std::string, 2> names{"rock", "tree"};
    std::vector<uint8_t> bytes;
    assert(Encode(bake, area, names, bytes));
    wire::Header header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    assert(header.version == 2);
    Asset live;
    assert(Decode(bytes, live) && live.plan == area && live.ranges.size() == 2);
    assert(!live.ranges.front().upper && live.ranges.front().uri == "rock");
    assert(live.ranges.back().upper && live.ranges.back().uri == "tree");
    for (auto v : live.vertices)
        assert(v.x >= -32 && v.x <= 0);
    assert(!Decode(std::span(bytes).first(bytes.size() - 1), live));
    auto damaged = bytes;
    damaged.back() ^= 1;
    assert(!Decode(damaged, live));
    // Broken index with a valid checksum still fails before any upload.
    damaged = bytes;
    std::memset(damaged.data() + damaged.size() - 4, 255, 4);
    const auto checksum = wire::Checksum(damaged);
    std::memcpy(damaged.data() + 8, &checksum, sizeof(checksum));
    assert(!Decode(damaged, live));
    assert(live.plan == area && live.ranges.size() == 2);
    tool::HullMaterials report;
    auto all = [](const std::string&) { return true; };
    assert(!tool::BindHullMaterials(damaged, "art/", all, report));
    assert(!Encode(bake, area, {}, damaged));
    const std::array<std::string, 2> local{"art/rock", "art/tree"};
    auto target = [](const std::string& uri) { return uri == "rock" || uri == "tree"; };
    std::vector<uint8_t> source;
    assert(Encode(bake, area, local, source));
    const auto original = source;
    assert(tool::BindHullMaterials(source, "art/", all, report));
    assert(report.exact == 2 && !report.relative && source == original);
    assert(tool::BindHullMaterials(source, "other/", target, report));
    assert(report.missing == 2 && source == original);
    assert(tool::BindHullMaterials(source, "art/", target, report));
    assert(report.relative == 2 && !report.missing && source == bytes);
    assert(tool::BindHullMaterials(source, "art/", target, report));
    assert(report.exact == 2 && source == bytes);
    assert(!Plan{.radius = 33}.valid());
    // An intentional all-open canopy is a valid, empty replacement.
    bake.Reset();
    bake.Add({-16, 16, 0, 14, 7, 7, 1, true}, &area);
    auto open = area;
    open.openings = 100;
    assert(bake.Build(open.lod, 100, -1, 0) && Encode(bake, open, names, bytes));
    assert(Decode(bytes, live) && live.ranges.empty() && live.stats.holes);
}

static void MeasuredSources() {
    using namespace editor::crowns;
    const Column samples[] = {
        {-3, 0, 1, 4, .65f}, {0, 0, 2, 9, .8f}, {.4f, 0, 1, 7, .6f}, {3, 0, 2, 5, .7f}};
    auto bundle = [&](uint32_t meshes, float radius) {
        std::vector<uint8_t> bytes;
        auto put = [&](const auto& data) {
            auto* p = reinterpret_cast<const uint8_t*>(&data);
            bytes.insert(bytes.end(), p, p + sizeof(data));
        };
        const uint32_t header[] = {0x4e524354, 1, 0, meshes};
        put(header);
        for (uint32_t i = 0; i < meshes; ++i) {
            put(3u);
            put(4u);
            const char name[] = {'o', 'a', 'k'};
            put(name);
            for (auto v : samples) {
                v.radius = radius;
                put(v);
            }
        }
        auto sum = wire::Checksum(bytes);
        std::memcpy(bytes.data() + 8, &sum, sizeof(sum));
        return bytes;
    };
    Library lib;
    auto bytes = bundle(1, .8f);
    assert(editor::crowns::Decode(bytes, lib) && lib.at("oak").columns.size() == 4);
    for (size_t n = 0; n < bytes.size(); ++n)
        assert(!editor::crowns::Decode(std::span(bytes).first(n), lib));
    bytes.back() ^= 1;
    assert(!editor::crowns::Decode(bytes, lib));
    assert(!editor::crowns::Decode(bundle(2, .8f), lib));
    assert(!editor::crowns::Decode(bundle(1, std::numeric_limits<float>::quiet_NaN()), lib));
    assert(!editor::crowns::Decode(bundle(1, 0), lib));
    assert(Find(lib, "oak", "art/") == &lib.at("oak"));
    assert(Find(lib, "art/oak", "art/") == &lib.at("oak"));
    assert(!Find(lib, "art/oak", "content/") && !Find(lib, "art/other/oak", "art/"));
    assert(lib.size() == 1 && lib.at("oak").reach > 3.7f);

    // Independent raw column stamping and the bounded editor reduction must
    // cover the same cells across negative boundaries and the Auto LOD rings.
    Projector projector;
    for (int lod : {0, 1, 2, 3})
        for (int openings : {0, 15, 100})
            for (float angle : {0.f, .3f, 1.57f, -2.7f}) {
                Plan plan{lod, openings, -4, -1, 8};
                Bake raw, reduced;
                for (float x : {-384.f, -224.f, -160.f, -.5f, 128.f}) {
                    Point p{x, 9.2f, -32};
                    raw.AddColumns(lib.at("oak").columns, p, angle, 1.1f, 3, true, &plan);
                    assert(projector.add(reduced, plan, lib.at("oak"), p, angle, 1.1f, 3));
                }
                for (auto* b : {&raw, &reduced}) {
                    assert(b->Build(lod, openings, plan.x, plan.z));
                    Validate(*b);
                }
                assert(reduced.stats.stamps == 5 && reduced.stats.stamps < raw.stats.stamps);
                assert(reduced.indices == raw.indices &&
                       reduced.vertices.size() == raw.vertices.size());
                for (size_t i = 0; i < raw.vertices.size(); ++i)
                    assert(!std::memcmp(&reduced.vertices[i], &raw.vertices[i], sizeof(Point)));
                assert(reduced.stats.holes == raw.stats.holes);
            }
}

int main() {
    Terrain();
    ConnectedCrowns();
    MeasuredSources();
    LegacyAsset();
    OfflineAsset();
    Bake b;
    b.Add({0, 0, 0, 1, 0, 1, 0, false});
    b.Add({0, 0, 0, std::numeric_limits<float>::quiet_NaN(), 1, 1, 0, false});
    assert(b.Build(0, 0) && b.indices.empty());
    assert(!b.Build(4, 0) && !b.Build(0, 101));
    const Plan limited{1, 0, -1, -1, 0};
    constexpr Column clipped[] = {{-1, -1, 0, 3, .1f}, {1, 1, 0, 3, .1f}};
    b.Reset();
    b.AddColumns(clipped, {0, 0, 0}, 0, 1, 23, true, &limited);
    assert(b.Build(1, 0) && b.stats.stamps == 1 && b.stats.upper == 1);
    constexpr Column crown[] = {{2, 0, 1, 3, .1f}, {2, 0, 2, 7, .1f}};
    b.Reset();
    b.AddColumns(crown, {5, 10, 9}, 1.57079633f, 2, 23, true);
    assert(b.Build(1, 0));
    Validate(b);
    assert(b.stats.upper == 1 && !b.stats.lower && b.runs.front().material == 23);
    const auto [low, high] = std::minmax_element(
        b.vertices.begin(), b.vertices.end(), [](Point a, Point c) { return a.y < c.y; });
    assert(low->y == 12 && high->y == 24);
    for (const auto& p : b.vertices)
        assert(p.x >= 4 && p.x <= 6 && p.z >= 4 && p.z <= 6);
    b.Reset();
    b.AddColumns(crown, {5, 10, 9}, 0, 1, 23, true);
    assert(b.Build(1, 100) && b.stats.holes == 1 && b.indices.empty());
    const Stamp tree{16, 16, 0, 14, 7, 7, 42, true}, rock{16, 16, 0, 3, 6, 6, 9, false};
    b.Reset();
    b.Add(tree);
    b.Add(rock);
    assert(b.Build(2, 0));
    Validate(b);
    assert(b.stats.splitTiles == 1 && b.stats.lower && b.stats.upper && !b.stats.holes);
    assert(b.runs.front().material == 9 && b.runs.back().material == 42);
    b.Reset();
    b.Add(rock);
    b.Add(tree);
    assert(b.Build(2, 100));
    Validate(b);
    assert(b.stats.holes && !b.stats.upper && b.stats.lower && b.runs.size() == 1);
    assert(b.runs.front().material == 9);
    b.Reset();
    b.Add({0, 0, 0, 3, 1, 1, 7, false});
    assert(b.Build(1, 100) && b.stats.tiles == 4 && b.stats.lower == 4);
    Validate(b);
    b.Reset();
    b.Add(tree);
    b.Add({20, 20, 80, 94, 3, 3, 20, true});
    assert(b.Build(1, 0) && !b.stats.splitTiles);
    uint32_t last = UINT32_MAX;
    for (int lod = 1; lod <= 3; ++lod) {
        b.Reset();
        for (int z = -31; z < 32; z += 2)
            for (int x = -31; x < 32; x += 2)
                b.Add({float(x), float(z), 0, 11, 1, 1, 42, true});
        assert(b.Build(lod, 25));
        Validate(b);
        assert(b.stats.holes && b.stats.upper && b.stats.triangles < last);
        last = b.stats.triangles;
        std::printf("cell=%d stamps=%u triangles=%u holes=%u occupied=%u\n",
                    1 << lod,
                    b.stats.stamps,
                    last,
                    b.stats.holes,
                    b.stats.upper);
        const auto copy = b.indices;
        const auto holes = b.stats.holes;
        b.Reset();
        for (int z = 31; z >= -31; z -= 2)
            for (int x = 31; x >= -31; x -= 2)
                b.Add({float(x), float(z), 0, 11, 1, 1, 42, true});
        assert(b.Build(lod, 25, 100, 100) && b.indices == copy && b.stats.holes == holes);
    }
}

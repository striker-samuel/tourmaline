// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "../editor/src/editor_ray_crowns.h"
#include "../tools/pak_cooker/ray_hull_paths.h"
#include <Engine/Renderer/ray_hulls.h>
#ifdef NDEBUG
#undef NDEBUG // Keep the bake and validation calls active in Release.
#endif
#include <cassert>
#include <cstdio>
#include <limits>
using namespace tour::ray_hulls;

static void Validate(const Bake& b) {
    assert(!b.overflow);
    assert(b.indices.size() == b.stats.triangles * 3);
    size_t cursor = 0;
    for (const auto& r : b.runs) {
        assert(cursor == r.first && r.count % 36 == 0);
        cursor += r.count;
    }
    assert(cursor == b.indices.size());
    for (auto i : b.indices)
        assert(i < b.vertices.size());
    // Each face must point away from the centroid, including the floor.
    for (size_t i = 0; i < b.indices.size(); i += 3) {
        const auto v = [&](size_t j) { return b.vertices[b.indices[i + j]]; };
        const auto p = v(0), q = v(1), r = v(2);
        const auto a = b.vertices[i / 36 * 8], c = b.vertices[i / 36 * 8 + 6];
        const float nx = (q.y - p.y) * (r.z - p.z) - (q.z - p.z) * (r.y - p.y);
        const float ny = (q.z - p.z) * (r.x - p.x) - (q.x - p.x) * (r.z - p.z);
        const float nz = (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
        assert(nx * (2 * p.x - a.x - c.x) + ny * (2 * p.y - a.y - c.y) +
                   nz * (2 * p.z - a.z - c.z) >
               0);
    }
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
    MeasuredSources();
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
    assert(b.vertices[0].x == 4 && b.vertices[0].z == 4);
    assert(b.vertices[0].y == 12 && b.vertices[6].y == 24);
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

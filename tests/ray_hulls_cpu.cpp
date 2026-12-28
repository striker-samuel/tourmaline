// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Renderer/ray_hulls.h>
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
        const auto v = [&](size_t j) { return b.vertices[b.indices[i+j]]; };
        const auto p = v(0), q = v(1), r = v(2);
        const auto a = b.vertices[i/36*8], c = b.vertices[i/36*8+6];
        const float nx = (q.y-p.y)*(r.z-p.z) - (q.z-p.z)*(r.y-p.y);
        const float ny = (q.z-p.z)*(r.x-p.x) - (q.x-p.x)*(r.z-p.z);
        const float nz = (q.x-p.x)*(r.y-p.y) - (q.y-p.y)*(r.x-p.x);
        assert(nx*(2*p.x-a.x-c.x)+ny*(2*p.y-a.y-c.y)+nz*(2*p.z-a.z-c.z) > 0);
    }
}

int main() {
    Bake b;
    b.Add({0,0,0,1,0,1,0,false});
    b.Add({0,0,0,std::numeric_limits<float>::quiet_NaN(),1,1,0,false});
    assert(b.Build(0,0) && b.indices.empty());
    assert(!b.Build(4,0) && !b.Build(0,101));
    constexpr Column crown[] = {{2,0,1,3,.1f}, {2,0,2,7,.1f}};
    b.Reset();
    b.AddColumns(crown, {5,10,9}, 1.57079633f, 2, 23, true);
    assert(b.Build(1,0));
    Validate(b);
    assert(b.stats.upper == 1 && !b.stats.lower && b.runs.front().material == 23);
    assert(b.vertices[0].x == 4 && b.vertices[0].z == 4);
    assert(b.vertices[0].y == 12 && b.vertices[6].y == 24);
    b.Reset();
    b.AddColumns(crown, {5,10,9}, 0, 1, 23, true);
    assert(b.Build(1,100) && b.stats.holes == 1 && b.indices.empty());
    const Stamp tree{16,16,0,14,7,7,42,true}, rock{16,16,0,3,6,6,9,false};
    b.Reset();
    b.Add(tree);
    b.Add(rock);
    assert(b.Build(2,0));
    Validate(b);
    assert(b.stats.splitTiles == 1 && b.stats.lower && b.stats.upper && !b.stats.holes);
    assert(b.runs.front().material == 9 && b.runs.back().material == 42);
    b.Reset();
    b.Add(rock);
    b.Add(tree);
    assert(b.Build(2,100));
    Validate(b);
    assert(b.stats.holes && !b.stats.upper && b.stats.lower && b.runs.size() == 1);
    assert(b.runs.front().material == 9);
    b.Reset();
    b.Add({0,0,0,3,1,1,7,false});
    assert(b.Build(1,100) && b.stats.tiles == 4 && b.stats.lower == 4);
    Validate(b);
    b.Reset();
    b.Add(tree);
    b.Add({20,20,80,94,3,3,20,true});
    assert(b.Build(1,0) && !b.stats.splitTiles);
    uint32_t last = UINT32_MAX;
    for (int lod = 1; lod <= 3; ++lod) {
        b.Reset();
        for (int z = -31; z < 32; z += 2)
            for (int x = -31; x < 32; x += 2)
                b.Add({float(x),float(z),0,11,1,1,42,true});
        assert(b.Build(lod,25));
        Validate(b);
        assert(b.stats.holes && b.stats.upper && b.stats.triangles < last);
        last = b.stats.triangles;
        std::printf("cell=%d stamps=%u triangles=%u holes=%u occupied=%u\n",
                    1<<lod,b.stats.stamps,last,b.stats.holes,b.stats.upper);
        const auto copy = b.indices;
        const auto holes = b.stats.holes;
        b.Reset();
        for (int z = 31; z >= -31; z -= 2)
            for (int x = 31; x >= -31; x -= 2)
                b.Add({float(x),float(z),0,11,1,1,42,true});
        assert(b.Build(lod,25,100,100) && b.indices == copy && b.stats.holes == holes);
    }
}

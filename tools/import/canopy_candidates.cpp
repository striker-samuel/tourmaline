// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Enumerate jittered placement cells that could intersect a set of XZ bounds.
// The GPU still evaluates the final density during placement.
#include "../../engine/shaders/placement_shared.hlsl.h"
#include <Engine/Placement/placement_canopy.h>
#include <algorithm>
#include <bit>
#include <bitset>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <map>
#include <string_view>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {
static_assert(std::endian::native == std::endian::little && sizeof(float) == 4);
using Config = tour::CanopyConfig;
constexpr int Side = Config::Side;
using Tile = std::bitset<Side * Side>;
using Cells = std::map<std::pair<int, int>, Tile>;

void Usage() {
    std::cerr << "CanopyCandidates --tile-size METRES < bounds.txt > cells.bin\n"
                 "Read world-space minX minZ maxX maxZ rectangles. Emit each touched cell once,\n"
                 "including jittered candidates outside the exact bounds. Each record contains\n"
                 "three little-endian floats (world X, world Z, density random draw).\n";
}

bool Mark(Cells& tiles, double size, double x0, double z0, double x1, double z1) {
    if (!(x0 <= x1 && z0 <= z1) ||
        std::max({std::abs(x0), std::abs(x1), std::abs(z0), std::abs(z1)}) > 1.e6)
        return false;
    const auto first = [=](double x) { return int(std::floor(x / size)); };
    const auto cell = [=](double x, int tile) {
        return std::clamp(int(std::floor((x / size - tile) * Side)), 0, Side - 1);
    };
    for (int z = first(z0); z <= first(z1); ++z)
        for (int x = first(x0); x <= first(x1); ++x) {
            auto& bits = tiles[{x, z}];
            if (tiles.size() > 4096)
                return false;
            const int a = cell(x0, x), b = cell(x1, x);
            const int c = cell(z0, z), d = cell(z1, z);
            for (int j = c; j <= d; ++j)
                for (int i = a; i <= b; ++i)
                    bits.set(j * Side + i);
        }
    return true;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3 || std::string_view(argv[1]) != "--tile-size") {
        Usage();
        return argc == 2 && std::string_view(argv[1]) == "--help" ? 0 : 64;
    }
    const std::string_view arg(argv[2]);
    float size = 0;
    const auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), size);
    if (ec != std::errc{} || end != arg.data() + arg.size() || !(size >= 1 && size <= 1000))
        return 64;
    Cells tiles;
    double x0, z0, x1, z1;
    while (std::cin >> std::ws && !std::cin.eof()) {
        if (!(std::cin >> x0 >> z0 >> x1 >> z1) || !Mark(tiles, size, x0, z0, x1, z1)) {
            std::cerr << "Invalid bounds or more than 4096 tiles in one request\n";
            return 64;
        }
    }
    if (std::cin.bad())
        return 1;
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) == -1)
        return 1;
#endif
    using namespace tour::placement_shared;
    for (const auto& [tile, bits] : tiles) {
        const auto [x, z] = tile;
        const float2 a(x * size, z * size), b = a + size;
        for (unsigned i = 0; i < bits.size(); ++i) {
            if (!bits.test(i))
                continue;
            const auto id = PlacementMakeStableID(Config::Seed, 0, Config::Node, {x, 0, z}, 0, i);
            const auto p = CanopyXZ(id, i, Side, a, b);
            const float roll = PlacementRandom01(id, uint32_t(tour::RandomChannel::Density));
            const float row[]{p.x, p.y, roll};
            if (std::fwrite(row, sizeof(row), 1, stdout) != 1)
                return 1;
        }
    }
    return std::fflush(stdout) == 0 ? 0 : 1;
}

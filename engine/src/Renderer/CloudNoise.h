// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace tour::clouds {

// Periodic in all three axes. R is the broad mass of a cloud system.
// GBA are rounded cells of decreasing size. Separate channels let the
// shader drop fine erosion on long rays and widening light cones.
inline constexpr uint32_t Side = 64;
inline constexpr uint32_t Voxels = Side * Side * Side;
static_assert((Side & (Side - 1)) == 0);

inline std::vector<uint8_t> ShapeVolume() {
    const auto index = [](int x, int y, int z) {
        constexpr unsigned mask = Side - 1;
        return ((unsigned(z) & mask) * Side + (unsigned(y) & mask)) * Side + (unsigned(x) & mask);
    };
    uint32_t seed = 0xa92f66cdu;
    const auto random = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return float(seed >> 8) * (1.f / 16777216.f);
    };
    // Splat a jittered feature per cell into the torus. Taking the maximum
    // of the radial kernels gives a clipped nearest-feature distance field
    // without searching a 3x3x3 neighbourhood for every voxel.
    const auto cells = [&](int count) {
        std::vector<float> field(Voxels);
        const float spacing = float(Side) / count;
        const float radius = .94f * spacing;
        const float scale = 1.f / (radius * radius);
        for (int k = 0; k < count; ++k)
            for (int j = 0; j < count; ++j)
                for (int i = 0; i < count; ++i) {
                    const float cx = (i + random()) * spacing;
                    const float cy = (j + random()) * spacing;
                    const float cz = (k + random()) * spacing;
                    for (int z = int(std::ceil(cz - radius)); z <= cz + radius; ++z)
                        for (int y = int(std::ceil(cy - radius)); y <= cy + radius; ++y) {
                            const float yz = (y - cy) * (y - cy) + (z - cz) * (z - cz);
                            for (int x = int(std::ceil(cx - radius)); x <= cx + radius; ++x) {
                                float& v = field[index(x, y, z)];
                                v = std::max(v, 1.f - ((x - cx) * (x - cx) + yz) * scale);
                            }
                        }
                }
        return field;
    };

    const auto lobes = cells(7);
    const auto edge = cells(13);
    const auto fine = cells(23);
    std::vector<float> grid(5 * 5 * 5);
    std::generate(grid.begin(), grid.end(), random);
    const auto corner = [&](int x, int y, int z) { return grid[(z % 5 * 5 + y % 5) * 5 + x % 5]; };
    const auto fade = [](float t) {
        t -= int(t);
        return t * t * (3.f - 2.f * t);
    };
    const auto pack = [](float v) { return uint8_t(std::clamp(v, 0.f, 1.f) * 255.f + .5f); };
    std::vector<uint8_t> volume(4 * Voxels);
    for (unsigned z = 0; z < Side; ++z)
        for (unsigned y = 0; y < Side; ++y)
            for (unsigned x = 0; x < Side; ++x) {
                const float u = x * (5.f / Side), v = y * (5.f / Side), w = z * (5.f / Side);
                const auto row = [&](int j, int k) {
                    return std::lerp(corner(int(u), j, k), corner(int(u) + 1, j, k), fade(u));
                };
                const auto plane = [&](int k) {
                    return std::lerp(row(int(v), k), row(int(v) + 1, k), fade(v));
                };
                const float mass = std::lerp(plane(int(w)), plane(int(w) + 1), fade(w));
                const auto n = index(x, y, z);
                volume[4 * n] = pack(mass);
                volume[4 * n + 1] = pack(lobes[n]);
                volume[4 * n + 2] = pack(edge[n]);
                volume[4 * n + 3] = pack(fine[n]);
            }
    return volume;
}

} // namespace tour::clouds

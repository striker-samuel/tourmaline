// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

// Four periodic test materials. The generator is shared by the renderer and
// the offline exporter. Coordinates are in repeats, sampled at texel centres.
namespace tour::terrain_relief {

enum Material : unsigned { Moss, Scoria, Mud, Basalt, Count };
inline constexpr unsigned Size = 512;
inline constexpr unsigned Levels = std::bit_width(Size);
inline constexpr std::array<const char*, Count> Names{"moss", "scoria", "mud", "basalt"};
// Period and peak-to-trough relief in metres. Mirrored by terrain_relief.hlsli.
inline constexpr std::array<float, Count> Period{2.8f, 3.2f, 2.4f, 5.6f};
inline constexpr std::array<float, Count> Relief{0.036f, 0.075f, 0.047f, 0.16f};
struct Sample {
    float height, pigment;
};
struct Texel {
    uint8_t x, y, height, pigment;
};
static_assert(sizeof(Texel) == 4);

inline float Sat(float a) {
    return std::clamp(a, 0.0f, 1.0f);
}
inline float Ease(float a) {
    return a * a * (3 - 2 * a);
}
inline float Ramp(float a, float b, float v) {
    return Ease(Sat((v - a) / (b - a)));
}

inline float Hash(int x, int y, int n, uint32_t seed) {
    // All lattice frequencies are powers of two. Wrap neighbours before
    // hashing, including sites on the negative side of a warped coordinate.
    uint32_t h =
        (uint32_t(x) & (n - 1u)) * 0x9e3779b9u ^ (uint32_t(y) & (n - 1u)) * 0x85ebca6bu ^ seed;
    h = (h ^ (h >> 16)) * 0x7feb352du;
    h = (h ^ (h >> 15)) * 0x846ca68bu;
    return float((h ^ (h >> 16)) >> 8) * (1.f / 16777216.f);
}

inline float Noise(float u, float v, int n, uint32_t seed) {
    const float px = u * n, py = v * n;
    const int x = int(std::floor(px)), y = int(std::floor(py));
    const float a = Ease(px - x), b = Ease(py - y);
    const auto row = [&](int j) {
        const float h = Hash(x, j, n, seed);
        return h + a * (Hash(x + 1, j, n, seed) - h);
    };
    return (1 - b) * row(y) + b * row(y + 1);
}

struct Cell {
    float radius, edge, variation;
};
inline Cell Cells(float u, float v, int n, uint32_t seed) {
    const float px = u * n, py = v * n;
    const int x = int(std::floor(px)), y = int(std::floor(py));
    float a = 10, b = 10, tint = 0;
    for (int j = y - 1; j <= y + 1; ++j)
        for (int i = x - 1; i <= x + 1; ++i) {
            const float dx = float(i) - px + 0.15f + 0.70f * Hash(i, j, n, seed);
            const float dy = float(j) - py + 0.15f + 0.70f * Hash(i, j, n, seed + 1);
            const float d = dx * dx + dy * dy;
            if (d < a) {
                b = a;
                a = d;
                tint = Hash(i, j, n, seed + 2);
            } else {
                b = std::min(b, d);
            }
        }
    return {std::sqrt(a), std::sqrt(b) - std::sqrt(a), tint};
}

inline Sample Evaluate(Material kind, float u, float v) {
    const uint32_t seed = 12489u + 9781u * kind;
    const float large = Noise(u, v, 4, seed);
    const float fleck = Noise(u, v, 256, seed + 4);
    const float warp = 0.046f * (Noise(u, v, 8, seed + 1) - 0.5f) +
                       0.009f * (Noise(u, v, 32, seed + 2) - 0.5f) +
                       0.002f * (Noise(u, v, 128, seed + 3) - 0.5f);
    const float x = u + warp, y = v + 0.7f * warp + 0.024f * large;
    const float lump = Noise(x, y, 16, seed + 5);
    const float grit = Noise(x, y, 64, seed + 6);
    const float sand = Noise(x, y, 128, seed + 7);
    if (kind == Basalt) {
        // Warped, jointed slabs, smaller fractures and mineral bands.
        const auto slab = Cells(x, y, 8, seed + 10);
        const auto chip = Cells(x, y, 32, seed + 13);
        const float joint = Ramp(0.005f, 0.14f, slab.edge);
        const float fissure = (1 - Ramp(0.f, 0.09f, chip.edge)) * Ramp(0.28f, 0.72f, lump);
        const float strata = Noise(x + 3 * y, y, 32, seed + 16);
        const float rock = 0.29f + 0.27f * slab.variation + 0.09f * strata - 0.075f * fissure;
        return {0.05f + joint * rock + 0.11f * large + 0.095f * lump + 0.055f * grit +
                    0.03f * sand + 0.022f * fleck,
                0.10f + joint * (0.15f + 0.22f * slab.variation + 0.16f * strata) + 0.22f * fleck +
                    0.13f * sand - 0.09f * fissure};
    }
    if (kind == Scoria) {
        // A bed of small angular chips with a second layer of vesicular stones.
        const auto pebble = Cells(u + warp * 0.22f, v + warp * 0.18f, 32, seed + 10);
        const auto chip = Cells(u, v, 128, seed + 13);
        const float dome = (1 - Ramp(0.08f, 0.53f, pebble.radius)) * Ramp(0, 0.13f, pebble.edge);
        const float stone = dome * (0.25f + 0.55f * pebble.variation);
        const float dust = Ramp(0, 0.25f, chip.edge) * (1 - dome);
        const float pores = Ramp(0.64f, 0.92f, sand) * dome;
        return {0.04f + 0.73f * stone + 0.11f * dust + 0.09f * lump + 0.075f * grit +
                    0.06f * fleck - 0.10f * pores,
                0.12f + 0.30f * fleck + 0.11f * grit + dust * 0.21f * chip.variation +
                    dome * (0.36f - 0.18f * pebble.variation) - 0.14f * pores};
    }
    if (kind == Mud) {
        // Damp fissures and fine silt ridges flatten in low puddles.
        const auto clod = Cells(x, y, 16, seed + 10);
        const float seam = Ramp(0, 0.085f, clod.edge);
        const float silt = Noise(x, 3 * y - x, 32, seed + 13);
        const float crust = Ramp(0.20f, 0.53f, 0.60f * large + 0.40f * lump);
        const float bank = 0.31f * seam + 0.13f * clod.variation * seam + 0.17f * silt +
                           0.10f * grit + 0.035f * fleck;
        return {0.08f + 0.15f * large + crust * bank,
                0.16f + 0.14f * large +
                    crust * (0.18f * seam + 0.24f * fleck + 0.17f * silt + 0.09f * sand)};
    }
    const auto tuft = Cells(x, y, 32, seed + 10);
    const float pillow = 1 - Ramp(0.f, 0.74f, tuft.radius);
    const float filament = Noise(u, v * 5 + u, 64, seed + 13);
    return {0.23f * large + 0.20f * lump + 0.22f * pillow + 0.15f * grit + 0.09f * sand +
                0.10f * filament + 0.09f * fleck,
            0.05f + 0.18f * lump + 0.21f * pillow + 0.18f * grit + 0.16f * sand + 0.25f * filament +
                0.12f * fleck};
}

inline uint8_t Byte(float value) {
    return uint8_t(Sat(value) * 255.f + 0.5f);
}

// RG = tangent normal XY, B = POM height, A = pigment variation.
// A complete mip chain is stored in the RHI upload order.
inline std::vector<Texel> Bake(Material kind) {
    std::vector<Sample> samples(Size * Size);
    for (unsigned y = 0; y < Size; ++y)
        for (unsigned x = 0; x < Size; ++x)
            samples[y * Size + x] = Evaluate(kind, (x + 0.5f) / Size, (y + 0.5f) / Size);
    std::vector<Texel> result;
    result.reserve((4 * Size * Size - 1) / 3);
    const auto h = [&](unsigned x, unsigned y) {
        return samples[(y % Size) * Size + (x % Size)].height;
    };
    const float scale = 0.5f * Size * Relief[kind] / Period[kind];
    for (unsigned y = 0; y < Size; ++y)
        for (unsigned x = 0; x < Size; ++x) {
            const auto s = samples[y * Size + x];
            const float dx = (h(x - 1, y) - h(x + 1, y)) * scale;
            const float dy = (h(x, y - 1) - h(x, y + 1)) * scale;
            const float inv = 0.5f / std::sqrt(1.f + dx * dx + dy * dy);
            result.push_back(
                {Byte(0.5f + dx * inv), Byte(0.5f + dy * inv), Byte(s.height), Byte(s.pigment)});
        }
    size_t base = 0;
    for (unsigned n = Size; n > 1; n /= 2) {
        for (unsigned y = 0; y < n; y += 2)
            for (unsigned x = 0; x < n; x += 2) {
                const size_t i = base + y * n + x;
                const auto avg = [&](uint8_t Texel::* c) {
                    return uint8_t((result[i].*c + result[i + 1].*c + result[i + n].*c +
                                    result[i + n + 1].*c + 2) /
                                   4);
                };
                result.push_back(
                    {avg(&Texel::x), avg(&Texel::y), avg(&Texel::height), avg(&Texel::pigment)});
            }
        base += n * n;
    }
    return result;
}
} // namespace tour::terrain_relief

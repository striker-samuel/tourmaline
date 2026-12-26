// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/water_settings.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace tour::terrain_rivers {

// TRV1 is a list of downstream polylines. Each starts with a uint32 point
// count, speed and foam, then float4 (x,y,z,full width) points, little endian.
// Only control points are persisted. The shared WaterSettings path computes
// the same miters, grade and flow distances as game-authored rivers.
inline constexpr char File[] = "rivers.bin";
inline constexpr char Blob[] = "terrain/rivers";
inline constexpr size_t MaxBytes = 4 + 65536 * (12 + 2 * 16);
static_assert(sizeof(RiverPoint) == 16);

// The island's falling sections are often over 300 m wide but only 40 m
// long. Avoid stretching each wave over five metres across the current.
// Reuse the same grid at both ends of every near segment.
inline constexpr uint32_t RapidAcross = 192;
inline constexpr uint32_t RapidAlong = 64;
inline constexpr uint32_t RapidIndexCount = 6 * RapidAcross * RapidAlong;
static_assert(RapidAcross % RapidAlong == 0 && RapidAcross <= 255 && RapidAlong <= 255);

inline void AppendRapidIndices(std::vector<uint32_t>& out) {
    constexpr uint32_t stride = RapidAcross + 1;
    constexpr uint32_t ratio = RapidAcross / RapidAlong;
    out.reserve(out.size() + RapidIndexCount);
    for (uint32_t j = 0; j < RapidAlong; ++j) {
        // A TRV1 segment changes plane at s+t=1. In the cells that
        // straddle it, join each row to the opposite end of the cut.
        // Every triangle then lies entirely on one original face.
        const uint32_t lo = RapidAcross - (j + 1) * ratio;
        const uint32_t hi = lo + ratio;
        for (uint32_t i = 0; i < RapidAcross; ++i) {
            const uint32_t a = j * stride + i;
            const uint32_t c = a + stride;
            const bool cut = i >= lo && i < hi;
            out.insert(out.end(),
                       {a,
                        cut ? (j + 1) * stride + lo : c,
                        a + 1,
                        cut ? j * stride + hi : a + 1,
                        c,
                        c + 1});
        }
    }
}

// Each GPU contour segment spans at most the diagonal of an 8 m cell.
// Rows on adjacent segments share the same position at each endpoint.
inline constexpr uint32_t ShoreAlong = 3;
inline constexpr uint32_t ShoreAcross = 16;
inline constexpr uint32_t ShoreIndexCount = 6 * ShoreAlong * ShoreAcross;
static_assert(ShoreAlong > 0 && ShoreAlong <= 255 && ShoreAcross > 0 && ShoreAcross <= 255);

inline void AppendShoreIndices(std::vector<uint32_t>& out) {
    constexpr uint32_t stride = ShoreAlong + 1;
    out.reserve(out.size() + ShoreIndexCount);
    for (uint32_t y = 0; y < ShoreAcross; ++y) {
        for (uint32_t x = 0; x < ShoreAlong; ++x) {
            const uint32_t a = y * stride + x;
            const uint32_t b = a + stride;
            out.insert(out.end(), {a, a + 1, b, b, a + 1, b + 1});
        }
    }
}

// Keep the full miter in the bound. A bank may be under the camera
// even when both centre points are far away. Displacement fades to zero
// by 160 m and below grade .08 in terrain_water.vert.hlsl.
inline bool NearRapid(const RiverSegment& segment, float x, float y, float z) {
    const auto& a = segment.start;
    const auto& b = segment.end;
    constexpr float margin = 180.f;
    if (std::max(a.grade, b.grade) <= .075f || y < std::min(a.y, b.y) - margin ||
        y > std::max(a.y, b.y) + margin)
        return false;
    const float dx = margin + std::max(std::abs(a.acrossX), std::abs(b.acrossX));
    const float dz = margin + std::max(std::abs(a.acrossZ), std::abs(b.acrossZ));
    return x >= std::min(a.x, b.x) - dx && x <= std::max(a.x, b.x) + dx &&
           z >= std::min(a.z, b.z) - dz && z <= std::max(a.z, b.z) + dz;
}

// A level, wide ribbon can use the automatic water mirror when the
// primary plane is distant or out of sight. Match the width and grade gates in
// terrain_water.frag. A sloping reach can never share the lake camera.
struct LakeReceiver {
    static constexpr float Radius = 340.f;
    float level = 0.f;
    float weight = 0.f;

    template <class Visible>
    void Consider(const RiverSegment& segment, float x, float y, float z, Visible visible) {
        const auto& a = segment.start;
        const auto& b = segment.end;
        const float h = y - a.y;
        if (h <= .05f || h >= Radius || a.y != b.y ||
            std::min(std::abs(a.grade), std::abs(b.grade)) >= .045f)
            return;
        const float width2 = std::max(a.acrossX * a.acrossX + a.acrossZ * a.acrossZ,
                                      b.acrossX * b.acrossX + b.acrossZ * b.acrossZ);
        if (width2 <= 155.f * 155.f)
            return;
        const float x0 = std::min(a.x - std::abs(a.acrossX), b.x - std::abs(b.acrossX));
        const float x1 = std::max(a.x + std::abs(a.acrossX), b.x + std::abs(b.acrossX));
        const float z0 = std::min(a.z - std::abs(a.acrossZ), b.z - std::abs(b.acrossZ));
        const float z1 = std::max(a.z + std::abs(a.acrossZ), b.z + std::abs(b.acrossZ));
        const float dx = x - std::clamp(x, x0, x1);
        const float dz = z - std::clamp(z, z0, z1);
        const float d2 = dx * dx + dz * dz + h * h;
        if (d2 >= Radius * Radius || !visible(x0, z0, x1, z1))
            return;
        const float t = std::clamp((Radius - std::sqrt(d2)) / 210.f, 0.f, 1.f);
        const float strength = t * t * (3.f - 2.f * t);
        if (strength > weight) {
            level = a.y;
            weight = strength;
        }
    }
};

inline bool Decode(std::span<const uint8_t> bytes, WaterSettings& out) {
    if (bytes.size() <= 4 || bytes.size() > MaxBytes || std::memcmp(bytes.data(), "TRV1", 4))
        return false;
    bytes = bytes.subspan(4);
    WaterSettings parsed;
    std::vector<RiverPoint> points;
    while (!bytes.empty()) {
        if (bytes.size() < 12)
            return false;
        uint32_t count;
        float speed, foam;
        std::memcpy(&count, bytes.data(), 4);
        std::memcpy(&speed, bytes.data() + 4, 4);
        std::memcpy(&foam, bytes.data() + 8, 4);
        bytes = bytes.subspan(12);
        if (count < 2 || count > bytes.size() / sizeof(RiverPoint))
            return false;
        points.resize(count);
        std::memcpy(points.data(), bytes.data(), count * sizeof(RiverPoint));
        bytes = bytes.subspan(count * sizeof(RiverPoint));
        if (!parsed.AddRiver(points, speed, foam))
            return false;
    }
    out = std::move(parsed);
    return true;
}

inline bool Read(const std::filesystem::path& directory,
                 WaterSettings& water,
                 std::vector<uint8_t>& bytes) {
    bytes.clear();
    const auto path = directory / File;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (!ec)
            water.ClearRivers();
        return !ec;
    }
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() <= 4 || in.tellg() > std::streamoff(MaxBytes))
        return false;
    bytes.resize(size_t(in.tellg()));
    in.seekg(0);
    return in.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size())) &&
           Decode(bytes, water);
}

} // namespace tour::terrain_rivers

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/water_settings.h>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace tour::terrain_rivers {

// TRV1 is a list of downstream polylines. Each starts with a uint32 point
// count, speed and foam, then float4 (x,y,z,full width) points, little endian.
// Only control points are persisted. The shared WaterSettings path computes
// the same miters, grade and flow distances as game-authored rivers.
inline constexpr char File[] = "rivers.bin";
inline constexpr char Blob[] = "terrain/rivers";
inline constexpr size_t MaxBytes = 4 + 65536 * (12 + 2 * 16);
static_assert(sizeof(RiverPoint) == 16);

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

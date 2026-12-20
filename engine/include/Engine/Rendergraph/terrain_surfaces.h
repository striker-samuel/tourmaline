// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>

namespace tour::terrain_surfaces {

// A complete optional material set. Each RGBA8 image contains its entire mip
// chain, largest first. The overview covers the terrain. Layers repeat in
// metres in the same order as the three palette weights, then cliff rock.
inline constexpr char File[] = "surfaces.bin";
inline constexpr char Blob[] = "terrain/surfaces";
inline constexpr std::array<uint8_t, 4> Magic{'T', 'S', 'F', '1'};
inline constexpr unsigned Overview = 2048;
inline constexpr unsigned Tile = 1024;
inline constexpr unsigned Layers = 4;
constexpr size_t ImageBytes(unsigned size) {
    size_t bytes = 0;
    for (; size; size >>= 1)
        bytes += size_t(size) * size * 4;
    return bytes;
}
inline constexpr size_t Bytes = Magic.size() + ImageBytes(Overview) + Layers * 2 * ImageBytes(Tile);
inline bool Valid(std::span<const uint8_t> data) {
    return data.size() == Bytes && std::equal(Magic.begin(), Magic.end(), data.begin());
}

// The editor and cooker read identical source bytes. Absence selects the
// procedural terrain materials. A malformed authored set must fail loudly.
inline bool Read(const std::filesystem::path& directory, std::vector<uint8_t>& out) {
    out.clear();
    auto path = directory / File;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
        return !ec;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != std::streamoff(Bytes))
        return false;
    in.seekg(0);
    out.resize(Bytes);
    return in.read(reinterpret_cast<char*>(out.data()), Bytes) && Valid(out);
}

} // namespace tour::terrain_surfaces

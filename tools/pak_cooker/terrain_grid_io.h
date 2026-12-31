// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "terrain_grid.h"
#include "terrain_channels.h"
#include "terrain_roads.h"
#include <Engine/Utils/parallel.h>
#include <Engine/WorldPartition/EcotopeTable.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <stb_image.h>
#include <stb_image_write.h>

namespace tour::terrain_grid {
namespace fs = std::filesystem;
using worldchannels::EcotopeMix;
using worldchannels::EcotopeTable;
using Pixel = glm::u8vec4;
constexpr int hSide = smvk::terrain::kHeightTileRes;
constexpr int side = smvk::terrain::kMaskTileRes;

inline std::vector<uint8_t> readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    auto n = in.tellg();
    if (n <= 0 || n > 16 * 1024 * 1024)
        throw std::runtime_error("Missing or oversized source " + path.filename().string());
    std::vector<uint8_t> data(static_cast<size_t>(n));
    if (!in.seekg(0).read(reinterpret_cast<char*>(data.data()), std::streamsize(n)))
        throw std::runtime_error("Cannot read " + path.filename().string());
    return data;
}

// Exact conflict and write verification without allocating a second copy
// of the island's compressed paint on every density-only save.
inline bool matchesFile(const fs::path& path, std::span<const uint8_t> data) {
    if (data.empty())
        return !fs::exists(path);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != std::streamoff(data.size()))
        return false;
    in.seekg(0);
    std::array<uint8_t, 65536> chunk;
    while (!data.empty()) {
        const auto n = std::min(data.size(), chunk.size());
        if (!in.read(reinterpret_cast<char*>(chunk.data()), std::streamsize(n)) ||
            std::memcmp(chunk.data(), data.data(), n))
            return false;
        data = data.subspan(n);
    }
    return true;
}

inline uint64_t fingerprint(const std::vector<uint8_t>& data) {
    uint64_t hash = 14695981039346656037ull;
    for (uint8_t b : data)
        hash = (hash ^ b) * 1099511628211ull;
    return hash;
}

inline std::vector<Pixel> decodeBytes(const fs::path& path, int size, const std::vector<uint8_t>& bytes) {
    int w, h, channels;
    if (!stbi_info_from_memory(bytes.data(), int(bytes.size()), &w, &h, &channels) || w != size ||
        h != size || channels != 4 || stbi_is_16_bit_from_memory(bytes.data(), int(bytes.size())))
        throw std::runtime_error("Expected RGBA8 " + std::to_string(size) + "px " +
                                 path.filename().string());
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> image(
        stbi_load_from_memory(bytes.data(), int(bytes.size()), &w, &h, &channels, 4),
        stbi_image_free);
    if (!image)
        throw std::runtime_error("Cannot decode " + path.filename().string());
    std::vector<Pixel> out(size * size);
    std::memcpy(out.data(), image.get(), out.size() * sizeof(Pixel));
    return out;
}

inline std::vector<Pixel> decode(const fs::path& path, int size, uint64_t* hash = nullptr) {
    const auto bytes = readFile(path);
    auto result = decodeBytes(path, size, bytes);
    if (hash)
        *hash = fingerprint(bytes);
    return result;
}

template <class Load> void loadGrid(unsigned width, unsigned limit, const Load& load) {
    const unsigned count = width * width;
    const auto parts = tour::parallel::partCount(std::min(count, limit));
    tour::parallel::runParts(parts, [&](size_t part) {
        for (size_t i = part; i < count; i += parts)
            load(unsigned(i), unsigned(i % width), unsigned(i / width));
    });
}
inline constexpr unsigned heightReaders = 4;
inline constexpr unsigned maskReaders = 8;

inline GridCopy Snapshot(const fs::path& directory) {
    namespace t = smvk::terrain;
    GridCopy copy;
    copy.root = fs::absolute(directory).lexically_normal();
    const auto text = readFile(copy.root / "terrain.meta");
    t::TerrainMeta meta;
    std::string err;
    if (!t::ParseTerrainMetaText({reinterpret_cast<const char*>(text.data()), text.size()},
                                 meta, err))
        throw std::runtime_error(err);
    copy.original = {unsigned(t::TilesPerAxis(meta)), unsigned(t::BlocksPerAxis(meta)), meta.worldSize};
    if (!copy.original.valid())
        throw std::runtime_error("Unsupported source terrain dimensions");
    copy.target = copy.original;
    copy.metaStamp = fingerprint(text);
    copy.paintStamp = fingerprint(EcotopeTable::Read(copy.root));
    const auto scan = [&](auto& stamps, auto name, unsigned count, int size) {
        stamps.resize(size_t(count) * count);
        loadGrid(count, heightReaders, [&](unsigned i, unsigned x, unsigned z) {
            decode(copy.root / (name(x, z) + ".png"), size, &stamps[i]);
        });
    };
    scan(copy.heightStamps, t::HTileName, copy.original.tiles, hSide);
    scan(copy.maskStamps, t::STileName, copy.original.blocks, side);
    return copy;
}
} // namespace tour::terrain_grid

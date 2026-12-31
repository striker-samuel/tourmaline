// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Core/Limits.h>
#include <Engine/Rendergraph/terrain_pack.h>
#include <Engine/WorldPartition/ChannelResolution.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <utility>
#include <vector>

namespace tour::terrain_grid {

enum class Resample { Adaptive, Nearest, Bilinear };
inline constexpr std::array<std::string_view, 3> filterNames{"adaptive", "nearest", "bilinear"};
// Independent square extent, elevation grid and material/channel grid.
// Preserve the centre of the terrain and the vertical units.
struct SourceGrid {
    static constexpr unsigned tile = smvk::terrain::kHeightTileRes;
    static constexpr unsigned maxTiles = 8; // editor's eager decode budget
    static constexpr unsigned maskTile = smvk::terrain::kMaskTileRes;
    static constexpr unsigned maxBlocks = 160;
    unsigned tiles = 0;
    unsigned blocks = 0;
    float metres = 0;
    Resample filter = Resample::Adaptive;
    unsigned maskWidth() const {
        return blocks * maskTile;
    }
    bool valid() const {
        return tiles && tiles <= maxTiles && blocks && blocks <= maxBlocks && metres > 0 &&
               metres <= tour::limits::MaxTerrainWorldSizeMeters &&
               size_t(filter) < filterNames.size();
    }
    bool setMaskWidth(unsigned n) {
        if (!n || n % maskTile || n / maskTile > maxBlocks)
            return false;
        blocks = n / maskTile;
        return true;
    }
    unsigned width() const {
        return tiles * tile;
    }
    float pitch(float world) const {
        return tiles ? world / width() : 0;
    }
    bool setWidth(unsigned n) {
        if (!n || n % tile || n / tile > maxTiles)
            return false;
        tiles = n / tile;
        return true;
    }
    bool setPitch(float world, float metres) {
        if (!(world > 0) || !std::isfinite(world) || !(metres > 0) || !std::isfinite(metres))
            return false;
        tiles = 1;
        for (unsigned n = 2; n <= maxTiles; ++n)
            if (std::abs(SourceGrid{n}.pitch(world) - metres) <= std::abs(pitch(world) - metres))
                tiles = n;
        return true;
    }
};

inline constexpr std::array<std::string_view, 4> worldPresets{"full",
                                                              "balanced",
                                                              "half",
                                                              "quarter"};
inline bool setWorldPreset(tour::worldchannels::ResolutionProfile& profile,
                           std::string_view preset) {
    using namespace tour::worldchannels;
    ResolutionProfile next;
    if (preset == "balanced") {
        next.world = Resolution::Half;
        next.overrides[size_t(worldchannels::Surface::Height)] = Resolution::Full;
        next.overrides[size_t(worldchannels::Surface::Coverage)] = Resolution::Full;
        next.overrides[size_t(worldchannels::Surface::Navigation)] = Resolution::Full;
    } else if (preset == "half")
        next.world = Resolution::Half;
    else if (preset == "quarter")
        next.world = Resolution::Quarter;
    else if (preset != "full")
        return false;
    profile = next;
    return true;
}

// Own the source snapshot. No editor, renderer or database pointers escape
// to the worker. The caller publishes the new directory only after success.
struct GridCopy {
    std::filesystem::path root;
    SourceGrid original, target;
    unsigned editStep = 1;
    std::vector<std::pair<uint32_t, uint16_t>> sculpt;
    std::vector<uint64_t> heightStamps;
    std::vector<uint64_t> maskStamps;
    uint64_t metaStamp{}, paintStamp{};
    void write(const std::filesystem::path& output) const;
};
} // namespace tour::terrain_grid

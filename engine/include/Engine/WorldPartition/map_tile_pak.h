// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
// Map tile page adapter for the existing SMPA archive. Tile identity is
// logical; one pak can store any number of tiles. Pages are individually
// checksummed/seekable by the PakReader, not loaded as one WorldPage.
#include <Engine/Asset/pak.h>
#include <Engine/WorldPartition/SceneTileProvider.h>
#include <Engine/WorldPartition/map_tile_codec.h>

#include <array>
#include <charconv>
#include <map>
#include <string_view>

#include <string>
#include <vector>

namespace tour {

// Forward declaration (the definition sits below the tile discovery;
// GCC/MSVC reject the use-before-declaration otherwise - the CI red on
// every platform).
inline bool ReadMapManifest(const tour::PakReader& reader,
                            tour::worldpartition::WorldId world,
                            uint32_t& tileCount,
                            uint32_t& persistentCount);

inline std::string TilePath(tour::worldpartition::WorldTileKey tile) {
    return "worlds/" + std::to_string(tile.world) + "/tiles/" + std::to_string(tile.cell.x) + "_" +
           std::to_string(tile.cell.z) + ".mtile";
}

// The pak TOC is already a bounded, indexed metadata manifest. Discover
// logical tiles without fetching/allocating any tile payloads. The provider
// reads one active Map at a time; other Maps may coexist in the same pak.
inline bool DiscoverMapTiles(const tour::PakReader& reader,
                             tour::worldpartition::WorldId world,
                             std::vector<tour::worldpartition::SceneTileDescriptor>& out) {
    if (!world)
        return false;
    uint32_t expectedTiles = 0, expectedPersistent = 0;
    if (!ReadMapManifest(reader, world, expectedTiles, expectedPersistent))
        return false;
    std::map<tour::worldpartition::WorldTileKey, uint64_t, tour::worldpartition::WorldTileKeyLess>
        found;
    const std::string prefix = "worlds/" + std::to_string(world) + "/tiles/";
    constexpr std::string_view suffix = ".mtile";
    for (const auto* entry : reader.BlobsOfKind(tour::PakAssetKind::MapTile)) {
        const std::string_view path(entry->path);
        if (!path.starts_with(prefix))
            continue;
        if (!path.ends_with(suffix))
            return false;
        const std::string_view base =
            path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
        const size_t sep = base.find('_');
        if (sep == std::string_view::npos || base.find('_', sep + 1) != std::string_view::npos)
            return false;
        int64_t x = 0, z = 0;
        const auto left = base.substr(0, sep);
        const auto right = base.substr(sep + 1);
        const auto px = std::from_chars(left.data(), left.data() + left.size(), x);
        const auto pz = std::from_chars(right.data(), right.data() + right.size(), z);
        if (px.ec != std::errc{} || pz.ec != std::errc{} || px.ptr != left.data() + left.size() ||
            pz.ptr != right.data() + right.size())
            return false;
        const tour::worldpartition::WorldTileKey key{world, {x, z}};
        // The request payload identity is an archive-local slot ticket.
        // Stable spatial identity is the WorldTileKey, never this slot.
        if (reader.FindBySlot(entry->slot) != entry || path != TilePath(key) ||
            !found.emplace(key, uint64_t(entry->slot) + 1).second)
            return false;
    }
    if (found.size() != expectedTiles)
        return false;
    std::vector<tour::worldpartition::SceneTileDescriptor> next;
    next.reserve(found.size());
    for (const auto& [key, slot] : found)
        next.push_back({key, slot});
    out = std::move(next);
    return true;
}

inline std::string MapManifestPath(tour::worldpartition::WorldId world) {
    return "worlds/" + std::to_string(world) + "/manifest.mmap";
}

// Fixed-width metadata page. Required even for empty Maps so a world ID
// exists in the archive without any resident scene placement or tile.
inline constexpr uint32_t kMapManifestMagic = 0x31504D4D; // "MMP1" LE
inline bool ReadMapManifest(const tour::PakReader& reader,
                            tour::worldpartition::WorldId world,
                            uint32_t& tileCount,
                            uint32_t& persistentCount) {
    if (!world)
        return false;
    const auto* entry = reader.Find(tour::PakAssetKind::MapManifest, MapManifestPath(world));
    if (!entry)
        return false;
    try {
        const auto bytes = reader.Payload(*entry);
        if (bytes.size() != 24)
            return false;
        size_t pos = 0;
        uint32_t magic = 0, version = 0, tiles = 0, persistent = 0;
        uint64_t id = 0;
        if (!ReadU32(bytes, pos, magic) || magic != kMapManifestMagic ||
            !ReadU32(bytes, pos, version) || version != 1 || !ReadU64(bytes, pos, id) ||
            id != world || !ReadU32(bytes, pos, tiles) || !ReadU32(bytes, pos, persistent))
            return false;
        tileCount = tiles;
        persistentCount = persistent;
        return true;
    } catch (...) {
        return false;
    }
}

inline std::string PersistentPath(tour::worldpartition::WorldId world) {
    return "worlds/" + std::to_string(world) + "/persistent.mtile";
}

// A non-spatial record is a distinct pak path: never included in resident
// cell enumeration. Its page uses MTL2's record layout with reserved cell
// coordinate (0,0), but cannot collide with an actual (0,0) tile path.
inline bool ReadPersistentPlacements(const tour::PakReader& reader,
                                     tour::worldpartition::WorldId world,
                                     std::vector<CookedMapPlacement>& out) {
    if (!world)
        return false;
    uint32_t countTiles = 0, countPersistent = 0;
    if (!ReadMapManifest(reader, world, countTiles, countPersistent))
        return false;
    const auto* entry = reader.Find(tour::PakAssetKind::MapTile, PersistentPath(world));
    if (!entry) {
        if (countPersistent != 0)
            return false;
        out.clear();
        return true;
    }
    try {
        std::vector<CookedMapPlacement> decoded;
        if (!DecodeTile(reader.Payload(*entry), {world, {0, 0}}, decoded) ||
            decoded.size() != countPersistent)
            return false;
        out = std::move(decoded);
        return true;
    } catch (...) {
        return false;
    }
}

// Does not finalize the pak. Caller may add other assets and choose regional
// packaging. Fail-fast on invalid placement page or repeated logical key.
inline bool AddMapTiles(tour::PakWriter& writer, const CompiledMapTiles& tiles) {
    if (!tiles.world || tiles.tiles.size() > uint64_t(UINT32_MAX) ||
        tiles.persistent.size() > uint64_t(UINT32_MAX))
        return false;
    std::vector<uint8_t> header;
    WriteU32(header, kMapManifestMagic);
    WriteU32(header, 1);
    WriteU64(header, tiles.world);
    WriteU32(header, uint32_t(tiles.tiles.size()));
    WriteU32(header, uint32_t(tiles.persistent.size()));
    if (!writer.AddBlob(
            tour::PakAssetKind::MapManifest, MapManifestPath(tiles.world), std::move(header)))
        return false;
    if (!tiles.persistent.empty()) {
        std::vector<uint8_t> bytes;
        if (!EncodeTile({tiles.world, {0, 0}}, tiles.persistent, bytes) ||
            !writer.AddBlob(
                tour::PakAssetKind::MapTile, PersistentPath(tiles.world), std::move(bytes)))
            return false;
    }
    for (const auto& [cell, placements] : tiles.tiles) {
        const tour::worldpartition::WorldTileKey tile{tiles.world, cell};
        std::vector<uint8_t> bytes;
        if (!EncodeTile(tile, placements, bytes) ||
            !writer.AddBlob(tour::PakAssetKind::MapTile, TilePath(tile), std::move(bytes)))
            return false;
    }
    return true;
}

// Request slots come from DiscoverMapTiles for this exact reader. The
// runtime owns no page database. One contiguous staging buffer can be reused
// for successive batches. Ranges are in placements, in request order.
struct MapTileBatchRequest {
    std::span<const worldpartition::SceneTileDescriptor> tiles;
    size_t maxPlacements = kMaxPlacementsPerTile;
};
struct MapTileUploadRange {
    size_t first{}, count{};
    bool valid{};
    std::span<const CookedMapPlacement> records(std::span<const CookedMapPlacement> storage) const {
        if (!valid || first > storage.size() || count > storage.size() - first)
            return {};
        return storage.subspan(first, count);
    }
};

// Returns the number of completed requests. An invalid page produces an
// invalid range without invalidating its neighbours. A short batch means
// the next page needs more room. Resume with tiles.subspan(completed).
inline size_t ReadMapTileBatch(const PakReader& reader,
                               MapTileBatchRequest request,
                               std::vector<CookedMapPlacement>& storage,
                               std::span<MapTileUploadRange> ranges) {
    storage.clear();
    const auto count = std::min(request.tiles.size(), ranges.size());
    const auto lookup = [&](size_t i) -> const PakTocEntry* {
        const auto& d = request.tiles[i];
        if (!d.tile.world || !d.contentId || d.contentId - 1 > UINT32_MAX)
            return nullptr;
        const auto* entry = reader.FindBySlot(uint32_t(d.contentId - 1));
        if (!entry || entry->kind != PakAssetKind::MapTile ||
            std::string_view(entry->path).ends_with("/persistent.mtile"))
            return nullptr;
        return entry;
    };
    // Compile separate file and resident loops. The hot resident path
    // needs just a slot lookup and the verified borrowed span.
    const auto read = [&](auto payload) {
        for (size_t i = 0; i < count; ++i) {
            auto& range = ranges[i];
            range = {storage.size(), 0, false};
            try {
                auto page = payload(i);
                if (page.empty())
                    continue;
                const auto result = tile_detail::AppendTile(
                    page, request.tiles[i].tile, storage, request.maxPlacements);
                if (result == tile_detail::AppendResult::Full)
                    return i;
                range.valid = result == tile_detail::AppendResult::Ready;
                range.count = storage.size() - range.first;
            } catch (const std::exception&) {
                storage.resize(range.first);
            }
        }
        return count;
    };
    if (reader.HasImage())
        return read([&](size_t i) {
            auto* entry = lookup(i);
            return entry ? reader.Payload(*entry) : std::span<const uint8_t>{};
        });
    // Preserve priority order. Adjacent entries may share one file read.
    PakReader::UncachedBatch file(reader);
    constexpr size_t width = 8;
    std::array<const PakTocEntry*, width> entries;
    return read([&](size_t i) {
        size_t row = i % width;
        if (!row)
            for (size_t j = 0; j < std::min(width, count - i); j++)
                entries[j] = lookup(i + j);
        auto* entry = entries[row];
        auto following =
            std::span(entries).subspan(row + 1, std::min(width - row - 1, count - i - 1));
        return entry ? file.Payload(*entry, following) : std::span<const uint8_t>{};
    });
}

inline bool ReadManifestTile(const PakReader& reader,
                             const worldpartition::SceneTileDescriptor& d,
                             std::vector<CookedMapPlacement>& out) {
    MapTileUploadRange range;
    std::vector<CookedMapPlacement> records;
    if (ReadMapTileBatch(reader, {{&d, 1}}, records, {&range, 1}) != 1 || !range.valid)
        return false;
    out = std::move(records);
    return true;
}

// Returns false for no page, corrupt page, wrong cell or invalid payload.
// Output remains unchanged on validation failure.
inline bool ReadMapTile(const tour::PakReader& reader,
                        tour::worldpartition::WorldTileKey tile,
                        std::vector<CookedMapPlacement>& out) {
    if (!tile.world)
        return false;
    const auto* entry = reader.Find(tour::PakAssetKind::MapTile, TilePath(tile));
    if (!entry)
        return false;
    try {
        return DecodeTile(reader.Payload(*entry), tile, out);
    } catch (...) {
        // CRC/decompress failures must not leak half-initialized placement
        // records to the runtime. The host reports the failing tile/key.
        return false;
    }
}
} // namespace tour

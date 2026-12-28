// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Map hierarchy is authored world placement, NOT an in-memory Scene clone.
#include <Engine/WorldPartition/WorldMap.h>
#include <Engine/WorldPartition/map_text.h>
#include <Engine/WorldPartition/map_tile_codec.h>
#include <Engine/WorldPartition/map_tile_pak.h>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>

static int failures = 0;
static void Check(bool cond, const char* what) {
    if (!cond) {
        ++failures;
        std::cerr << "FAIL " << what << "\n";
    }
}
static tour::MapNode Node(uint64_t id,
                          uint32_t parent,
                          double x,
                          double z,
                          uint64_t sceneId,
                          bool persistent = false) {
    tour::MapNode n{};
    n.id = id;
    n.parent = parent;
    n.localTransform = glm::translate(glm::dmat4(1.0), glm::dvec3(x, 0.0, z));
    n.sceneAssetId = sceneId;
    n.persistent = persistent;
    return n;
}
// Optional host-only diagnostic. Run WorldMapTests --bench to measure
// the same cooked placements with the path lookup and manifest slot APIs.
static void BenchTiles(int count) {
    using Clock = std::chrono::steady_clock;
    tour::CompiledMapTiles map{};
    map.world = 98;
    for (int x = 0; x < count; x++) {
        auto& placements = map.tiles[{x, 0}];
        for (uint64_t j = 1; j <= 16; j++)
            placements.push_back(
                {uint64_t(x) * 16 + j,
                 j,
                 glm::translate(glm::dmat4(1), glm::dvec3(256.0 * x, 0, double(j)))});
    }
    tour::PakWriter writer;
    Check(tour::AddMapTiles(writer, map), "benchmark pack");
    auto image = writer.Finalize();
    std::string err;
    auto reader = tour::PakReader::Open(image, err);
    std::vector<tour::worldpartition::SceneTileDescriptor> tiles;
    if (!reader || !tour::DiscoverMapTiles(*reader, map.world, tiles)) {
        Check(false, "benchmark discover");
        return;
    }
    std::vector<tour::CookedMapPlacement> staging;
    std::vector<tour::MapTileUploadRange> ranges(tiles.size());
    const int iterations = std::max(8, 4096 / count);
    auto sample = [&](bool batch) {
        uint64_t checksum = 0;
        auto time = Clock::now();
        for (int i = 0; i < iterations; i++) {
            if (batch) {
                Check(tour::ReadMapTileBatch(*reader, {tiles}, staging, ranges) == tiles.size(),
                      "benchmark complete");
                for (auto& range : ranges) {
                    auto records = range.records(staging);
                    if (!records.empty())
                        checksum += records.back().mapNodeId;
                }
            } else {
                for (auto& d : tiles) {
                    Check(tour::ReadMapTile(*reader, d.tile, staging), "benchmark individual");
                    if (!staging.empty())
                        checksum += staging.back().mapNodeId;
                }
            }
        }
        Check(checksum == uint64_t(iterations) * 8 * count * (count + 1),
              "benchmark identical placements");
        return std::chrono::duration<double, std::micro>(Clock::now() - time).count() / iterations;
    };
    sample(true); // verify CRCs and warm the shared cache before both timed paths
    const auto single = sample(false);
    const auto batch = sample(true);
    std::cout << "tiles=" << count << " bytes=" << staging.size() * sizeof(tour::CookedMapPlacement)
              << " lookup_us=" << single << " batch_us=" << batch << "\n";
}
int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--bench")
        for (int n : {1, 100, 1000})
            BenchTiles(n);
    tour::Map map{};
    map.id = 0x123456789ULL;
    map.nodes = {Node(30, tour::kMapNodeInvalid, -256.0, 512.0, 0),
                 Node(20, 0, -1.0, 0.0, 202),
                 Node(10, 0, 512.0, 0.0, 101),
                 Node(40, 0, 0.0, 0.0, 404, true)};
    tour::CompiledMapTiles out{};
    Check(tour::CompileMapTilePlacements(map, out), "valid map compiles");
    Check(out.tiles.size() == 2 && out.tiles.count({-2, 2}) == 1 && out.tiles.count({1, 2}) == 1,
          "world transforms and negative cells");
    Check(out.tiles.at({-2, 2})[0].sceneAssetId == 202 &&
              out.tiles.at({1, 2})[0].sceneAssetId == 101,
          "scene assets referenced without copying local hierarchy");
    Check(out.persistent.size() == 1 && out.persistent[0].mapNodeId == 40,
          "persistent placement separated from tiles");
    {
        const tour::worldpartition::WorldTileKey key{map.id, {-2, 2}};
        std::vector<uint8_t> bytes, bytes2;
        const auto& placements = out.tiles.at(key.cell);
        Check(tour::EncodeTile(key, placements, bytes) &&
                  tour::EncodeTile(key, placements, bytes2) && bytes == bytes2,
              "tile encoding deterministic");
        std::vector<tour::CookedMapPlacement> decoded;
        Check(tour::DecodeTile(bytes, key, decoded) && decoded.size() == 1 &&
                  decoded[0].mapNodeId == 20 && decoded[0].sceneAssetId == 202,
              "tile page roundtrip");
        Check(!tour::DecodeTile(bytes, {map.id, {1, 2}}, decoded),
              "cross-cell page substitution rejected");
        Check(!tour::DecodeTile(bytes, {map.id + 1, {-2, 2}}, decoded),
              "other world with same tile coordinates rejected");
        auto invalid = bytes;
        std::fill_n(invalid.begin() + tour::kTileHeaderBytes + 16, 8, 0xff);
        Check(!tour::DecodeTile(invalid, key, decoded) && decoded.size() == 1 &&
                  decoded.front().mapNodeId == 20,
              "bulk load rejects non-finite transforms transactionally");
        bytes.pop_back();
        Check(!tour::DecodeTile(bytes, key, decoded) && decoded.size() == 1,
              "truncated page rejected transactionally");
    }
    {
        tour::PakWriter writer;
        Check(tour::AddMapTiles(writer, out), "map tiles packed via SMPA writer");
        std::vector<tour::worldpartition::SceneTileDescriptor> discovery;
        // Also include another world at the very same cell addresses:
        // the pak is a container, not the source of tile identity.
        tour::CompiledMapTiles other = out;
        other.world = map.id + 1;
        Check(tour::AddMapTiles(writer, other), "one pak carries multiple authored Maps");
        const std::vector<uint8_t> image = writer.Finalize();
        std::string err;
        auto reader = tour::PakReader::Open(image, err);
        Check(reader.has_value(), "SMPA map pages parse");
        if (reader) {
            std::vector<tour::CookedMapPlacement> decoded;
            Check(tour::ReadMapTile(*reader, {map.id, {-2, 2}}, decoded) && decoded.size() == 1 &&
                      decoded[0].mapNodeId == 20,
                  "tile fetched by logical cell without WorldPage");
            Check(!tour::ReadMapTile(*reader, {map.id, {9, 9}}, decoded) && decoded.size() == 1,
                  "missing tile leaves output unchanged");
            Check(tour::ReadMapTile(*reader, {map.id + 1, {-2, 2}}, decoded) && decoded.size() == 1,
                  "world ID namespaces pak tile lookup");
            uint32_t tilesCount = 0, persistentCount = 0;
            Check(tour::ReadMapManifest(*reader, map.id, tilesCount, persistentCount) &&
                      tilesCount == 2 && persistentCount == 1,
                  "typed Map manifest carries stable WorldId and counts");
            Check(!tour::ReadMapManifest(*reader, map.id + 999, tilesCount, persistentCount),
                  "absent world manifest fails closed");
            std::vector<tour::CookedMapPlacement> persistent;
            Check(tour::ReadPersistentPlacements(*reader, map.id, persistent) &&
                      persistent.size() == 1 && persistent.front().mapNodeId == 40 &&
                      persistent.front().sceneAssetId == 404,
                  "persistent placements roundtrip without joining tile residency");
            Check(tour::ReadPersistentPlacements(*reader, map.id + 1, persistent) &&
                      persistent.size() == 1,
                  "separate world has its own persistent page");
            Check(tour::DiscoverMapTiles(*reader, map.id, discovery) && discovery.size() == 2 &&
                      discovery.front().tile.world == map.id,
                  "discover only active world's tile metadata without reading pages");
            if (discovery.size() == 2) {
                auto verify = [&](const tour::PakReader& source) {
                    std::array<tour::MapTileUploadRange, 4> ranges;
                    auto wrong = discovery[0];
                    wrong.contentId = discovery[1].contentId;
                    auto missing = discovery[0];
                    missing.contentId = UINT64_MAX;
                    std::array request{discovery[0], wrong, missing, discovery[1]};
                    auto n = tour::ReadMapTileBatch(source, {request}, decoded, ranges);
                    Check(n == 4 && decoded.size() == 2 && ranges[0].valid && !ranges[1].valid &&
                              !ranges[2].valid && ranges[3].valid && ranges[0].count == 1 &&
                              ranges[3].first == 1 && ranges[3].records(decoded).size() == 1 &&
                              decoded.front().mapNodeId == 20 && decoded.back().mapNodeId == 10,
                          "manifest slots retain request order and isolate bad pages");
                    Check(tour::ReadMapTileBatch(source, {discovery, 1}, decoded, ranges) == 1 &&
                              decoded.size() == 1 && decoded.front().sceneAssetId == 202,
                          "batch stops at placement budget");
                    Check(tour::ReadMapTileBatch(
                              source, {std::span(discovery).subspan(1), 1}, decoded, ranges) == 1 &&
                              decoded.size() == 1 && decoded.front().sceneAssetId == 101,
                          "resume batch");
                    Check(tour::ReadMapTileBatch(source, {discovery, 0}, decoded, ranges) == 0 &&
                              decoded.empty(),
                          "zero staging budget");
                    Check(tour::ReadManifestTile(source, discovery.front(), decoded) &&
                              decoded.front().worldTransform ==
                                  out.tiles.at({-2, 2}).front().worldTransform,
                          "direct range and original matrix agree");
                };
                verify(*reader);
                const auto path =
                    std::filesystem::temp_directory_path() /
                    ("tourmaline-batch-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                     ".pak");
                {
                    std::ofstream file(path, std::ios::binary);
                    file.write(reinterpret_cast<const char*>(image.data()),
                               std::streamsize(image.size()));
                }
                {
                    auto fileReader = tour::PakReader::OpenFile(path.string(), err);
                    Check(fileReader.has_value(), "file-backed batch mount");
                    if (fileReader)
                        verify(*fileReader);
                }
                std::filesystem::remove(path);
            }
            Check(tour::DiscoverMapTiles(*reader, map.id + 1, discovery) && discovery.size() == 2 &&
                      discovery.front().tile.world == map.id + 1,
                  "overlapping cells in second Map remain independent");
            Check(reader->BlobsOfKind(tour::PakAssetKind::MapTile).size() == 6,
                  "four streamed pages and two persistent Map pages");
        }
    }
    Check(out.world == map.id, "compiled map preserves authored world identity");
    tour::Map missingWorld = map;
    missingWorld.id = 0;
    Check(!tour::CompileMapTilePlacements(missingWorld, out), "zero world ID rejected");
    {
        const std::string source = "map 1 4886718345\n"
                                   "node 30 0 0 0 -256 0 512\n"
                                   "node 20 30 202 0 -1 0 0\n"
                                   "node 10 30 101 0 512 0 0\n"
                                   "node 40 30 404 1 0 0 0\n";
        tour::Map parsed;
        std::string error;
        Check(tour::ParseMap(source, parsed, error) && parsed.id == map.id &&
                  parsed.nodes.size() == 4,
              "strict authored map file parses");
        tour::CompiledMapTiles compiled;
        Check(tour::CompileMapTilePlacements(parsed, compiled) && compiled.tiles.size() == 2 &&
                  compiled.persistent.size() == 1,
              "authored map file feeds cooked tiles");
        Check(!tour::ParseMap("map 1 99\nnode 1 2 300 0 0 0 0\n", parsed, error),
              "unknown authored parent fails closed");
        Check(!tour::ParseMap("map 1 99\nnode 1 0 300 0 0 0 0 trailing\n", parsed, error),
              "trailing tokens fail closed");
        Check(!tour::ParseMap("map 1 99\nnode 1 2 300 0 0 0 0\n"
                              "node 2 1 0 0 0 0 0\n",
                              parsed,
                              error),
              "authored map ancestry cycle fails");
    }
    {
        tour::CompiledMapTiles empty;
        empty.world = 999;
        tour::PakWriter writer;
        Check(tour::AddMapTiles(writer, empty), "empty Map still emits identity page");
        const auto bytes = writer.Finalize();
        std::string err;
        auto reader = tour::PakReader::Open(bytes, err);
        std::vector<tour::worldpartition::SceneTileDescriptor> descriptors;
        Check(reader && tour::DiscoverMapTiles(*reader, 999, descriptors) && descriptors.empty(),
              "empty Map discovered without tile allocation");
    }
    const auto oldTiles = out.tiles.size();
    tour::Map invalid = map;
    invalid.nodes[1].parent = 1;
    Check(!tour::CompileMapTilePlacements(invalid, out) && out.tiles.size() == oldTiles,
          "cycle rejected transactionally");
    invalid = map;
    invalid.nodes[2].id = 20;
    Check(!tour::CompileMapTilePlacements(invalid, out), "duplicate stable ID");
    invalid = map;
    invalid.nodes[2].parent = 99;
    Check(!tour::CompileMapTilePlacements(invalid, out), "bad parent");
    invalid = map;
    invalid.nodes[1].localTransform[0][0] = std::numeric_limits<double>::infinity();
    Check(!tour::CompileMapTilePlacements(invalid, out), "nonfinite local");
    std::cout << "world_map failures=" << failures << "\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}

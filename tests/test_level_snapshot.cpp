// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Authoring -> project recipe source -> existing SMPA -> runtime upload ranges.
#include <Engine/WorldPartition/map_text.h>
#include <Engine/WorldPartition/map_tile_pak.h>
#include <SQLiteCpp/SQLiteCpp.h>
#include <level_snapshot.h>

#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;
using namespace tour::authoring;
int checks = 0;
void check(bool value, const char* message) {
    if (!value)
        throw std::runtime_error(message);
    ++checks;
}
template <typename F> void reject(F fn, std::string_view expected) {
    try {
        fn();
    } catch (const std::exception& e) {
        if (std::string_view(e.what()).find(expected) == std::string::npos)
            throw;
        ++checks;
        return;
    }
    throw std::runtime_error("Expected failure for " + std::string(expected));
}
std::string id(int n) {
    auto s = std::to_string(n);
    return std::string(32 - s.size(), '0') + s;
}
const Level level{id(1), id(2), 0x8000000000000003ULL};
const std::string asset = id(4);

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<tour::CookedMapPlacement> cook(const fs::path& folder, const MapExport& out) {
    const auto text = read(folder / out.file);
    check(ObjectDigest(text) == out.digest, "Map source digest");
    tour::Map map;
    std::string error;
    check(tour::ParseMap(text, map, error) && map.id == level.world &&
              map.nodes.size() == out.nodes,
          "Recipe parser");
    tour::CompiledMapTiles compiled;
    check(tour::CompileMapTilePlacements(map, compiled), "Placement compiler");
    tour::PakWriter writer;
    writer.SetCompression(smvk::PakCompression::Lz4);
    check(tour::AddMapTiles(writer, compiled), "SMPA manifest and pages");
    auto image = writer.Finalize();
    auto reader = tour::PakReader::Open(image, error);
    std::vector<tour::worldpartition::SceneTileDescriptor> tiles;
    check(reader && tour::DiscoverMapTiles(*reader, level.world, tiles) &&
              tiles.size() == compiled.tiles.size(),
          "Manifest discovery");
    std::vector<tour::CookedMapPlacement> staging;
    std::vector<tour::MapTileUploadRange> ranges(tiles.size());
    check(tour::ReadMapTileBatch(*reader, {tiles}, staging, ranges) == tiles.size() &&
              staging.size() == out.placements,
          "All placement ranges decoded");
    for (size_t i = 0; i < tiles.size(); ++i) {
        auto records = ranges[i].records(staging);
        auto& expected = compiled.tiles.at(tiles[i].tile.cell);
        check(records.size() == expected.size(), "Per-tile upload count");
        for (size_t j = 0; j < records.size(); ++j)
            check(records[j].sceneAssetId == 4097 &&
                      records[j].mapNodeId == expected[j].mapNodeId &&
                      records[j].worldTransform == expected[j].worldTransform,
                  "Stable placement and matrix through cooked map");
    }
    return staging;
}

void exercise(const fs::path& root) {
    auto catalog = root / ".tourmaline";
    auto out = root / "content" / "maps";
    fs::create_directory(catalog);
    std::ofstream(root / "project.tourproj") << "version=2\nguid=" << level.project << "\n";
    SQLite::Database index(catalog / "assets.db", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    index.exec("CREATE TABLE assets(guid,kind); CREATE TABLE content_ids(guid,id,kind,active);"
               "INSERT INTO assets VALUES('" +
               asset +
               "','scene');"
               "INSERT INTO content_ids VALUES('" +
               asset + "',4097,'scene',1)");
    Ledger db((root / "ledger").string(), level);
    auto exportAt = [&](int64_t rev, const std::string& digest = {}) {
        return ExportLevelMap(db, rev, root.string(), out.string(), digest);
    };
    reject([&] { exportAt(1); }, "Snapshot is not available");
    check(!fs::exists(out), "Invalid revision publishes nothing");
    auto empty = exportAt(0);
    check(empty.nodes == 0 && cook(out, empty).empty(), "Empty world has a manifest");
    const auto authored = out / "main.map";
    std::ofstream(authored) << "original";

    Node group{id(11), {}, {}, "Anchor", {-8192.25, 2, .125}};
    group.rotation = {0, std::sqrt(.5), 0, std::sqrt(.5)};
    group.scale = {3, 1, 2};
    Node child{id(10), group.id, asset, "Nested", {0, 3, 2}};
    Scope west{-2, 0};
    Change change{level, id(6), id(7), "Six pages"};
    change.edits.push_back({{west}, 0, {child, group}});
    for (int i = 0; i < 5; ++i) {
        Node node{id(50 + i), {}, asset, "East", {8192. * i, 0, .125}};
        change.edits.push_back({{{i, 0}}, 0, {node}});
    }
    check(db.submit(change).status == Status::Published, "Published six pages");
    auto first = exportAt(1);
    check(first.pages == 6 && first.nodes == 7 && first.scenes == 1 && first.placements == 6,
          "Multiple fetch batches and repeated scene");
    auto original = cook(out, first);
    auto matrix = original.at(0).worldTransform;
    check(std::abs(matrix[3].x + 8188.25) < 1e-10 && matrix[3].y == 5. &&
              std::abs(matrix[3].z - .125) < 1e-10 && std::abs(matrix[0].z + 3) < 1e-10 &&
              std::abs(matrix[2].x - 2) < 1e-10,
          "Child inherits scale and XYZW rotation");
    check(tour::worldpartition::GetWorldCell(glm::dvec3(matrix[3])).x == -32,
          "Runtime tile chosen by final position across authoring boundary");

    auto moved = group;
    moved.position[0] = -20.;
    const Scope dest{-1, 0};
    check(db.submit({level,
                     id(6),
                     id(8),
                     "Move",
                     {{db.read(west, 1).version, 1, {}}, {{dest}, 1, {child, moved}}}})
                  .revision == 2,
          "Published cross-page move");
    auto next = exportAt(2);
    auto after = cook(out, next);
    check(next.digest != first.digest && next.pages == 6 &&
              after.front().mapNodeId == original.front().mapNodeId &&
              std::abs(after.front().worldTransform[3].x + 16) < 1e-10,
          "Move without double ownership or identity churn");
    check(exportAt(1, first.digest).file == first.file, "Rebuild historical snapshot");
    reject([&] { exportAt(2, first.digest); }, "expected digest");
    check(read(authored) == "original", "Ordinary authored map never changed");

    auto publish = [&] {
        Ledger client((root / "ledger").string(), level);
        return ExportLevelMap(client, 1, root.string(), (root / "parallel").string());
    };
    auto request = std::async(std::launch::async, publish);
    auto other = publish();
    check(request.get().file == other.file && other.file == first.file &&
              read(root / "parallel" / other.file) == read(out / first.file),
          "Concurrent publishers agree on one complete artifact");

    index.exec("UPDATE content_ids SET active=0");
    reject([&] { exportAt(1); }, "No active project Scene ID");
    index.exec("UPDATE content_ids SET active=1,kind='mesh'");
    reject([&] { exportAt(1); }, "No active project Scene ID");
    index.exec("UPDATE content_ids SET kind='scene',id=4098");
    reject([&] { exportAt(1, first.digest); }, "expected digest");
    index.exec("UPDATE content_ids SET id=4097");
    std::ofstream(out / first.file) << "corrupt";
    reject([&] { exportAt(1); }, "Existing map differs");
    check(read(out / first.file) == "corrupt", "Never overwrite a conflicting file");
    std::ofstream(root / "project.tourproj") << "version=2\nguid=" << id(888) << "\n";
    reject([&] { exportAt(1); }, "Wrong project registry");
}
} // namespace

int main() {
    const auto dir = fs::temp_directory_path() / ("tour-level-cook-" + NewAttempt());
    try {
        check(fs::create_directory(dir), "Isolated fixture directory");
        exercise(dir);
        fs::remove_all(dir);
        std::cout << checks << " snapshot checks passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "After " << checks << " checks: " << e.what() << " in " << dir << "\n";
        return 1;
    }
}

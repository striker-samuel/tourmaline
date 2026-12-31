// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// --terrain cook (see terrain_cook.h): stb_image PNG loads + strict
// validation + packed Terrain blobs + meta blob with per-tile min/max.

#include "terrain_cook.h"
#include "ecotope_collections.h"
#include "terrain_channels.h"
#include "terrain_roads.h"
#include "world_height_bake.h"
#include <Engine/Asset/terrain_height_codec.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/WorldPartition/EcotopeTable.h>
#include <artifact_cache/assetdb.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include <Engine/Placement/spline_placement_asset.h>
#include <Engine/Renderer/ray_ground_bake.h>
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_occlusion.h>
#include <Engine/Rendergraph/terrain_rivers.h>
#include <Engine/Rendergraph/terrain_surfaces.h>

// The standalone exe owns the stb_image implementation; the PakLib
// build linked into the editor skips its own copy (editor_branding.cpp
// provides it — one definition per binary still holds).
#ifndef PAK_LIB_BUILD
#define STB_IMAGE_IMPLEMENTATION
#endif
#include <stb_image.h>

namespace terraincook {
namespace {

bool ReadFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

} // namespace

bool CookTerrainBlobs(const std::string& terrainDir,
                      tour::PakWriter& writer,
                      std::string& err,
                      const std::vector<const tour::WorldPage*>& scenes,
                      bool shuffleHeight,
                      int acceleration) {
    // terrain.meta (the engine text convention; the .meta never reaches the
    // runtime).
    std::string metaText;
    if (!ReadFile(terrainDir + "/terrain.meta", metaText)) {
        err = "terrain: cannot read " + terrainDir + "/terrain.meta";
        return false;
    }
    smvk::terrain::TerrainMeta meta;
    if (!smvk::terrain::ParseTerrainMetaText(metaText, meta, err)) {
        err = "terrain: " + err;
        return false;
    }
    const uint32_t nH = smvk::terrain::TilesPerAxis(meta);
    const uint32_t nS = smvk::terrain::BlocksPerAxis(meta);

    using tour::worldchannels::EcotopeTable;
    EcotopeTable ecotopes;
    RoadLayers roads;
    std::vector<EcotopeTable::Tile> paint(size_t(nS) * nS);
    try {
        auto bytes = EcotopeTable::Read(terrainDir);
        if (!bytes.empty()) {
            ecotopes = EcotopeTable::Decode(
                bytes, nS, smvk::terrain::kMaskTileRes, [&](unsigned i, auto tile) {
                    paint[i] = std::move(tile);
                });
        }
        roads = RoadLayers::Read(terrainDir, meta, ecotopes.rows.size());
        roads.ApplyAll(paint, bytes, nS, ecotopes);
        if (!bytes.empty()) {
            if (!writer.AddBlob(
                    tour::PakAssetKind::Terrain, EcotopeTable::Blob, std::move(bytes))) {
                err = "terrain: cannot store ecotope palette";
                return false;
            }
        }
    } catch (const std::exception& e) {
        err = std::string("terrain: ") + e.what();
        return false;
    }

    std::vector<float> tileMinMax(size_t(nH) * nH * 2);
    uint64_t raisedSamples = 0;
    auto pyramid = smvk::terrain::NewOcclusionAtlas();
    tour::ray_hulls::GroundBake rayGround(meta);
    size_t typedCount = 0, bytesSaved = 0;
    auto writeHeight = [&](const std::string& path, std::vector<uint8_t>&& pixels) {
        if (shuffleHeight && meta.heightR16 && writer.Compression() == smvk::PakCompression::Lz4) {
            std::vector<uint8_t> typed;
            if (tour::height_codec::Encode(pixels, typed, acceleration)) {
                const auto baseline =
                    smvk::CompressPakBlob(pixels, writer.Compression(), acceleration);
                if (typed.size() < baseline.first.size()) {
                    ++typedCount;
                    bytesSaved += baseline.first.size() - typed.size();
                    return writer.AddBlob(
                        tour::PakAssetKind::Terrain, path, std::move(typed), true);
                }
            }
        }
        return writer.AddBlob(tour::PakAssetKind::Terrain, path, std::move(pixels));
    };
    // H-tiles: 1024 RGBA8, RG16 height.
    for (uint32_t tz = 0; tz < nH; ++tz) {
        for (uint32_t tx = 0; tx < nH; ++tx) {
            const std::string path = terrainDir + "/" + smvk::terrain::HTileName(tx, tz) + ".png";
            int w = 0, h = 0, comp = 0;
            stbi_uc* px = stbi_load(path.c_str(), &w, &h, &comp, 4);
            if (!px) {
                err = "terrain: cannot decode " + path + " (" + stbi_failure_reason() + ")";
                return false;
            }
            struct Free {
                stbi_uc* p;
                ~Free() {
                    stbi_image_free(p);
                }
            } free{px};
            if (w != 1024 || h != 1024) {
                err = "terrain: " + path + " is " + std::to_string(w) + "x" + std::to_string(h) +
                      " (want 1024x1024)";
                return false;
            }
            const size_t bytes = size_t(w) * size_t(h) * 4;
            auto payload = CookHeights({px, bytes}, unsigned(w), meta.resolution);
            // Per-tile world-Y bounds (G-block AABBs at T2 read these).
            {
                float mn = 0, mx = 0;
                smvk::terrain::TileMinMax(payload, meta.hRes, meta.baseY, meta.range, mn, mx);
                tileMinMax[(size_t(tz) * nH + tx) * 2] = mn;
                tileMinMax[(size_t(tz) * nH + tx) * 2 + 1] = mx;
            }
            // A distinct derived occlusion layer: terrain remains authoritative
            // for rendering, collision and placement. Scene meshes must never
            // alter the original RG16 H-tile or its terrain/meta min/max.
            std::vector<uint8_t> shadowHeights = payload;
            raisedSamples += RasterPlacedHeight(meta, tx, tz, scenes, shadowHeights);
            // The runtime uses this acceleration structure only for a
            // 4096-wide atlas. All other worlds march the height atlas.
            if (nH * meta.hRes == 4096)
                smvk::terrain::AccumulateOcclusionTile(pyramid, shadowHeights, tx, tz, meta.hRes);
            PackHeightTexture(payload);
            PackHeightTexture(shadowHeights);
            // Real terrain only. The occlusion atlas also includes raised
            // object silhouettes that cast as separate ray instances.
            if (!rayGround.Height(tx, tz, payload)) {
                err = "terrain: invalid ray height tile " + path;
                return false;
            }
            if (!writeHeight("terrain/occlusion/" + smvk::terrain::HTileName(tx, tz),
                             std::move(shadowHeights))) {
                err = "terrain: occlusion tile AddBlob failed for " + path;
                return false;
            }
            if (!writeHeight(smvk::terrain::HTileBlobPath(tx, tz), std::move(payload))) {
                err = "terrain: AddBlob failed for " + path;
                return false;
            }
            std::cout << "Terrain H " << smvk::terrain::HTileName(tx, tz) << " ("
                      << meta.HeightBytes() << " B raw, Y "
                      << tileMinMax[(size_t(tz) * nH + tx) * 2] << ".."
                      << tileMinMax[(size_t(tz) * nH + tx) * 2 + 1] << ")\n";
        }
    }
    // The 4096-wide hierarchy includes seams across the full grid.
    smvk::terrain::FinishOcclusionAtlas(pyramid);
    if (!writer.AddBlob(tour::PakAssetKind::Terrain,
                        smvk::terrain::kOcclusionPyramidPath,
                        std::move(pyramid))) {
        err = "terrain: occlusion maximum-height pyramid AddBlob failed";
        return false;
    }
    if (shuffleHeight)
        std::cout << "[HeightPages] " << typedCount << " shuffled, " << bytesSaved
                  << " bytes saved over writer default\n";
    const auto root = std::filesystem::path(terrainDir);
    const auto definition = root / "world.effects";
    if (std::filesystem::exists(definition)) {
        try {
            std::map<std::string, std::filesystem::path> registry;
            if (std::filesystem::exists(root / "effects")) {
                for (const auto& entry :
                     std::filesystem::recursive_directory_iterator(root / "effects")) {
                    if (entry.path().extension() != ".procedural" || !entry.is_regular_file())
                        continue;
                    std::string id, error;
                    if (!smvk::cache::ReadAssetMeta(entry.path().generic_string(), id, error) ||
                        id.empty())
                        throw std::runtime_error(
                            "missing asset identity: " + entry.path().string() + " " + error);
                    if (!registry.emplace(id, entry.path()).second)
                        throw std::runtime_error("duplicate procedural asset " + id);
                }
            }
            auto data = tour::WorldEffects::Encode(
                nlohmann::json::parse(std::ifstream(definition)), [&](const std::string& id) {
                    if (!registry.contains(id))
                        throw std::runtime_error("unresolved procedural asset " + id);
                    return tour::ProceduralGraph::Load(registry.at(id));
                });
            if (!writer.AddBlob(
                    tour::PakAssetKind::Terrain, tour::WorldEffects::Blob, std::move(data)))
                throw std::runtime_error("cannot add effects blob");
        } catch (const std::exception& e) {
            err = std::string("world.effects: ") + e.what();
            return false;
        }
    }
    EcotopeCollections collections;
    std::string rules;
    const auto rulesPath = terrainDir + "/ecotopes.placement";
    if (std::filesystem::exists(rulesPath)) {
        if (!ReadFile(rulesPath, rules)) {
            err = "terrain: cannot read " + rulesPath;
            return false;
        }
        collections.tiles.resize(size_t(nS) * nS);
    }
    std::vector<std::vector<uint8_t>> green;
    if (rules.find("canopyEdgeMix") != std::string::npos)
        green.resize(paint.size());
    // Full-size source RGBA8 masks, independently filtered at cook time.
    for (uint32_t tz = 0; tz < nS; ++tz) {
        for (uint32_t tx = 0; tx < nS; ++tx) {
            const std::string path = terrainDir + "/" + smvk::terrain::STileName(tx, tz) + ".png";
            int w = 0, h = 0, comp = 0;
            stbi_uc* px = stbi_load(path.c_str(), &w, &h, &comp, 4);
            if (!px) {
                err = "terrain: cannot decode " + path + " (" + stbi_failure_reason() + ")";
                return false;
            }
            struct Free {
                stbi_uc* p;
                ~Free() {
                    stbi_image_free(p);
                }
            } free{px};
            if (w != smvk::terrain::kMaskTileRes || h != smvk::terrain::kMaskTileRes) {
                err = "terrain: " + path + " is " + std::to_string(w) + "x" + std::to_string(h) +
                      " (want 256x256)";
                return false;
            }
            const size_t bytes = size_t(w) * size_t(h) * 4;
            // Resolve the IDs before any filtering. IDs are categorical.
            const auto tile = tz * nS + tx;
            if (!collections.tiles.empty())
                collections.tiles[tile].rows = ContributingRows({px, bytes}, paint[tile], ecotopes);
            ecotopes.Apply({px, bytes}, paint[tile]);
            roads.ApplyDensity(tile, {px, bytes});
            if (!green.empty() && !paint[tile].empty())
                green[tile] = CanopyMixtures::Green({px, bytes});
            auto payload = CookMasks({px, bytes}, unsigned(w), meta.resolution);
            if (!rayGround.Mask(tx, tz, payload)) {
                err = "terrain: invalid ray coverage tile " + path;
                return false;
            }
            if (!writer.AddBlob(tour::PakAssetKind::Terrain,
                                smvk::terrain::STileBlobPath(tx, tz),
                                std::move(payload))) {
                err = "terrain: AddBlob failed for " + path;
                return false;
            }
        }
    }
    if (!collections.tiles.empty()) {
        try {
            BuildEcotopeCollections(
                collections, rules, meta, ecotopes.rows.size(), scenes, paint, {}, nullptr, green);
            if (!writer.AddBlob(
                    tour::PakAssetKind::Terrain, EcotopeCollections::Blob, collections.Encode()))
                throw std::runtime_error("cannot write collections");
            std::cout << "Ecotope collections: " << collections.rules.size() << " rules, "
                      << collections.tiles.size() << " tiles, " << collections.assets.size()
                      << " shared assets\n";
        } catch (const std::exception& e) {
            err = rulesPath + ": " + e.what();
            return false;
        }
    }
    std::cout << "Terrain occlusion: " << raisedSamples
              << " raised texel write(s) from placed static meshes\n";
    std::cout << "Terrain S: " << (nS * nS) << " mask tiles\n";
    std::vector<uint8_t> surfaces;
    try {
        if (!tour::terrain_surfaces::Read(terrainDir, surfaces))
            throw std::runtime_error("Invalid surfaces.bin");
        roads.Compose(surfaces);
    } catch (const std::exception& e) {
        err = std::string("terrain: ") + e.what();
        return false;
    }
    if (!surfaces.empty() && !writer.AddBlob(tour::PakAssetKind::Terrain,
                                             tour::terrain_surfaces::Blob,
                                             std::move(surfaces))) {
        err = "terrain: failed to load or write " + terrainDir + "/surfaces.bin";
        return false;
    }
    tour::WaterSettings water;
    std::vector<uint8_t> rivers;
    if (!tour::terrain_rivers::Read(terrainDir, water, rivers) ||
        (!rivers.empty() && !writer.AddBlob(tour::PakAssetKind::Terrain,
                                            tour::terrain_rivers::Blob,
                                            std::move(rivers)))) {
        err = "terrain: failed to load or write " + terrainDir + "/rivers.bin";
        return false;
    }
    std::shared_ptr<const tour::SplinePlacementAsset> spline;
    std::vector<uint8_t> placement;
    if (!tour::SplinePlacementAsset::Read(terrainDir, spline, placement) ||
        (spline && !writer.AddBlob(tour::PakAssetKind::Terrain,
                                   tour::SplinePlacementAsset::Blob,
                                   std::move(placement)))) {
        err = "terrain: failed to load or write " + terrainDir + "/spline.placement";
        return false;
    }
    // Keep these positions and indices directly addressable in mapped
    // terrain-only and mixed packages alike.
    std::vector<uint8_t> ground;
    if (!rayGround.Finish(ground) ||
        !writer.AddBlob(
            tour::PakAssetKind::Terrain, tour::ray_hulls::GroundPath, std::move(ground), true)) {
        err = "terrain: unable to bake ray ground";
        return false;
    }
    // Meta blob (runtime form).
    {
        std::vector<uint8_t> metaBlob;
        smvk::terrain::SerializeTerrainMeta(meta, tileMinMax.data(), metaBlob);
        if (!writer.AddBlob(tour::PakAssetKind::Terrain,
                            smvk::terrain::kTerrainMetaBlobPath,
                            std::move(metaBlob))) {
            err = "terrain: AddBlob failed for terrain/meta";
            return false;
        }
    }
    return true;
}

} // namespace terraincook

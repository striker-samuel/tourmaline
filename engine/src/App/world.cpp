// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/App/world.h>
#include <Engine/Asset/terrain_height_codec.h>
#include <Engine/Utils/simd.h>
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <Engine/WorldPartition/EcotopeTable.h>

#include <cassert>
#include <iostream>
#include <stdexcept>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <tuple>
#include <unordered_map>

#include <Engine/App/scene_page_streamer.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/Placement/baked_placement_pak.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Placement/spline_placement_asset.h>
#include <Engine/Renderer/geometry_streamer.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Renderer/ray_ground_grid.h>
#include <Engine/Renderer/renderview.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_occlusion.h>
#include <Engine/Rendergraph/terrain_rivers.h>
#include <Engine/Rendergraph/terrain_surfaces.h>
#include <Engine/Scene/scene.h>
#include <cstdio>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/matrix_decompose.hpp>

namespace tour {
// (migration compat) the impl still spells the RHI/engine smvk
// types unqualified; qualify as call sites migrate, then drop this.
using namespace ::smvk;

void World::OwnGameAssets(std::unique_ptr<WorldAssetService> service) {
    if (gameAssets_) {
        ClearGameMeshBindings();
        gameAssets_.reset();
    }
    gameAssets_ = std::move(service);
}

app::MeshHandle World::LoadMesh(uint64_t catalogKey, std::string& error) {
    if (!gameAssets_) {
        error = "World has no attached AssetManager";
        return {};
    }
    return gameAssets_->LoadMesh(catalogKey, error);
}

bool World::UnloadMesh(app::MeshHandle mesh) {
    return gameAssets_ && gameAssets_->UnloadMesh(mesh);
}

app::LutHandle World::LoadLut(uint64_t catalogKey, std::string& error) {
    if (!gameAssets_) {
        error = "World has no attached catalog asset service";
        return {};
    }
    return gameAssets_->LoadLut(catalogKey, error);
}

bool World::SetLut(app::LutHandle lut) {
    return gameAssets_ && gameAssets_->SetLut(lut);
}

bool World::UnloadLut(app::LutHandle lut) {
    return gameAssets_ && gameAssets_->UnloadLut(lut);
}

bool World::NodeRef::SetMesh(app::MeshHandle mesh) const {
    // Validate the generation and loaded resource before touching the
    // existing binding. A missing or parked mesh leaves it untouched.
    if (!owner_.IsGameNode(handle_) || !owner_.gameAssets_ || !owner_.gameAssets_->MeshValid(mesh))
        return false;
    const uint32_t worldMesh = owner_.gameAssets_->MeshWorldIndex(mesh);
    if (worldMesh == UINT32_MAX)
        return false;
    if (!tour::SetMesh(owner_.m_hierarchy, ::tour::NodeHandleSlot(handle_), worldMesh))
        return false;
    owner_.gameMeshBindings_[handle_] = mesh.value;
    owner_.RefreshRuntimeSceneCaches();
    return true;
}

bool World::NodeRef::RemoveMesh() const {
    if (!owner_.IsGameNode(handle_))
        return false;
    const bool removed = tour::RemoveMesh(owner_.m_hierarchy, ::tour::NodeHandleSlot(handle_));
    owner_.gameMeshBindings_.erase(handle_);
    if (removed)
        owner_.RefreshRuntimeSceneCaches();
    return removed;
}

// WorldPage ctor lives here so the App module owns the WorldPage lifecycle
// (its Scene + resource pools). The mesh upload/destroy methods and the
// destructor stay in mesh.cpp; this constructor just wires the resource
// context and the back-pointer to the owning World.
WorldPage::WorldPage(ResourceManager* ctx) : ctx_(ctx) {}

// ---------------------------------------------------------------------------
// World
// ---------------------------------------------------------------------------

WorldPage& World::LoadPage(ResourceManager& ctx) {
    auto cluster = std::make_unique<WorldPage>(&ctx);
    WorldPage& ref = *cluster;
    RegisterPage(std::move(cluster));
    return ref;
}

bool World::StreamPages(glm::vec3 cameraPos, glm::vec3 viewDir) {
    if (!pageStreamer)
        return false;
    return pageStreamer->Tick(cameraPos, viewDir);
}

WorldPage& World::LoadPageFromPak(ResourceManager& ctx,
                                  const PakReader& reader,
                                  uint32_t sceneIndex,
                                  ::tour::TextureStreamer* streamer,
                                  std::shared_ptr<const tour::PakImage> imagePin,
                                  const ExternalTextureResolver* externalTexture) {
    // A missing heightfield is valid. A declared but unreadable one is a
    // load failure. Do not register a page from a failed load.
    std::string terrErr;
    if (!terrainSource.hasTerrain && !LoadTerrainFromPak(reader, terrErr, imagePin))
        throw std::runtime_error("Invalid terrain: " + terrErr);
    std::string err;
    auto cluster = DeserializeCluster(ctx,
                                      reader,
                                      &err,
                                      sceneIndex,
                                      streamer,
                                      imagePin,
                                      externalTexture,
                                      m_hierarchy.nodeSlotBudget);
    if (!cluster)
        throw std::runtime_error("LoadPageFromPak failed: " + err);
    WorldPage& ref = *cluster;
    RegisterPage(std::move(cluster));
    return ref;
}

void World::LoadBakedPlacements(const PakReader& reader) {
    for (const PakTocEntry* e : reader.BlobsOfKind(PakAssetKind::BakedPlacement)) {
        // e->path = "<stem>.baked_placement_cooked"; the .geometry family is
        // the sibling "<stem>.geometry" (the ref's identity, for diagnostics).
        std::string family = e->path;
        const std::string suffix = ".baked_placement_cooked";
        if (family.size() >= suffix.size() &&
            family.compare(family.size() - suffix.size(), suffix.size(), suffix) == 0)
            family = family.substr(0, family.size() - suffix.size()) + ".geometry";
        try {
            const auto bytes = reader.Payload(*e);
            tour::BakedPlacementCooked cooked;
            if (!tour::DeserializeBakedPlacementCooked(bytes.data(), bytes.size(), cooked))
                continue;
            tour::BakedPlacementRef ref;
            ref.familyPath = std::move(family);
            bakedPlacementRefs.push_back(std::move(ref));
            bakedPlacementCooked.push_back(std::move(cooked));
        } catch (...) {
            continue;
        }
    }
    if (!bakedPlacementCooked.empty()) {
        size_t points = 0;
        for (const auto& c : bakedPlacementCooked)
            for (const auto& t : c.tiles)
                points += t.instances.size();
        std::cerr << "[World] baked placements: " << bakedPlacementCooked.size() << " cloud(s), "
                  << points << " instances\n";
    }
}

void WorldEffects::BindTerrain(smvk::terrain::TerrainMeta& meta,
                               worldchannels::WorldChannels& channels) {
    ecotopes.ApplyMaterials(meta.palette);
    if (wind && !worldchannels::WindChannel::Install(
                    channels, meta.originX, meta.originZ, meta.worldSize, std::move(*wind)))
        throw std::runtime_error("invalid world wind channel");
    if (cloud && !worldchannels::CloudCoverChannel::Install(
                     channels, meta.originX, meta.originZ, meta.worldSize, std::move(*cloud)))
        throw std::runtime_error("invalid world cloud channel");
    if (weather && !channels.Register(std::make_unique<worldchannels::WeatherChannel>(
                       channels.World(),
                       meta.worldSize,
                       smvk::terrain::BlocksPerAxis(meta) * smvk::terrain::kMaskTileRes,
                       *weather)))
        throw std::runtime_error("invalid world weather channel");
    // The installed channels now own the decoded grids.
    wind.reset();
    cloud.reset();
}

bool InspectCanopyPoint(const TerrainSource& source, glm::vec2 point, CanopyInspection& out) {
    out = {};
    const auto& field = source.hfield;
    const auto& meta = field.meta;
    const auto& collections = source.ecotopeCollections;
    const float size = CanopyConfig::TileSize(meta);
    const glm::vec2 origin(meta.originX, meta.originZ);
    if (!collections || collections->canopy.empty() || !field.valid() || !(size > 0) ||
        !glm::all(glm::greaterThanEqual(point, origin)) ||
        !glm::all(glm::lessThan(point, origin + float(meta.worldSize))))
        return false;
    const auto tile = glm::ivec2(glm::floor(point / size));
    const WorldMaskGrid masks{&source.masks,
                              smvk::terrain::BlocksPerAxis(meta),
                              smvk::terrain::kMaskTileRes,
                              source.maskPages,
                              meta.resolution,
                              collections};
    WorldTileData data;
    const auto halo = WorldTileHaloMeters(0, meta.hTileSize / float(meta.hRes));
    if (!BuildWorldTileDomain(
            field, masks, size, tile.x, tile.y, halo, data, CanopyConfig::Stride(meta)))
        return false;
    constexpr auto side = CanopyConfig::Side;
    const auto uv = (point - data.domain.extentMin) / size;
    const auto cell = glm::uvec2(glm::clamp(uv * float(side), 0.f, float(side - 1)));
    out.tile = {tile.x, 0, tile.y};
    out.cell = cell.y * side + cell.x;
    out.speciesCount = uint32_t(collections->canopy.size());
    return InspectCanopyCell(data, out.tile, out.speciesCount, out.cell, out.candidate);
}

std::optional<glm::vec4> TerrainSource::SamplePalette(worldchannels::PaletteBank bank,
                                                      float x,
                                                      float z) const {
    const auto& meta = hfield.meta;
    if (!hasTerrain || !meta.palette.Enabled(bank) ||
        !(x >= meta.originX && x < meta.originX + meta.worldSize && z >= meta.originZ &&
          z < meta.originZ + meta.worldSize))
        return std::nullopt;
    const auto axis = smvk::terrain::BlocksPerAxis(meta);
    if (!axis || masks.size() != size_t(axis) * axis)
        return std::nullopt;
    const smvk::terrain::MaskSet grid{&masks, axis, smvk::terrain::kMaskTileRes, maskPages};
    const auto paint = smvk::terrain::SampleMaskBytes(grid, meta, meta.worldSize, x, z);
    return meta.palette.Blend(bank, meta.palette.Weights(paint.r / 255.f, paint.b / 255.f));
}

std::optional<float> TerrainSource::WaterLevel(std::optional<float> overrideLevel) const {
    if (overrideLevel || !effects)
        return overrideLevel;
    return effects->water;
}

bool World::LoadTerrainFromPak(const PakReader& reader,
                               std::string& err,
                               std::shared_ptr<const PakImage> imagePin) {
    terrainSource = TerrainSource{};
    auto blobs = reader.BlobsOfKind(PakAssetKind::Terrain);
    if (blobs.empty())
        return true; // no terrain: not an error (old paks, mesh paks)
    const PakTocEntry* metaBlob = nullptr;
    for (const PakTocEntry* e : blobs) {
        if (e->path == terrain::kTerrainMetaBlobPath) {
            metaBlob = e;
            break;
        }
    }
    if (!metaBlob) {
        err = "Terrain blobs present but terrain/meta missing";
        return false;
    }
    terrain::TerrainMeta meta;
    std::vector<float> tileMinMax;
    if (!terrain::ParseTerrainMetaBlob(reader.Payload(*metaBlob), meta, tileMinMax)) {
        err = "terrain/meta malformed";
        return false;
    }
    // World-size-driven grids (the old fixed 4x4 H / 16x16 S layout is gone).
    const uint32_t nH = terrain::TilesPerAxis(meta);
    const uint32_t nS = terrain::BlocksPerAxis(meta);
    // Legacy paks have 273 rows; newer paks add 16 shadow-height
    // rows + one max hierarchy. Validate required paths below, and
    // require either all optional occlusion rows or none.
    const auto* surfaces = reader.Find(PakAssetKind::Terrain, terrain_surfaces::Blob);
    if (surfaces) {
        auto bytes = reader.Payload(*surfaces);
        if (!terrain_surfaces::Valid(bytes)) {
            err = "terrain/surfaces malformed";
            return false;
        }
        terrainSource.surfaceMaps.assign(bytes.begin(), bytes.end());
    }
    const auto* rivers = reader.Find(PakAssetKind::Terrain, terrain_rivers::Blob);
    if (rivers && !terrain_rivers::Decode(reader.Payload(*rivers), terrainSource.water)) {
        err = "terrain/rivers malformed";
        return false;
    }
    const auto* spline = reader.Find(PakAssetKind::Terrain, SplinePlacementAsset::Blob);
    if (spline &&
        !SplinePlacementAsset::Decode(reader.Payload(*spline), terrainSource.splinePlacement)) {
        err = "terrain/spline malformed";
        return false;
    }
    // Keep biome identities for inspection. Sampling still uses the resolved masks.
    using Collections = worldchannels::EcotopeCollections;
    const auto* palette = reader.Find(PakAssetKind::Terrain, worldchannels::EcotopeTable::Blob);
    if (palette) {
        try {
            terrainSource.ecotopes = terrainSource.ecotopePaint.Load(
                reader.Payload(*palette),
                nS,
                terrain::kMaskTileRes,
                imagePin && imagePin->data() == reader.ImageData() ? imagePin : nullptr);
        } catch (const std::exception& e) {
            err = std::string("terrain/ecotopes: ") + e.what();
            return false;
        }
    }
    const auto* collections = reader.Find(PakAssetKind::Terrain, Collections::Blob);
    if (collections) {
        try {
            auto c = std::make_shared<Collections>(
                Collections::Decode(reader.Payload(*collections), size_t(nS) * nS));
            // Catalog rows describe whole files. Keep the subresource URI as
            // well so two primitives of one registered model remain distinct.
            if (const auto* ids = reader.Find(PakAssetKind::Identity, kPakAssetIdsPath)) {
                std::vector<PakAssetIdRow> rows;
                if (!ParseAssetIdsBlob(reader.Payload(*ids), rows, err))
                    return false;
                std::unordered_map<std::string, uint64_t> meshes, textures;
                for (const auto& row : rows) {
                    if (row.kind == uint8_t(PakAssetKind::Mesh))
                        meshes.emplace(row.path, row.id);
                    if (row.kind == uint8_t(PakAssetKind::Texture))
                        textures.emplace(row.path, row.id);
                }
                for (auto& a : c->assets) {
                    if (a.kind == Collections::Kind::Material)
                        continue;
                    const auto& map = a.kind == Collections::Kind::Texture ? textures : meshes;
                    if (auto it = map.find(a.uri.substr(0, a.uri.find('#'))); it != map.end())
                        a.registryId = it->second;
                }
            }
            terrainSource.ecotopeCollections = std::move(c);
        } catch (const std::exception& e) {
            err = e.what();
            return false;
        }
    }
    const auto* effects = reader.Find(PakAssetKind::Terrain, WorldEffects::Blob);
    if (effects) {
        try {
            auto fx =
                std::make_shared<WorldEffects>(WorldEffects::Decode(reader.Payload(*effects)));
            if (!channels)
                channels = std::make_unique<worldchannels::WorldChannels>(1);
            fx->BindTerrain(meta, *channels);
            terrainSource.effects = std::move(fx);
        } catch (const std::exception& e) {
            err = std::string("world.effects: ") + e.what();
            return false;
        }
    }
    const auto* groundPage = reader.Find(PakAssetKind::Terrain, ray_hulls::GroundPath);
    if (groundPage) {
        if (groundPage->flags || groundPage->size > ray_hulls::MaxGroundBytes) {
            err = "invalid terrain/rt/ground page";
            return false;
        }
        auto& page = terrainSource.rayGround;
        if (imagePin && imagePin->data() == reader.ImageData())
            page = ray_hulls::GroundPage::Open(
                reader.Payload(*groundPage), imagePin, groundPage->contentCrc);
        else
            page = ray_hulls::GroundPage::Own(reader.PayloadCopyUncached(*groundPage),
                                              groundPage->contentCrc);
        if (!page || page->mesh().header.quads != ray_hulls::GroundQuads(meta)) {
            err = "terrain/rt/ground mismatch";
            return false;
        }
    }
    const size_t legacy = (groundPage ? 1 : 0) + (effects ? 1 : 0) + 1 + size_t(nH) * nH +
                          size_t(nS) * nS + (surfaces ? 1 : 0) + (rivers ? 1 : 0) +
                          (spline ? 1 : 0) + (palette ? 1 : 0) + (collections ? 1 : 0);
    const size_t occlusion = size_t(nH) * nH + 1;
    if (blobs.size() != legacy && blobs.size() != legacy + occlusion) {
        err = "Terrain blob count mismatch (expected legacy or occlusion layout)";
        return false;
    }
    const bool hasOcclusion = blobs.size() == legacy + occlusion;
    if (hasOcclusion) {
        const auto* entry = reader.Find(PakAssetKind::Terrain, terrain::kOcclusionPyramidPath);
        if (!entry || reader.Payload(*entry).size() != size_t(terrain::kOcclusionAtlasWidth) *
                                                           terrain::kOcclusionAtlasHeight * 2) {
            err = "missing or malformed terrain/occlusion/max_pyramid";
            return false;
        }
        const auto data = reader.Payload(*entry);
        terrainSource.occlusionPyramid.assign(data.begin(), data.end());
    }
    terrain::TerrainHField hf;
    hf.meta = meta;
    hf.tiles.resize(size_t(nH) * size_t(nH));
    constexpr size_t MiB = 1024 * 1024;
    const size_t heightBytes = meta.HeightBytes();
    const size_t maskBytes = meta.resolution.MaskBytes(terrain::kMaskTileRes);
    // A height page always enters the cache as ordinary interleaved pixels.
    // The uncached fetch verifies SMPA's stored CRC before any typed decode.
    auto readHeight = [heightBytes, r16 = meta.heightR16](const PakReader& pak,
                                                          const std::string& path) {
        const auto* entry = pak.Find(PakAssetKind::Terrain, path);
        if (!entry || (!entry->flags && entry->size > heightBytes))
            throw std::runtime_error("missing or malformed " + path);
        auto bytes = pak.PayloadCopyUncached(*entry);
        if (bytes.size() == heightBytes)
            return bytes;
        std::vector<uint8_t> pixels;
        if (!r16 || entry->flags || !height_codec::Decode(bytes, heightBytes, pixels))
            throw std::runtime_error("invalid height page " + path);
        return pixels;
    };
    // The host has already mapped this exact image. Use the same positional
    // uncached page reader as the pak pager without reopening a mutable path.
    if (imagePin && imagePin->data() == reader.ImageData() && heightBytes <= 16 * MiB) {
        auto opened = PakReader::Open({imagePin->data(), imagePin->size()}, err);
        if (!opened)
            return false;
        auto source = std::make_shared<PakReader>(std::move(*opened));
        auto pages = [&](uint32_t n, size_t bytes, size_t budget, auto name, bool height = true) {
            return std::make_shared<TerrainTileCache>(
                size_t(n) * n,
                bytes,
                budget,
                [source, imagePin, n, name, readHeight, height](size_t i) {
                    const auto path = name(uint32_t(i % n), uint32_t(i / n));
                    if (height)
                        return readHeight(*source, path);
                    const auto* e = source->Find(PakAssetKind::Terrain, path);
                    if (!e)
                        throw std::runtime_error("missing " + path);
                    return source->PayloadCopyUncached(*e);
                });
        };
        hf.pages = pages(nH, heightBytes, 32 * MiB, terrain::HTileBlobPath);
        auto masks = pages(nS, maskBytes, 16 * MiB, terrain::STileBlobPath, false);
        if (hasOcclusion)
            terrainSource.shadowPages =
                pages(nH, heightBytes, 16 * MiB, [](uint32_t x, uint32_t z) {
                    return "terrain/occlusion/" + terrain::HTileName(x, z);
                });
        // Preserve the loader's malformed-page rejection. Never retain all
        // decompressed pages just to check the contract.
        try {
            bool distinctShadow = false;
            for (size_t i = 0; i < hf.tiles.size(); ++i) {
                const auto ground = hf.pages->Read(i);
                if (hasOcclusion && *terrainSource.shadowPages->Read(i) != *ground)
                    distinctShadow = true;
            }
            if (!distinctShadow)
                terrainSource.shadowPages.reset();
            for (size_t i = 0; i < size_t(nS) * nS; ++i)
                masks->Read(i);
        } catch (const std::exception& e) {
            err = e.what();
            return false;
        }
        terrainSource.hfield = std::move(hf);
        terrainSource.masks.resize(size_t(nS) * nS);
        terrainSource.maskPages = std::move(masks);
        terrainSource.hasTerrain = true;
        std::fprintf(stderr,
                     "[World] paged terrain: %u heights, %u masks, cache limits 32/16/16 MiB "
                     "(height/mask/shadow)\n",
                     nH * nH,
                     nS * nS);
        return true;
    }
    for (uint32_t tz = 0; tz < nH; ++tz) {
        for (uint32_t tx = 0; tx < nH; ++tx) {
            const size_t index = size_t(tz) * size_t(nH) + size_t(tx);
            try {
                auto& dst = hf.tiles[index];
                dst = readHeight(reader, terrain::HTileBlobPath(tx, tz));
                if (hasOcclusion) {
                    auto shadow =
                        readHeight(reader, "terrain/occlusion/" + terrain::HTileName(tx, tz));
                    if (shadow != dst) {
                        auto& tiles = terrainSource.occlusionTiles;
                        if (tiles.empty())
                            tiles.resize(hf.tiles.size());
                        tiles[index] = std::move(shadow);
                    }
                }
            } catch (const std::exception& e) {
                err = e.what();
                return false;
            }
        }
    }
    if (!hf.valid()) {
        err = "harvested H-field invalid";
        return false;
    }
    std::vector<std::vector<uint8_t>> masks(size_t(nS) * size_t(nS));
    for (uint32_t tz = 0; tz < nS; ++tz) {
        for (uint32_t tx = 0; tx < nS; ++tx) {
            const PakTocEntry* found =
                reader.Find(PakAssetKind::Terrain, terrain::STileBlobPath(tx, tz));
            if (!found) {
                err = "missing " + terrain::STileBlobPath(tx, tz);
                return false;
            }
            const auto bytes = reader.Payload(*found);
            if (bytes.size() != maskBytes) {
                err = terrain::STileBlobPath(tx, tz) + " bad size";
                return false;
            }
            masks[size_t(tz) * size_t(nS) + size_t(tx)].assign(bytes.begin(), bytes.end());
        }
    }
    terrainSource.hfield = std::move(hf);
    terrainSource.masks = std::move(masks);
    terrainSource.hasTerrain = true;
    std::cerr << "[World] terrain harvested: " << (nH * nH) << " H + " << (nS * nS) << " S tiles\n";
    return true;
}

WorldPage& World::EnsureDynamicPage(ResourceManager* ctx) {
    for (auto& c : pages)
        if (c && c->isDynamic)
            return *c;
    auto cluster = std::make_unique<WorldPage>(ctx);
    cluster->isDynamic = true;
    WorldPage& ref = *cluster;
    RegisterPage(std::move(cluster));
    return ref;
}

::tour::NodeId World::CreateDecalAt(const glm::mat4& frame, ::tour::SceneDecal def) {
    WorldPage& dyn = EnsureDynamicPage(nullptr);

    // Durable home: a root node in the DYNAMIC CLUSTER's own scene.
    // ResolveAndFixup folds cluster scenes into the merged world, so
    // this node (and its decal link) re-enters every rebuild — the
    // runtime entity survives pak-cluster unloads exactly like cooked
    // content.
    const int cnode = addNode(dyn.m_hierarchy, -1, 0);
    if (cnode < 0)
        return UINT32_MAX;
    (void)tour::SetLocalTransform(
        dyn.m_hierarchy, ::tour::MakeNodeHandle(dyn.m_hierarchy, uint32_t(cnode)), frame);
    dyn.m_hierarchy.globalTransform[size_t(cnode)] = frame;
    if (!def.name.empty()) {
        const uint32_t cnameId = uint32_t(dyn.m_hierarchy.nodeNames.size());
        dyn.m_hierarchy.nodeNames.push_back(def.name);
        SetNodeNameIndex(dyn.m_hierarchy, uint32_t(cnode), cnameId);
    }
    const WorldPageDecalHandle handle = dyn.CreateDecal(std::move(def));
    if (!handle.valid())
        return UINT32_MAX;
    // WorldPage-local pool index — the resolve remap rewrites it to a
    // world decalLocations index (same as cooked links).
    SetDecal(dyn.m_hierarchy, uint32_t(cnode), handle.index());

    // Merged-scene mirror for IMMEDIATE visibility (no resolve ran):
    // same frame + name, linked to the same pool entry through a
    // pushed decalLocations row. The mirror (and this row) die at the
    // next resolve — the cluster-scene original above folds back in.
    const int mnode = addNode(m_hierarchy, -1, 0);
    if (mnode < 0)
        return UINT32_MAX;
    (void)tour::SetLocalTransform(
        m_hierarchy, ::tour::MakeNodeHandle(m_hierarchy, uint32_t(mnode)), frame);
    m_hierarchy.globalTransform[size_t(mnode)] = frame;
    {
        const uint32_t cnameIdx = GetNodeNameIndex(dyn.m_hierarchy, uint32_t(cnode));
        if (cnameIdx != 0xFFFFFFFFu) {
            const uint32_t nameId = uint32_t(m_hierarchy.nodeNames.size());
            m_hierarchy.nodeNames.push_back(dyn.m_hierarchy.nodeNames[cnameIdx]);
            SetNodeNameIndex(m_hierarchy, uint32_t(mnode), nameId);
        }
    }
    const uint32_t worldDecalIdx = uint32_t(decalLocations.size());
    decalLocations.push_back({&dyn, handle});
    SetDecal(m_hierarchy, uint32_t(mnode), worldDecalIdx);
    ::tour::markAsChanged(m_hierarchy, mnode);
    return uint32_t(mnode);
}

// ---- runtime audio-source entities (the gameplay-handle surface)

AudioSourceHandle World::SpawnAudioSource(const glm::mat4& localFrame,
                                          ::tour::NodeId parent,
                                          const ::tour::SceneAudioSource& def) {
    if (parent != UINT32_MAX)
        return {};
    WorldPage& dyn = EnsureDynamicPage(nullptr);
    // The durable root lives in the dynamic page and survives resolves.
    const int cnode = addNode(dyn.m_hierarchy, -1, 0);
    if (cnode < 0)
        return {};
    (void)tour::SetLocalTransform(
        dyn.m_hierarchy, ::tour::MakeNodeHandle(dyn.m_hierarchy, uint32_t(cnode)), localFrame);
    dyn.m_hierarchy.globalTransform[size_t(cnode)] = localFrame;
    SetAudioSource(dyn.m_hierarchy, ::tour::NodeId(cnode), def);
    // Merged-scene mirror for immediate visibility (dies at the
    // next resolve; the durable row above folds back in).
    const int mnode = addNode(m_hierarchy, -1, 0);
    ::tour::NodeId merged = UINT32_MAX;
    if (mnode >= 0) {
        (void)tour::SetLocalTransform(
            m_hierarchy, ::tour::MakeNodeHandle(m_hierarchy, uint32_t(mnode)), localFrame);
        m_hierarchy.globalTransform[size_t(mnode)] = localFrame;
        SetAudioSource(m_hierarchy, ::tour::NodeId(mnode), def);
        ::tour::markAsChanged(m_hierarchy, mnode);
        merged = ::tour::NodeId(mnode);
    }
    // The registry slot (generation 1 on a fresh slot; a reused
    // slot mints its bumped generation — the stale-handle
    // guarantee, see entity_handle.h).
    uint32_t index;
    uint32_t generation;
    if (!audioEntityFree.empty()) {
        index = audioEntityFree.back();
        audioEntityFree.pop_back();
        generation = audioEntities[index].generation;
    } else {
        index = uint32_t(audioEntities.size());
        audioEntities.emplace_back();
        generation = audioEntities.back().generation;
    }
    AudioSourceEntity& e = audioEntities[index];
    e.alive = true;
    e.owner = &dyn;
    e.clusterNode = ::tour::NodeId(cnode);
    e.mergedNode = merged;
    return MakeEntityHandle<AudioSourceTag>(index, generation);
}

bool World::DestroyAudioSource(AudioSourceHandle handle) {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    if (idx >= audioEntities.size())
        return false;
    AudioSourceEntity& e = audioEntities[idx];
    if (!e.alive || e.generation != handle.Generation())
        return false;
    // Drop the rows (durable + the current mirror) + retire the
    // nodes. The audio manager's voices stop on its NEXT update
    // (IsAudioSourceAlive fails); nothing here reaches the mixer.
    if (e.owner) {
        RemoveAudioSource(e.owner->m_hierarchy, e.clusterNode);
        ::tour::RetireNodeSlot(e.owner->m_hierarchy, e.clusterNode);
    }
    if (e.mergedNode != UINT32_MAX && e.mergedNode < m_hierarchy.hierarchy.size()) {
        RemoveAudioSource(m_hierarchy, e.mergedNode);
        ::tour::RetireNodeSlot(m_hierarchy, e.mergedNode);
    }
    // The generation bump: every stale copy of this handle fails
    // validation forever; a wrapped generation retires the slot.
    e.alive = false;
    e.owner = nullptr;
    if (e.generation != UINT32_MAX) {
        ++e.generation;
        if (e.generation != 0)
            audioEntityFree.push_back(idx);
        // (a wrap to 0 keeps the slot retired — never reused)
    }
    return true;
}

bool World::IsAudioSourceAlive(AudioSourceHandle handle) const {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    if (idx >= audioEntities.size())
        return false;
    const AudioSourceEntity& e = audioEntities[idx];
    return e.alive && e.generation == handle.Generation();
}

::tour::NodeId World::AudioSourceNode(AudioSourceHandle handle) const {
    if (!handle)
        return UINT32_MAX;
    const uint32_t idx = handle.Index();
    if (idx >= audioEntities.size())
        return UINT32_MAX;
    const AudioSourceEntity& e = audioEntities[idx];
    if (!e.alive || e.generation != handle.Generation())
        return UINT32_MAX;
    return e.mergedNode;
}

// ---- runtime mesh entities + the animator component ---------------

namespace {
// The world-level index a (cluster, pool-handle) pair resolves
// through the CURRENT location tables (rebuilt per resolve —
// look it up fresh every use, never cache it).
uint32_t WorldIndexOfMesh(const std::vector<World::MeshLocation>& locations,
                          const WorldPage* cluster,
                          WorldPageStaticMeshHandle handle) {
    for (uint32_t i = 0; i < locations.size(); ++i)
        if (locations[i].cluster == cluster && locations[i].handle == handle)
            return i;
    return UINT32_MAX;
}
uint32_t WorldIndexOfMaterial(const std::vector<World::MaterialLocation>& locations,
                              const WorldPage* cluster,
                              WorldPageMaterialHandle handle) {
    for (uint32_t i = 0; i < locations.size(); ++i)
        if (locations[i].cluster == cluster && locations[i].handle == handle)
            return i;
    return UINT32_MAX;
}
} // namespace

MeshEntityHandle World::SpawnMeshFromNode(::tour::NodeId sourceNode,
                                          const glm::mat4& frame,
                                          ::tour::NodeId parent) {
    // The source: a merged-scene node carrying the mesh (+optional
    // material) associations to instance.
    if (parent != UINT32_MAX || sourceNode >= m_hierarchy.hierarchy.size())
        return {};
    const ::tour::MeshRow* srcMesh = FindMesh(m_hierarchy, sourceNode);
    if (!srcMesh || srcMesh->mesh >= meshLocations.size())
        return {};
    const ::tour::MaterialRow* srcMat = FindMaterial(m_hierarchy, sourceNode);
    const MaterialLocation* matLoc = nullptr;
    if (srcMat && srcMat->material < materialLocations.size())
        // (the material may belong to another cluster — the ENTITY
        // binding carries the pair, the mirror resolves it through
        // the world table the same way at mirror time.)
        matLoc = &materialLocations[srcMat->material];
    return SpawnMeshEntityInternal(meshLocations[srcMesh->mesh], matLoc, frame);
}

MeshEntityHandle World::SpawnMesh(uint32_t worldMeshIndex,
                                  const glm::mat4& frame,
                                  ::tour::NodeId parent,
                                  uint32_t worldMaterialIndex) {
    // The KEY-DRIVEN entry (see the header block): the row is the
    // whole source — a loaded asset handle resolved to its CURRENT
    // world mesh index (the app-side MeshWorldIndex discipline:
    // fresh, never cached — a parked carrier has no row at all).
    if (parent != UINT32_MAX || worldMeshIndex >= meshLocations.size())
        return {};
    const MaterialLocation* matLoc = nullptr;
    if (worldMaterialIndex != kInvalidIndex && worldMaterialIndex < materialLocations.size())
        matLoc = &materialLocations[worldMaterialIndex];
    return SpawnMeshEntityInternal(meshLocations[worldMeshIndex], matLoc, frame);
}

MeshEntityHandle World::SpawnMeshEntityInternal(const MeshLocation& meshLoc,
                                                const MaterialLocation* matLoc,
                                                const glm::mat4& frame) {
    WorldPage* meshOwner = meshLoc.cluster;
    const WorldPageStaticMeshHandle meshHandle = meshLoc.handle;
    if (!meshOwner)
        return {};
    const WorldPageMaterialHandle matHandle = matLoc ? matLoc->handle : WorldPageMaterialHandle{};
    // The durable transform node (the dynamic cluster's own scene —
    // the CreateDecalAt pattern; the MESH binding is cross-cluster
    // so it lives on the ENTITY, not the dyn-scene tables).
    WorldPage& dyn = EnsureDynamicPage(nullptr);
    const int cnode = addNode(dyn.m_hierarchy, -1, 0);
    if (cnode < 0)
        return {};
    (void)tour::SetLocalTransform(
        dyn.m_hierarchy, ::tour::MakeNodeHandle(dyn.m_hierarchy, uint32_t(cnode)), frame);
    dyn.m_hierarchy.globalTransform[size_t(cnode)] = frame;
    // (the durable node roots at the cluster root; the resolved
    // hierarchy owns the merge — same as the audio entities)
    // The merged mirror for immediate visibility (mesh + material
    // rows through the CURRENT world location tables).
    const uint32_t worldMeshIdx = WorldIndexOfMesh(meshLocations, meshOwner, meshHandle);
    ::tour::NodeId merged = UINT32_MAX;
    const int mnode = addNode(m_hierarchy, -1, 0);
    if (mnode >= 0 && worldMeshIdx != UINT32_MAX) {
        (void)tour::SetLocalTransform(
            m_hierarchy, ::tour::MakeNodeHandle(m_hierarchy, uint32_t(mnode)), frame);
        m_hierarchy.globalTransform[size_t(mnode)] = frame;
        SetMesh(m_hierarchy, ::tour::NodeId(mnode), worldMeshIdx);
        if (matLoc) {
            const uint32_t worldMatIdx =
                WorldIndexOfMaterial(materialLocations, matLoc->cluster, matLoc->handle);
            if (worldMatIdx != UINT32_MAX)
                SetMaterial(m_hierarchy, ::tour::NodeId(mnode), worldMatIdx);
        }
        ::tour::markAsChanged(m_hierarchy, mnode);
        merged = ::tour::NodeId(mnode);
    }
    // The registry slot.
    uint32_t index;
    uint32_t generation;
    if (!meshEntityFree.empty()) {
        index = meshEntityFree.back();
        meshEntityFree.pop_back();
        generation = meshEntities[index].generation;
    } else {
        index = uint32_t(meshEntities.size());
        meshEntities.emplace_back();
        generation = meshEntities.back().generation;
    }
    MeshEntity& e = meshEntities[index];
    e = MeshEntity{};
    e.generation = generation;
    e.alive = true;
    e.transformOwner = &dyn;
    e.clusterNode = ::tour::NodeId(cnode);
    e.mergedNode = merged;
    e.meshOwner = meshOwner;
    e.mesh = meshHandle;
    e.materialOwner = matLoc ? matLoc->cluster : nullptr;
    e.material = matHandle;
    e.animatorSlot = UINT32_MAX;
    return MakeEntityHandle<MeshEntityTag>(index, generation);
}

bool World::DestroyMesh(MeshEntityHandle handle) {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    if (idx >= meshEntities.size())
        return false;
    MeshEntity& e = meshEntities[idx];
    if (!e.alive || e.generation != handle.Generation())
        return false;
    // The ATTACHED animator dies with the entity (explicitly-owned
    // attachment — the Kill() contract; independently-held animator
    // handles fail validation after this).
    if (e.animatorSlot != UINT32_MAX && e.animatorSlot < animators.size()) {
        AnimatorEntity& a = animators[e.animatorSlot];
        if (a.alive) {
            if (a.state.target && a.state.target->poseExternallyDriven)
                a.state.target->poseExternallyDriven = false;
            a.alive = false;
            a.state = AnimatorState{};
            if (a.generation != UINT32_MAX) {
                ++a.generation;
                if (a.generation != 0)
                    animatorFree.push_back(e.animatorSlot);
            }
        }
    }
    // Drop the mirror rows + retire the nodes.
    if (e.mergedNode != UINT32_MAX && e.mergedNode < m_hierarchy.hierarchy.size()) {
        RemoveMesh(m_hierarchy, e.mergedNode);
        RemoveMaterial(m_hierarchy, e.mergedNode);
        ::tour::RetireNodeSlot(m_hierarchy, e.mergedNode);
    }
    if (e.transformOwner) {
        RemoveMesh(e.transformOwner->m_hierarchy, e.clusterNode);
        ::tour::RetireNodeSlot(e.transformOwner->m_hierarchy, e.clusterNode);
    }
    e.meshOwner = nullptr;
    e.materialOwner = nullptr;
    e.materialInstance = {};
    e.alive = false;
    if (e.generation != UINT32_MAX) {
        ++e.generation;
        if (e.generation != 0)
            meshEntityFree.push_back(idx);
    }
    return true;
}

bool World::IsMeshEntityAlive(MeshEntityHandle handle) const {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    if (idx >= meshEntities.size())
        return false;
    const MeshEntity& e = meshEntities[idx];
    return e.alive && e.generation == handle.Generation();
}

::tour::NodeId World::MeshEntityNode(MeshEntityHandle handle) const {
    if (!handle)
        return UINT32_MAX;
    const uint32_t idx = handle.Index();
    if (idx >= meshEntities.size())
        return UINT32_MAX;
    const MeshEntity& e = meshEntities[idx];
    if (!e.alive || e.generation != handle.Generation())
        return UINT32_MAX;
    return e.mergedNode;
}

uint32_t World::MeshEntityMeshIndex(MeshEntityHandle handle) const {
    if (!IsMeshEntityAlive(handle))
        return UINT32_MAX;
    const MeshEntity& e = meshEntities[handle.Index()];
    return WorldIndexOfMesh(meshLocations, e.meshOwner, e.mesh);
}

// ---- material runtime state + material instances (the userdata
// lane, docs/shader_library_design.md) ----

bool World::SetMaterialUserData(uint32_t materialIndex, uint32_t userData) {
    if (materialIndex >= materialLocations.size())
        return false;
    if (materialUserData.size() < materialLocations.size())
        materialUserData.resize(materialLocations.size(), 0u);
    if (materialUserData[materialIndex] == userData)
        return true; // unchanged: no GPU-scene re-publication
    materialUserData[materialIndex] = userData;
    MarkUserDataChanged(materialIndex);
    return true;
}

uint32_t World::MaterialUserData(uint32_t materialIndex) const {
    return materialIndex < materialUserData.size() ? materialUserData[materialIndex] : 0u;
}

MaterialInstanceHandle World::CreateMaterialInstance(uint32_t baseMaterialIndex) {
    if (baseMaterialIndex >= materialLocations.size())
        return {};
    const MaterialLocation& loc = materialLocations[baseMaterialIndex];
    if (!loc.cluster || !loc.handle.valid())
        return {};
    uint32_t index;
    uint32_t generation;
    if (!materialInstanceFree.empty()) {
        index = materialInstanceFree.back();
        materialInstanceFree.pop_back();
        generation = materialInstances[index].generation;
    } else {
        index = uint32_t(materialInstances.size());
        materialInstances.emplace_back();
        generation = materialInstances.back().generation;
    }
    MaterialInstanceEntity& inst = materialInstances[index];
    inst.alive = true;
    inst.baseOwner = loc.cluster;
    inst.base = loc.handle;
    inst.userData = 0;
    inst.overridesUserData = false;
    return MakeEntityHandle<MaterialInstanceTag>(index, generation);
}

bool World::DestroyMaterialInstance(MaterialInstanceHandle handle) {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    if (idx >= materialInstances.size())
        return false;
    MaterialInstanceEntity& inst = materialInstances[idx];
    if (!inst.alive || inst.generation != handle.Generation())
        return false;
    // The SHARED base material is never touched. Bound entities'
    // stale handles (and the drawItems linkage) fail validation and
    // fall back to the base default — no dangling state.
    inst.alive = false;
    if (inst.overridesUserData)
        MarkUserDataChanged(handle.value);
    inst.baseOwner = nullptr;
    inst.base = {};
    inst.userData = 0;
    inst.overridesUserData = false;
    if (inst.generation != UINT32_MAX) {
        ++inst.generation;
        if (inst.generation != 0)
            materialInstanceFree.push_back(idx);
    }
    return true;
}

bool World::IsMaterialInstanceAlive(MaterialInstanceHandle handle) const {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    return idx < materialInstances.size() && materialInstances[idx].alive &&
           materialInstances[idx].generation == handle.Generation();
}

bool World::SetMeshMaterialInstance(MeshEntityHandle mesh, MaterialInstanceHandle instance) {
    if (!IsMeshEntityAlive(mesh))
        return false;
    // An EMPTY instance unbinds (back to the base default); a
    // non-empty one must be live.
    if (instance && !IsMaterialInstanceAlive(instance))
        return false;
    MeshEntity& e = meshEntities[mesh.Index()];
    e.materialInstance = instance;
    // The drawItems LINKAGE re-resolves at the next resolve (the
    // entity's mirror carries it); the world-dirty marking matches
    // every other mirror edit.
    dirtyCull = true;
    return true;
}

bool World::SetMaterialInstanceUserData(MaterialInstanceHandle instance, uint32_t userData) {
    if (!IsMaterialInstanceAlive(instance))
        return false;
    MaterialInstanceEntity& inst = materialInstances[instance.Index()];
    if (inst.overridesUserData && inst.userData == userData)
        return true; // unchanged
    inst.userData = userData;
    inst.overridesUserData = true;
    MarkUserDataChanged(instance.value);
    return true;
}

bool World::ClearMaterialInstanceUserDataOverride(MaterialInstanceHandle instance) {
    if (!IsMaterialInstanceAlive(instance))
        return false;
    MaterialInstanceEntity& inst = materialInstances[instance.Index()];
    if (!inst.overridesUserData)
        return true; // already inheriting
    inst.overridesUserData = false;
    inst.userData = 0;
    MarkUserDataChanged(instance.value);
    return true;
}

uint32_t World::ResolvedItemUserData(const RenderItem& item) const {
    // The item's linkage is the raw HANDLE VALUE: a destroyed
    // instance — or a younger one that reused the slot — fails the
    // generation check and cleanly falls back to the base default.
    if (item.materialInstance != 0) {
        const uint32_t idx = uint32_t(item.materialInstance & 0xFFFFFFFFu);
        const uint32_t gen = uint32_t(item.materialInstance >> 32);
        if (idx < materialInstances.size()) {
            const MaterialInstanceEntity& inst = materialInstances[idx];
            if (inst.alive && inst.generation == gen && inst.overridesUserData)
                return inst.userData;
        }
    }
    return MaterialUserData(item.material);
}

bool World::SetMaterialShaderFamily(uint32_t materialIndex, tour::MaterialShaderFamily family) {
    if (materialIndex >= materialLocations.size())
        return false;
    if (ShaderFamilyOf(materialIndex) == family)
        return true;
    if (materialShaderFamily.size() < materialLocations.size())
        materialShaderFamily.resize(materialLocations.size(),
                                    uint8_t(tour::MaterialShaderFamily::StandardLit));
    materialShaderFamily[materialIndex] = uint8_t(family);
    // Unlike the pulse value, a family change moves work between raster bins.
    ++gpuSceneTopologyRevision;
    return true;
}

tour::MaterialShaderFamily World::ShaderFamilyOf(uint32_t materialIndex) const {
    const uint8_t raw = materialIndex < materialShaderFamily.size()
                            ? materialShaderFamily[materialIndex]
                            : uint8_t(tour::MaterialShaderFamily::StandardLit);
    return raw == uint8_t(tour::MaterialShaderFamily::ProjectLit)
               ? tour::MaterialShaderFamily::ProjectLit
               : tour::MaterialShaderFamily::StandardLit;
}

Animator World::AddAnimator(MeshEntityHandle mesh, tour::Clip initialClip) {
    if (!IsMeshEntityAlive(mesh))
        return {};
    MeshEntity& e = meshEntities[mesh.Index()];
    if (!e.meshOwner || !e.meshOwner->hasSkeleton) {
        std::cerr << "[World] AddAnimator: the entity's mesh cluster"
                     " carries no skeleton (a static-mesh entity — the v1"
                     " single-skeleton-per-cluster contract)\n";
        return {};
    }
    if (e.animatorSlot != UINT32_MAX) {
        // One animator per entity (the attachment slot): replace.
        if (e.animatorSlot < animators.size() && animators[e.animatorSlot].alive) {
            AnimatorEntity& old = animators[e.animatorSlot];
            if (old.state.target && old.state.target->poseExternallyDriven)
                old.state.target->poseExternallyDriven = false;
            old.alive = false;
            old.state = AnimatorState{};
            if (old.generation != UINT32_MAX) {
                ++old.generation;
                if (old.generation != 0)
                    animatorFree.push_back(e.animatorSlot);
            }
        }
        e.animatorSlot = UINT32_MAX;
    }
    // The rest pose: the target cluster's CURRENT joint locals (the
    // bind pose on a fresh load — attach before other writers move
    // the joints if you need exact bind; untracked joints/channels
    // keep this pose forever).
    WorldPage* target = e.meshOwner;
    AnimatorState state;
    state.mesh = mesh;
    state.target = target;
    state.restLocals.resize(target->skeleton.Count());
    for (uint32_t j = 0; j < target->skeleton.Count(); ++j) {
        const uint32_t node = target->skeleton.joints[j];
        state.restLocals[j] = node < target->m_hierarchy.localTransform.size()
                                  ? target->m_hierarchy.localTransform[node]
                                  : glm::mat4(1.0f);
    }
    AnimatorPlay(state, std::move(initialClip), true);
    // The registry slot.
    uint32_t index;
    uint32_t generation;
    if (!animatorFree.empty()) {
        index = animatorFree.back();
        animatorFree.pop_back();
        generation = animators[index].generation;
    } else {
        index = uint32_t(animators.size());
        animators.emplace_back();
        generation = animators.back().generation;
    }
    AnimatorEntity& a = animators[index];
    a.alive = true;
    a.meshEntitySlot = mesh.Index();
    a.state = std::move(state);
    e.animatorSlot = index;
    return Animator(*this, MakeEntityHandle<AnimatorTag>(index, generation));
}

bool World::DestroyAnimator(AnimatorHandle handle) {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    if (idx >= animators.size())
        return false;
    AnimatorEntity& a = animators[idx];
    if (!a.alive || a.generation != handle.Generation())
        return false;
    if (a.state.target && a.state.target->poseExternallyDriven)
        a.state.target->poseExternallyDriven = false;
    // Detach from the entity (a later DestroyMesh must not touch
    // the freed slot).
    if (a.meshEntitySlot != UINT32_MAX && a.meshEntitySlot < meshEntities.size() &&
        meshEntities[a.meshEntitySlot].animatorSlot == idx)
        meshEntities[a.meshEntitySlot].animatorSlot = UINT32_MAX;
    a.alive = false;
    a.state = AnimatorState{};
    if (a.generation != UINT32_MAX) {
        ++a.generation;
        if (a.generation != 0)
            animatorFree.push_back(idx);
    }
    return true;
}

bool World::IsAnimatorAlive(AnimatorHandle handle) const {
    if (!handle)
        return false;
    const uint32_t idx = handle.Index();
    if (idx >= animators.size())
        return false;
    const AnimatorEntity& a = animators[idx];
    return a.alive && a.generation == handle.Generation();
}

AnimatorState* World::AnimatorStateOf(AnimatorHandle handle) {
    if (!handle)
        return nullptr;
    const uint32_t idx = handle.Index();
    if (idx >= animators.size())
        return nullptr;
    AnimatorEntity& a = animators[idx];
    if (!a.alive || a.generation != handle.Generation())
        return nullptr;
    return &a.state;
}

const AnimatorState* World::AnimatorStateOf(AnimatorHandle handle) const {
    if (!handle)
        return nullptr;
    const uint32_t idx = handle.Index();
    if (idx >= animators.size())
        return nullptr;
    const AnimatorEntity& a = animators[idx];
    if (!a.alive || a.generation != handle.Generation())
        return nullptr;
    return &a.state;
}

void World::Update(float dt) {
    if (animators.empty())
        return;
    // Reset the claims for THIS frame (the first animator per
    // cluster re-claims below; the renderer reads the flags after
    // Update — a sticky claim would freeze the driving animator's
    // own re-flush, and a dead animator's claim is re-taken by the
    // next animator on its next Update).
    for (const auto& clusterPtr : pages)
        if (clusterPtr)
            clusterPtr->poseExternallyDriven = false;
    // Advance every animator (independent playback state — exact
    // for all entities) + flush the FIRST animator per target
    // cluster (the poseExternallyDriven flag IS the claim for this
    // frame: the first to reach a cluster writes its pose, later
    // animators on the SAME cluster keep their independent state
    // but do not fight the pose).
    for (AnimatorEntity& a : animators) {
        if (!a.alive || !a.state.target)
            continue;
        AdvanceAnimator(a.state, dt);
        WorldPage& c = *a.state.target;
        if (a.state.jointLocals.empty() || c.poseExternallyDriven)
            continue;
        // The flush: the evaluated joint locals become the
        // cluster's pose (the existing global walk + palette build
        // consume it; the renderer skips its own clip advance on
        // driven pages).
        const tour::Skeleton& sk = c.skeleton;
        for (uint32_t j = 0; j < sk.Count(); ++j) {
            if (sk.joints[j] >= c.m_hierarchy.localTransform.size())
                continue;
            c.m_hierarchy.localTransform[sk.joints[j]] = a.state.jointLocals[j];
            ::tour::markAsChanged(c.m_hierarchy, int(sk.joints[j]));
        }
        ::tour::recalculateGlobalTransforms(c.m_hierarchy);
        c.poseExternallyDriven = true;
    }
}

void World::AdvanceAnimations(float dt) {
    Update(dt);
    for (const auto& page : pages) {
        if (page && page->hasSkeleton && !page->poseExternallyDriven)
            page->SampleAnimationPose(dt);
    }
}

// The first resident scene owns the renderer's single baked field. Additive
// scenes keep their own payloads, but never override the entry world's field.
const std::string& World::DdgiStem(const std::string& fallback) const {
    for (const auto& page : pages)
        if (page && !page->isDynamic)
            return page->independentWorldStem.empty() ? fallback : page->independentWorldStem;
    return fallback;
}

std::span<const uint8_t> World::ReadBakeBytes(const std::string& vfsPath) const {
    // Dynamic cluster FIRST: runtime injections (the editor's
    // quick-bake) override cooked pak payloads, mirroring the loose-
    // file-overrides-pak overlay rule the sidecar era had.
    for (auto it = pages.rbegin(); it != pages.rend(); ++it) {
        const auto& c = *it;
        if (!c || !c->isDynamic)
            continue;
        if (const WorldPage::BakePayload* p = c->FindBakePayload(vfsPath))
            return std::span<const uint8_t>(p->data(), p->size());
    }
    // Then pak pages in registration order.
    for (const auto& c : pages) {
        if (!c || c->isDynamic)
            continue;
        if (const WorldPage::BakePayload* p = c->FindBakePayload(vfsPath))
            return std::span<const uint8_t>(p->data(), p->size());
    }
    return {};
}

bool World::InjectBakePayload(const std::string& vfsPath, std::vector<uint8_t> bytes) {
    // Mirror ReadBakeBytes precedence: the runtime dynamic cluster carries
    // injections; fall back to the first registered page when there is no
    // dynamic page yet (the editor's pre-Initialize carrier).
    WorldPage* carrier = nullptr;
    for (const auto& c : pages) {
        if (c && c->isDynamic) {
            carrier = c.get();
            break;
        }
    }
    if (!carrier && !pages.empty())
        carrier = pages.front().get();
    if (!carrier)
        return false;
    carrier->AddBakePayload(vfsPath, std::move(bytes));
    return true;
}

// A detached or parked page has no rows in the resolved world. Retire
// dependents while their owner (including the animator target) is alive.
static void RetirePageDependents(World& world, WorldPage& page) {
    for (uint32_t i = 0; i < world.meshEntities.size(); ++i) {
        auto& e = world.meshEntities[i];
        if (!e.alive)
            continue;
        if (e.meshOwner == &page) {
            world.DestroyMesh(MakeEntityHandle<MeshEntityTag>(i, e.generation));
        } else if (e.materialOwner == &page) {
            e.materialOwner = nullptr;
            e.material = {};
            if (e.mergedNode != UINT32_MAX)
                RemoveMaterial(world.m_hierarchy, e.mergedNode);
        }
    }
    for (uint32_t i = 0; i < world.materialInstances.size(); ++i) {
        auto& instance = world.materialInstances[i];
        if (instance.alive && instance.baseOwner == &page)
            world.DestroyMaterialInstance(
                MakeEntityHandle<MaterialInstanceTag>(i, instance.generation));
    }
}

void World::UnloadCluster(WorldPage& cluster) {
    if (worldSceneInstances.Count() != 0)
        throw std::logic_error("cannot unload WorldPage during direct World instance lifetime");
    // The dynamic cluster is runtime-created state, never pak
    // content: unloading it would drop every runtime entity — refuse.
    if (cluster.isDynamic)
        return;
    for (auto it = pages.begin(); it != pages.end(); ++it) {
        if (it->get() == &cluster) {
            RetirePageDependents(*this, cluster);
            gpuScenePageIds.erase(&cluster);
            // SHARED-ASSET PARKING: live external refs keep the
            // cluster's resource rows alive (an asset holder — app::
            // AssetStore — retained them). Detach instead of destroy:
            // the merged scene + every location table still point
            // into the cluster, so the full resolve rebuild runs over
            // the survivors exactly like a destroy (the scene
            // instance is GONE — no resurrection), but the cluster
            // object parks in retainedPages until the last
            // ReleasePage destroys it.
            if (cluster.assetRefs > 0) {
                retainedPages.push_back(std::move(*it));
                pages.erase(it);
                ResolveAndFixup_pages();
                return;
            }
            pages.erase(it);
            // The merged scene + every location table still hold
            // pointers/indices into the destroyed cluster: rebuild
            // from the survivors. ResolveAndFixup is the only
            // rebuilder (load-time operation — not a hot path).
            ResolveAndFixup_pages();
            return;
        }
    }
}

bool World::RetainPage(WorldPage& cluster) {
    // The dynamic cluster is runtime state, never an asset carrier.
    if (cluster.isDynamic)
        return false;
    for (const auto& c : pages)
        if (c.get() == &cluster) {
            ++cluster.assetRefs;
            return true;
        }
    for (const auto& c : retainedPages)
        if (c.get() == &cluster) {
            ++cluster.assetRefs;
            return true;
        }
    return false;
}

bool World::ReleasePage(WorldPage& cluster) {
    if (cluster.assetRefs == 0)
        return false;
    if (--cluster.assetRefs > 0)
        return true;
    // Last external ref: a PARKED cluster's scene instance is
    // already gone — destroy it here (the mesh range frees ride
    // DestroyMesh's deferred retirement, the same contract as
    // UnloadCluster's destroy; no resolve is needed, a parked
    // cluster is outside the fold). A still-REGISTERED cluster
    // stays with its scene owner.
    for (auto it = retainedPages.begin(); it != retainedPages.end(); ++it) {
        if (it->get() == &cluster) {
            retainedPages.erase(it);
            return true;
        }
    }
    return true;
}

uint64_t World::InstantiateSceneHierarchy(const ::tour::TransformHierarchy& source,
                                          uint64_t sceneAssetId,
                                          const glm::dmat4& placement,
                                          std::vector<tour::AssetLease> assets,
                                          std::string& err,
                                          const tour::WorldSceneResourceMap* bindings) {
    err.clear();
    // World indices must point at already-resident render resources,
    // never source-local integer slots or expired WorldPage resources.
    // The future page-backed AssetStore will populate these stable
    // locations without requiring a WorldPage carrier.
    if (bindings) {
        for (const ::tour::MeshRow& row : source.tables.meshes) {
            if (row.mesh >= bindings->mesh.size() || !GetMesh(bindings->mesh[row.mesh])) {
                err = "local mesh has no resident World resource";
                return 0;
            }
        }
        for (const ::tour::MaterialRow& row : source.tables.materials) {
            if (row.material >= bindings->material.size() ||
                !GetMaterial(bindings->material[row.material])) {
                err = "local material has no resident World resource";
                return 0;
            }
        }
        for (const ::tour::LightRow& row : source.tables.lights) {
            if (row.light >= bindings->light.size() ||
                bindings->light[row.light] >= lightLocations.size() ||
                !lightLocations[bindings->light[row.light]].cluster) {
                err = "local light has no resident World resource";
                return 0;
            }
        }
        for (const ::tour::CameraRow& row : source.tables.cameras) {
            if (row.camera >= bindings->camera.size() ||
                bindings->camera[row.camera] >= cameraLocations.size() ||
                !cameraLocations[bindings->camera[row.camera]].cluster) {
                err = "local camera has no resident World resource";
                return 0;
            }
        }
        for (const ::tour::DecalRow& row : source.tables.decals) {
            if (row.decal >= bindings->decal.size() ||
                bindings->decal[row.decal] >= decalLocations.size() ||
                !decalLocations[bindings->decal[row.decal]].cluster) {
                err = "local decal has no resident World resource";
                return 0;
            }
        }
    }
    const uint64_t instance = worldSceneInstances.Instantiate(
        m_hierarchy, regions, source, sceneAssetId, placement, std::move(assets), err, bindings);
    if (!instance)
        return 0;
    flags.resize(m_hierarchy.hierarchy.size(), IteratorFlagBit_None);
    const auto* inst = worldSceneInstances.Find(instance);
    if (bindings) {
        const size_t oldDrawCount = drawItems.size();
        for (const ::tour::MeshRow& sourceMesh : source.tables.meshes) {
            const ::tour::NodeHandle nodeHandle = inst->sourceNodes[sourceMesh.node];
            const ::tour::NodeId node = ::tour::NodeHandleSlot(nodeHandle);
            if (!::tour::IsVisibleNode(m_hierarchy, int(node)))
                continue;
            IteratorFlags f = static_cast<IteratorFlags>(IteratorFlagBit_Renderable) |
                              static_cast<IteratorFlags>(IteratorFlagBit_StaticVertexFmt);
            if (::tour::IsStaticNode(m_hierarchy, int(node)))
                f |= static_cast<IteratorFlags>(IteratorFlagBit_Static);
            if (::tour::IsCastsVolumetricShadowNode(m_hierarchy, int(node)))
                f |= static_cast<IteratorFlags>(IteratorFlagBit_CastVolumetricShadow);
            const ::tour::MaterialRow* matRow = FindMaterial(m_hierarchy, node);
            if (matRow) {
                const Material* mat = GetMaterial(matRow->material);
                if (mat && mat->isTransparent())
                    f |= static_cast<IteratorFlags>(IteratorFlagBit_Transparent);
                else {
                    f |= static_cast<IteratorFlags>(IteratorFlagBit_Opaque);
                    if (!mat || mat->castsShadows)
                        f |= static_cast<IteratorFlags>(IteratorFlagBit_CastShadow);
                    if (mat && mat->isCutout())
                        f |= static_cast<IteratorFlags>(IteratorFlagBit_Masked);
                }
            } else {
                f |= static_cast<IteratorFlags>(IteratorFlagBit_Opaque) |
                     static_cast<IteratorFlags>(IteratorFlagBit_CastShadow);
            }
            flags[node] = f;
            drawItems.push_back(RenderItem{
                .node = node,
                .mesh = bindings->mesh[sourceMesh.mesh],
                .material = matRow ? matRow->material : kInvalidIndex,
                .flags = f,
                .materialInstance = 0,
            });
        }
        // Classify the newly appended items before the (psoClass, material)
        // merge (they carry the default psoClass from the push_back).
        for (size_t i = oldDrawCount; i < drawItems.size(); ++i)
            drawItems[i].psoClass = PsoClassFor(drawItems[i]);
        if (sceneMutationDepth_ == 0) {
            const auto byPso = [](const RenderItem& a, const RenderItem& b) {
                if (a.psoClass != b.psoClass)
                    return a.psoClass < b.psoClass;
                return a.material < b.material;
            };
            std::stable_sort(drawItems.begin() + oldDrawCount, drawItems.end(), byPso);
            std::inplace_merge(
                drawItems.begin(), drawItems.begin() + oldDrawCount, drawItems.end(), byPso);
            RebuildPsoBinOffsets();
            itemFlags.clear();
            itemFlags.reserve(drawItems.size());
            for (const RenderItem& item : drawItems)
                itemFlags.push_back(item.flags);
        } else {
            // Inside a transaction: defer the sort + O(total) rebuilds to
            // EndSceneTransaction (one flush for the ready batch).
            sceneDerivedDirty_ = true;
        }
    }
    // Streaming path: the direct Map adapter bypasses ResolveAndFixup_pages(),
    // so the per-mesh LOD chains are never rebuilt for the meshes a tile just
    // published. Rebuild them eagerly (matching the resolve tail) — the GPU
    // work selector and the CPU LOD picker both index lodChains, and a stale
    // empty chain leaves streamed geometry with no expandable submesh work.
    // Inside a scene transaction these O(total) rebuilds defer to
    // EndSceneTransaction (once per publication batch).
    if (sceneMutationDepth_ == 0) {
        RebuildLodChains();
        InvalidateStaticBvh();
        flagLists.clear();
        dirtyCull = true;
        ++gpuSceneTopologyRevision;
    } else {
        sceneDerivedDirty_ = true;
    }
    return instance;
}

bool World::RetireSceneHierarchy(uint64_t instanceId) {
    const auto* instance = worldSceneInstances.Find(instanceId);
    if (!instance)
        return false;
    std::vector<::tour::NodeId> ownedSlots;
    ownedSlots.reserve(instance->sourceNodes.size() + 1);
    for (const ::tour::NodeHandle h : instance->sourceNodes)
        if (h != ::tour::kNodeInvalidHandle)
            ownedSlots.push_back(::tour::NodeHandleSlot(h));
    if (instance->root != ::tour::kNodeInvalidHandle)
        ownedSlots.push_back(::tour::NodeHandleSlot(instance->root));
    std::sort(ownedSlots.begin(), ownedSlots.end());
    if (!worldSceneInstances.Retire(m_hierarchy, regions, instanceId))
        return false;
    for (const ::tour::NodeId slot : ownedSlots)
        if (slot < flags.size())
            flags[slot] = IteratorFlagBit_None;
    // Remove only this instance's draw records, never walk the entire
    // authored World graph or renumber another Scene's node slots.
    drawItems.erase(std::remove_if(drawItems.begin(),
                                   drawItems.end(),
                                   [&](const RenderItem& item) {
                                       return std::binary_search(
                                           ownedSlots.begin(), ownedSlots.end(), item.node);
                                   }),
                    drawItems.end());
    if (sceneMutationDepth_ == 0) {
        itemFlags.clear();
        itemFlags.reserve(drawItems.size());
        for (const RenderItem& item : drawItems)
            itemFlags.push_back(item.flags);
        RebuildPsoBinOffsets();
        InvalidateLodCache();
        InvalidateStaticBvh();
        flagLists.clear();
        dirtyCull = true;
        ++gpuSceneTopologyRevision;
    } else {
        sceneDerivedDirty_ = true;
    }
    return true;
}

void World::EndSceneTransaction() {
    if (sceneMutationDepth_ == 0)
        return;
    if (--sceneMutationDepth_ != 0)
        return; // still inside an outer transaction
    if (!sceneDerivedDirty_)
        return;
    sceneDerivedDirty_ = false;
    // One O(total) derived-cache rebuild for the whole transaction: restore
    // the (psoClass, material) draw order, the pso bins + itemFlags mirror,
    // the LOD chains and the static BVH. std::stable_sort preserves insertion
    // order for equal keys, matching the incremental inplace_merge semantics.
    const auto byPso = [](const RenderItem& a, const RenderItem& b) {
        if (a.psoClass != b.psoClass)
            return a.psoClass < b.psoClass;
        return a.material < b.material;
    };
    // Retirement preserves order. Streaming appends a short suffix to a
    // potentially large resident list. Find the first inversion instead
    // of trusting an old size across nested transactions and rollbacks.
    const auto suffix = std::is_sorted_until(drawItems.begin(), drawItems.end(), byPso);
    if (suffix != drawItems.end()) {
        std::stable_sort(suffix, drawItems.end(), byPso);
        std::inplace_merge(drawItems.begin(), suffix, drawItems.end(), byPso);
    }
    RebuildPsoBinOffsets();
    itemFlags.clear();
    itemFlags.reserve(drawItems.size());
    for (const RenderItem& item : drawItems)
        itemFlags.push_back(item.flags);
    flagLists.clear();
    RebuildLodChains();
    InvalidateStaticBvh();
    dirtyCull = true;
    ++gpuSceneTopologyRevision;
}

void World::RegisterPage(std::unique_ptr<WorldPage> cluster) {
    assert(cluster != nullptr);
    if (!cluster->isDynamic && worldSceneInstances.Count() != 0)
        throw std::logic_error(
            "cannot register content WorldPage during direct World instance lifetime");
    cluster->world = this;
    gpuScenePageIds[cluster.get()] = nextGpuScenePageId++;
    cluster->pageOrdinal = nextPageOrdinal_++;
    pages.push_back(std::move(cluster));
}

std::unique_ptr<WorldPage> World::UnregisterPage(WorldPage& cluster) {
    if (worldSceneInstances.Count() != 0)
        throw std::logic_error("cannot detach WorldPage during direct World instance lifetime");
    // Same refusal as UnloadCluster: the dynamic cluster is runtime
    // state and stays with its world.
    if (cluster.isDynamic)
        return nullptr;
    for (auto it = pages.begin(); it != pages.end(); ++it) {
        if (it->get() == &cluster) {
            RetirePageDependents(*this, cluster);
            gpuScenePageIds.erase(&cluster);
            std::unique_ptr<WorldPage> detached = std::move(*it);
            pages.erase(it);
            detached->world = nullptr;
            // The detached cluster's nodes leave the merged scene:
            // rebuild over the survivors (same contract as
            // UnloadCluster; the detached cluster stays alive for
            // re-parenting into another world).
            ResolveAndFixup_pages();
            return detached;
        }
    }
    // A PARKED cluster (retainedPages) can be pulled out the
    // same way — it is already outside the fold, so no resolve is
    // needed; the asset refs stay (the cluster keeps its resource
    // rows wherever it lands next).
    for (auto it = retainedPages.begin(); it != retainedPages.end(); ++it) {
        if (it->get() == &cluster) {
            std::unique_ptr<WorldPage> detached = std::move(*it);
            retainedPages.erase(it);
            detached->world = nullptr;
            return detached;
        }
    }
    return nullptr;
}

// Fold every registered cluster's Scene into the single World scene graph.
// Each imported Scene keeps its resources in its owning WorldPage's pools;
// we only flatten the hierarchy/transforms/node->resource index maps here,
// and remap the node->mesh/material indices to world-level resolution
// slots that point back to the owning WorldPage + handle.

bool World::MarkPageDirty(const tour::WorldPage& cluster) {
    for (const auto& registered : pages) {
        if (registered.get() == &cluster) {
            pagesDirty_ = true;
            return true;
        }
    }
    return false;
}

bool World::ResolveDirtyPages() {
    if (!pagesDirty_)
        return false;
    ResolveAndFixup_pages();
    return true;
}

void World::ResolveAndFixup_pages() {
    pagesDirty_ = false;
    // Never silently discard direct World-owned nodes while rebuilding
    // legacy WorldPage copies. Complete the legacy renderer cutover before
    // combining both paths in one active World.
    if (worldSceneInstances.Count() != 0)
        throw std::logic_error(
            "cannot resolve WorldPage scenes while direct World scene instances are active");
    // Full legacy resolve replaces the node slots: reject stale game
    // handles after it, rather than accidentally mutating a reused slot.
    gameNodes_.clear();
    gameMeshBindings_.clear();
    // MATERIAL USERDATA RE-KEY CAPTURE (consumed by the re-key below
    // the material-table rebuild): the world material indices are
    // about to be rebuilt, so the per-material defaults are captured
    // keyed by the STABLE (owner cluster, pool handle) pair — they
    // survive resolves and cluster load/unload reordering exactly
    // like the entity bindings.
    oldMaterialUserData_.clear();
    {
        const size_t n = std::min(materialLocations.size(), materialUserData.size());
        oldMaterialUserData_.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            const MaterialLocation& loc = materialLocations[i];
            if (loc.cluster && loc.handle.valid())
                oldMaterialUserData_.emplace_back(loc.cluster, loc.handle, materialUserData[i]);
        }
    }
    // MATERIAL SHADER-FAMILY RE-KEY CAPTURE (same stable-key shape —
    // the Phase B family lane rides the userdata lane's capture
    // discipline; only ProjectLit rows need carrying, StandardLit is
    // the zero default).
    oldMaterialShaderFamily_.clear();
    {
        const size_t n = std::min(materialLocations.size(), materialShaderFamily.size());
        oldMaterialShaderFamily_.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            if (materialShaderFamily[i] == uint8_t(tour::MaterialShaderFamily::ProjectLit)) {
                const MaterialLocation& loc = materialLocations[i];
                if (loc.cluster && loc.handle.valid())
                    oldMaterialShaderFamily_.emplace_back(
                        loc.cluster, loc.handle, materialShaderFamily[i]);
            }
        }
    }
    // The transitional cluster fold rebuilds every world node slot.
    // Never retain region handles across that rebuild: generations from
    // different Scene instances are not interchangeable (true for the
    // single-cluster bulk copy too - it swaps the Scene instance).
    regions = RegionRegistry{};
    // Fail BEFORE rebuilding if aggregate live nodes exceed the user
    // budget. No synthetic world root: the World is a CONTAINER, not a
    // node — every slot belongs to merged content (the old root consumed
    // one slot of every scene's budget).
    if (m_hierarchy.nodeSlotBudget) {
        size_t needed = 0;
        for (const auto& c : pages) {
            needed += tour::LiveNodeCount(c->m_hierarchy);
            if (needed > m_hierarchy.nodeSlotBudget)
                tour::CrashNodeBudget("World resolve", needed, m_hierarchy.nodeSlotBudget);
        }
    }
    // Content-cluster identity (#228's layout-stability contract, FIXED):
    // the fast path applies when the world holds exactly ONE CONTENT
    // cluster - DYNAMIC pages (EnsureDynamicPage's spawn home)
    // are excluded from the count and fold by APPENDING after the
    // identity-copied primary. The primary's merged node ids therefore
    // NEVER move when a mesh-entity/animator/decal/audio spawn creates
    // the dynamic cluster mid-session (the old shape flipped to the
    // legacy +1-shift merge on the first spawn, moving every primary
    // node id and breaking raw-id holders). The dynamic cluster's own
    // ids ride pageMergedNodes, which the entity layer already
    // survives; a second CONTENT cluster is a real topology event and
    // still takes the legacy merge.
    const WorldPage* identityPrimary = nullptr;
    {
        size_t contentClusters = 0;
        for (const auto& c : pages)
            if (c && !c->isDynamic) {
                ++contentClusters;
                identityPrimary = c.get();
            }
        if (contentClusters != 1)
            identityPrimary = nullptr; // 0 or 2+: the legacy merge
    }
    const bool singleCluster = identityPrimary != nullptr;
    const size_t savedNodeSlotBudget = m_hierarchy.nodeSlotBudget;
    if (singleCluster) {
        m_hierarchy = identityPrimary->m_hierarchy;
        // The bulk copy carries the CLUSTER scene's budget (unset for
        // cooked content); re-apply the world's user budget so the
        // overflow gate + the dynamic-spawn headroom survive the
        // resolve (ResetForResolve's job on the legacy path).
        if (savedNodeSlotBudget)
            m_hierarchy.ReserveNodeSlots(savedNodeSlotBudget);
    } else if (m_hierarchy.nodeSlotBudget)
        m_hierarchy.ResetForResolve();
    else
        m_hierarchy = ::tour::TransformHierarchy{};
    streamSlots_ = {};
    meshLocations.clear();
    materialLocations.clear();
    ++materialTopologyRevision;
    dirtyMaterialSlots_.clear();
    dirtyMaterialFlags_.clear();
    textureLocations.clear();
    lightLocations.clear();
    cameraLocations.clear();
    decalLocations.clear();
    meshLodInfos.clear();
    flags.clear();
    // The full resolve replaces every node slot, so the incremental
    // static-cull BVH (per-page subtrees + primitive list) must reset too.
    InvalidateStaticBvh();
    // The retained cluster-slot -> merged-node map (stable keys for
    // the entity layers; rebuilt with the world every resolve).
    pageMergedNodes.assign(pages.size(), {});
    // World material dedup (see the material-table remap in MergePage):
    // persisted across MergePage deltas so the incremental streaming path
    // does not re-dedup already-folded materials.
    worldMatByClusterMat_.clear();
    envTaken_ = false;
    renderTaken_ = false;
    defaultCamTaken_ = false;
    activeEnvTaken_ = false;

    // FLAT WORLD: no synthetic root node. The World is a container that
    // owns the merged Scene; top level = every live root (parent == -1)
    // of every merged cluster scene, preserved VERBATIM — the
    // single-cluster fast path keeps the copied scene exactly as cooked
    // (node ids 1:1, parents untouched), and the legacy merge appends
    // each cluster's nodes with their original parent relationships
    // remapped. addNode in pass 1 below maintains all per-slot parallel
    // arrays (the flag tables grow with zeros), so no pre-sizing is
    // needed on the reset path either.

    for (uint32_t i = 0; i < (uint32_t)pages.size(); ++i)
        MergePage(*pages[i], i, identityPrimary == pages[i].get());
    RebuildDerivedCaches();
}

// Only holes from retired streaming districts participate. A normal unload
// leaves its tombstones intact. Surviving world indices never move.
template <class T>
static uint32_t PlaceLocation(std::vector<T>& rows, std::vector<uint32_t>& free, T row) {
    if (free.empty()) {
        rows.push_back(row);
        return static_cast<uint32_t>(rows.size() - 1);
    }
    const auto i = free.back();
    free.pop_back();
    assert(i < rows.size() && !rows[i].cluster);
    rows[i] = row;
    return i;
}

void World::MergePage(WorldPage& cluster, uint32_t clusterOrdinal, bool isIdentityPrimary) {
    {
        ::tour::TransformHierarchy& cs = cluster.m_hierarchy;

        // Slot-association map (Epoch 6b): cluster slot -> world
        // ::tour::NodeId, UINT32_MAX for holes. The dense-era +nodeOffset
        // arithmetic became this explicit map — numerically
        // identical for a dense cluster scene (fresh imports/loads
        // allocate slots 0,1,2,...), correct when the cluster scene
        // carries holes (a cook-time static-merge retirement).
        const uint32_t clusterSlotCount = static_cast<uint32_t>(cs.hierarchy.size());
        std::vector<::tour::NodeId> nodeMap(clusterSlotCount, UINT32_MAX);
        // The identity fast path is PER-CLUSTER: the one content
        // primary keeps source slot ids (the bulk copy above already
        // placed its nodes); every other cluster - the dynamic spawn
        // home, or the second content cluster that disabled the fast
        // path - folds through the legacy append below.
        if (isIdentityPrimary) {
            for (uint32_t s = 0; s < clusterSlotCount; ++s)
                if (::tour::IsLiveSlot(cs, s))
                    nodeMap[s] = s;
        }

        // Pass 1: allocate a world slot per LIVE cluster node and
        // copy its payload (level as-is; links stay default until
        // pass 2). addNode appends sequentially on the freshly
        // wiped scene, so world ids match the old dense layout
        // exactly until the world scene itself grows holes.
        if (!isIdentityPrimary)
            for (uint32_t s = 0; s < clusterSlotCount; ++s) {
                if (!::tour::IsLiveSlot(cs, s))
                    continue;
                const int dst = addNode(m_hierarchy,
                                        -1,
                                        cs.hierarchy[s].level,
                                        /*autoName=*/!cluster.streamedDistrict);
                assert(dst >= 0);
                nodeMap[s] = static_cast<::tour::NodeId>(dst);
                m_hierarchy.localTransform[size_t(dst)] = cs.localTransform[s];
                m_hierarchy.globalTransform[size_t(dst)] = cs.globalTransform[s];
                m_hierarchy.localTransformDouble[size_t(dst)] =
                    s < cs.localTransformDouble.size() ? cs.localTransformDouble[s]
                                                       : glm::dmat4(cs.localTransform[s]);
                m_hierarchy.globalTransformDouble[size_t(dst)] = tour::GlobalTransformDouble(cs, s);
                m_hierarchy.localTransformFloatShadow[size_t(dst)] =
                    m_hierarchy.localTransform[size_t(dst)];
                // Flag tables: per-slot guarded copies (missing table ==
                // defaults; addNode already pushed zeros). staticNode is
                // rebuilt wholesale by ::tour::RebuildStaticCache below.
                if (cs.staticRoot.size() > s)
                    m_hierarchy.staticRoot[size_t(dst)] = cs.staticRoot[s];
                if (cs.noLightmap.size() > s)
                    m_hierarchy.noLightmap[size_t(dst)] = cs.noLightmap[s];
                if (cs.lightmap.size() > s)
                    m_hierarchy.lightmap[size_t(dst)] = cs.lightmap[s];
                if (cs.ditherCloseup.size() > s)
                    m_hierarchy.ditherCloseup[size_t(dst)] = cs.ditherCloseup[s];
                if (cs.castsVolumetricShadow.size() > s)
                    m_hierarchy.castsVolumetricShadow[size_t(dst)] = cs.castsVolumetricShadow[s];
                if (cs.hidden.size() > s)
                    m_hierarchy.hidden[size_t(dst)] = cs.hidden[s];
            }

        // Pass 2: hierarchy links through the map. A live node's
        // links point at live nodes by the deletion discipline;
        // UINT32_MAX (or a stale link) falls back to -1.
        const auto mapLink = [&nodeMap](int link) -> int {
            if (link < 0 || size_t(link) >= nodeMap.size())
                return -1;
            const ::tour::NodeId mapped = nodeMap[size_t(link)];
            return (mapped != UINT32_MAX) ? int(mapped) : -1;
        };
        // Retain the map (the entity layers' stable-key -> merged
        // node resolution; see World::pageMergedNodes) + remap
        // the live audio-source entities' merged nodes — the
        // HANDLE stays valid across the rebuild, only its internal
        // node moves (the entity-model contract).
        // Grow the parallel map for the INCREMENTAL path (the full
        // resolve pre-sizes it via pageMergedNodes.assign; a streamed-in
        // page appends a fresh slot here).
        if (clusterOrdinal >= pageMergedNodes.size())
            pageMergedNodes.resize(clusterOrdinal + 1);
        pageMergedNodes[clusterOrdinal] = nodeMap;
        // Parallel BVH bookkeeping: a freshly folded page has no subtree
        // yet (UINT32_MAX) — RebuildStaticBvh appends it lazily after the
        // LOD chains + global transforms are recomputed.
        if (clusterOrdinal >= staticBvhPageRoots_.size())
            staticBvhPageRoots_.resize(clusterOrdinal + 1, UINT32_MAX);
        staticBvhPageRoots_[clusterOrdinal] = UINT32_MAX;
        // Parallel draw-chunk bookkeeping: a freshly folded page's chunk is
        // unbuilt — RefreshRuntimeSceneCaches builds + caches it lazily.
        if (clusterOrdinal >= pageDrawChunks_.size())
            pageDrawChunks_.resize(clusterOrdinal + 1);
        pageDrawChunks_[clusterOrdinal] = PageDrawChunk{};
        for (AudioSourceEntity& e : audioEntities)
            if (e.alive && e.owner == &cluster && e.clusterNode < nodeMap.size())
                e.mergedNode = nodeMap[e.clusterNode];
        if (!isIdentityPrimary)
            for (uint32_t s = 0; s < clusterSlotCount; ++s) {
                if (nodeMap[s] == UINT32_MAX)
                    continue;
                const NodeLinks& sh = cs.hierarchy[s];
                NodeLinks& h = m_hierarchy.hierarchy[nodeMap[s]];
                h.parent = mapLink(sh.parent);
                h.firstChild = mapLink(sh.firstChild);
                h.nextSibling = mapLink(sh.nextSibling);
                h.lastSibling = mapLink(sh.lastSibling);
            }

        // Ownership boundaries, NOT hierarchy: EVERY live ROOT of the
        // cluster registers as a region (a scene may carry several roots
        // — a multi-root cook, the deliberate WorldSun). Nothing is
        // reparented and no level is shifted: source parent
        // relationships are preserved verbatim, roots stay parent == -1,
        // and the World is a container, not a transform node. RegionOf's
        // nearest-registered-ancestor walk resolves every node under its
        // owning root whatever its depth. This compatibility path still
        // holds resources in WorldPage pools until the asset-owner
        // migration is complete. EMPTY cluster scenes (a payload-only
        // dynamic cluster, a cook cluster with assets but no nodes)
        // contribute no hierarchy: every map entry is UINT32_MAX — no
        // regions either.
        for (uint32_t s = 0; s < clusterSlotCount; ++s) {
            if (nodeMap[s] == UINT32_MAX || cs.hierarchy[s].parent >= 0)
                continue;
            regions.Register(m_hierarchy,
                             ::tour::MakeNodeHandle(m_hierarchy, nodeMap[s]),
                             cluster.isDynamic ? RegionKind::Runtime : RegionKind::Scene);
        }

        // Remap node metadata (names index into nodeNames after the
        // bulk pool append; uuids ride unchanged) per live slot.
        // The offset is the pool size AT THE APPEND: pass 1's addNode
        // calls above append auto-names to the pool (addNode names
        // every node from allocation), so the pre-pass-1 offset left
        // every merged name pointing into the auto-name block
        // (world_entity_tests: resolve/schemafold name-at-row-node).
        if (!isIdentityPrimary) {
            const uint32_t clusterNameOffset = static_cast<uint32_t>(m_hierarchy.nodeNames.size());
            if (!cluster.streamedDistrict) {
                m_hierarchy.nodeNames.insert(
                    m_hierarchy.nodeNames.end(), cs.nodeNames.begin(), cs.nodeNames.end());
            } else {
                // Appending every source string (plus an auto-name) on every
                // visit leaks space even though node slots recycle. A private
                // row per destination slot keeps other nodes' indices stable.
                auto& names = m_hierarchy.nodeNames;
                auto& rows = streamSlots_.nameRows;
                rows.resize(m_hierarchy.hierarchy.size(), UINT32_MAX);
                for (uint32_t s = 0; s < clusterSlotCount; ++s) {
                    const auto dst = nodeMap[s];
                    if (dst == UINT32_MAX)
                        continue;
                    const auto src = GetNodeNameIndex(cs, s);
                    if (src >= cs.nodeNames.size() && m_hierarchy.namesStripped)
                        continue;
                    auto& row = rows[dst];
                    if (row == UINT32_MAX) {
                        row = static_cast<uint32_t>(names.size());
                        names.emplace_back();
                    }
                    if (src < cs.nodeNames.size())
                        names[row] = cs.nodeNames[src];
                    else
                        names[row] = "node" + std::to_string(dst);
                    SetNodeNameIndex(m_hierarchy, dst, row);
                }
            }
            for (uint32_t s = 0; s < clusterSlotCount; ++s) {
                if (nodeMap[s] == UINT32_MAX || s >= cs.metadata.size())
                    continue;
                if (!cluster.streamedDistrict && cs.metadata[s].name != 0xFFFFFFFFu)
                    SetNodeNameIndex(
                        m_hierarchy, nodeMap[s], cs.metadata[s].name + clusterNameOffset);
                SetNodeUuidRaw(m_hierarchy, nodeMap[s], cs.metadata[s].uuid);
                m_hierarchy.metadata[nodeMap[s]].lightLayerMask = cs.metadata[s].lightLayerMask;
            }
        }

        // A static mesh location is identified by its page and pool
        // handle. Instances retain individual node, material, transform,
        // culling and LOD choices. Repeating the geometry slot per node
        // made every streamed tile rebuild the same LOD chain thousands
        // of times. Never share across page lifetimes or skinned poses.
        std::unordered_map<uint32_t, uint32_t> staticLocations;
        for (const ::tour::MeshRow& row : cs.tables.meshes) {
            if (row.node >= nodeMap.size() || nodeMap[row.node] == UINT32_MAX)
                continue;
            const uint32_t worldNode = nodeMap[row.node];
            WorldPageStaticMeshHandle handle = cluster.staticMeshes.getHandle(row.mesh);

            const auto* mesh = cluster.staticMeshes.get(handle);
            const bool shared = !cluster.isDynamic && mesh && !mesh->skinned;
            if (shared) {
                if (auto existing = staticLocations.find(row.mesh);
                    existing != staticLocations.end()) {
                    SetMesh(m_hierarchy, worldNode, existing->second);
                    continue;
                }
            }
            const uint32_t worldMeshIdx =
                PlaceLocation(meshLocations,
                              streamSlots_.meshes,
                              MeshLocation{.cluster = &cluster, .handle = handle});
            if (shared)
                staticLocations.emplace(row.mesh, worldMeshIdx);
            // Cook-time LOD marker (LOD0; siblings resolve via SelectLodIndex).
            LodInfo lod;
            lod.groupId = row.mesh;
            if (const StringViewT uri = cluster.GetMeshUri(handle); !uri.empty()) {
                if (auto hit = cluster.GetMeshLod(uri))
                    lod = *hit;
            }
            if (const StaticMesh* m = cluster.staticMeshes.get(handle))
                lod.triCount = m->geometry.indexCount / 3;
            if (worldMeshIdx >= meshLodInfos.size())
                meshLodInfos.resize(worldMeshIdx + 1);
            meshLodInfos[worldMeshIdx] = lod;
            SetMesh(m_hierarchy, worldNode, worldMeshIdx);
        }

        // Remap the material table: cluster-local handle index ->
        // world mat idx, deduplicated by (cluster, cluster-local
        // material): instanced scenes share a handful of materials
        // across hundreds of thousands of nodes (scanlands: 96
        // materials over 374k instances). One slot per instance
        // overflows the GPU materials buffer (renderer limits:
        // tour::renderer::limits::MaxMaterials) and shaders read
        // OOB past it (GPU fault / device loss on heavy views).
        // Material slots are GPU-indexed by materialId, so they
        // must stay addressable.
        for (const ::tour::MaterialRow& row : cs.tables.materials) {
            if (row.node >= nodeMap.size() || nodeMap[row.node] == UINT32_MAX)
                continue;
            const uint32_t worldNode = nodeMap[row.node];
            const uint64_t matKey =
                (static_cast<uint64_t>(cluster.pageOrdinal) << 32) | row.material;
            auto matHit = worldMatByClusterMat_.find(matKey);
            if (matHit != worldMatByClusterMat_.end()) {
                SetMaterial(m_hierarchy, worldNode, matHit->second);
                continue;
            }
            WorldPageMaterialHandle handle = cluster.materials.getHandle(row.material);

            ++materialTopologyRevision;
            const uint32_t worldMatIdx =
                PlaceLocation(materialLocations,
                              streamSlots_.materials,
                              MaterialLocation{.cluster = &cluster, .handle = handle});
            worldMatByClusterMat_[matKey] = worldMatIdx;
            SetMaterial(m_hierarchy, worldNode, worldMatIdx);
        }

        // Remap the light table: cluster-local light pool index ->
        // world light index. lightLocations resolves back to WorldPage +
        // handle exactly like meshLocations (cooked lights are pool
        // assets).
        for (const ::tour::LightRow& row : cs.tables.lights) {
            if (row.node >= nodeMap.size() || nodeMap[row.node] == UINT32_MAX)
                continue;
            const uint32_t worldNode = nodeMap[row.node];
            WorldPageLightHandle handle = cluster.lights.getHandle(row.light);

            const uint32_t worldLightIdx =
                PlaceLocation(lightLocations,
                              streamSlots_.lights,
                              LightLocation{.cluster = &cluster, .handle = handle});
            SetLight(m_hierarchy, worldNode, worldLightIdx);
        }

        // Remap the camera table: cluster-local camera pool index ->
        // world camera index. cameraLocations resolves back to WorldPage
        // + handle exactly like lightLocations (authored cameras are
        // pool assets).
        for (const ::tour::CameraRow& row : cs.tables.cameras) {
            if (row.node >= nodeMap.size() || nodeMap[row.node] == UINT32_MAX)
                continue;
            const uint32_t worldNode = nodeMap[row.node];
            WorldPageCameraHandle handle = cluster.cameras.getHandle(row.camera);

            const uint32_t worldCamIdx =
                PlaceLocation(cameraLocations,
                              streamSlots_.cameras,
                              CameraLocation{.cluster = &cluster, .handle = handle});
            SetCamera(m_hierarchy, worldNode, worldCamIdx);
        }

        // Remap the decal table: cluster-local decal pool index ->
        // world decal index. decalLocations resolves back to WorldPage +
        // handle exactly like lightLocations (authored/runtime decals
        // are pool assets; the shape rides the node transform).
        for (const ::tour::DecalRow& row : cs.tables.decals) {
            if (row.node >= nodeMap.size() || nodeMap[row.node] == UINT32_MAX)
                continue;
            const uint32_t worldNode = nodeMap[row.node];
            WorldPageDecalHandle handle = cluster.decals.getHandle(row.decal);

            const uint32_t worldDecalIdx =
                PlaceLocation(decalLocations,
                              streamSlots_.decals,
                              DecalLocation{.cluster = &cluster, .handle = handle});
            SetDecal(m_hierarchy, worldNode, worldDecalIdx);
        }

        // Authored environment: per-node rows offset-merge like the
        // other tables (values are inline structs — direct copy);
        // the resolved look + default block ride first-wins across
        // pages (registration order: the owning scene first), so an
        // unauthored default never shadows another scene's authored look.
        for (const ::tour::EnvRow& row : cs.tables.envs)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                SetEnv(m_hierarchy, nodeMap[row.node], row.environment);
        // Volume settings ride the same remap (every block coexists;
        // no first-wins — coverage/priority resolve at use).
        for (const ::tour::EnvVolumeRow& row : cs.tables.envVolumes)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                SetEnvVolume(m_hierarchy, nodeMap[row.node], row.volume);
        // GI volumes / cubemap pins / export settings ride the
        // resolve NOW (Epoch 6 — the map era left them
        // cluster-scene-only with tour replay as the only
        // transport; the world scene is a complete representation
        // from here on). Payloads verbatim, nodes through the map;
        // export rows keep their editor/cook-only contract (never
        // packed into runtime content — the resolve carries them
        // for the editor's live view, the pak writer still skips
        // them).
        for (const ::tour::GiVolumeRow& row : cs.tables.giVolumes)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                SetGiVolume(m_hierarchy, nodeMap[row.node], row.volume);
        for (const CubemapRow& row : cs.tables.cubemaps)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                SetCubemap(m_hierarchy, nodeMap[row.node], row.cubemap);
        m_hierarchy.tables.exports.insert(
            m_hierarchy.tables.exports.end(), cs.tables.exports.begin(), cs.tables.exports.end());
        // Audio sources (the emitter association) ride the same
        // remap: payloads verbatim (the sounds list is asset
        // references), nodes through the map — the audio manager
        // reads the merged table and resolves each sound id/asset
        // path through the project layer at use.
        for (const ::tour::AudioSourceRow& row : cs.tables.audioSources)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                SetAudioSource(m_hierarchy, nodeMap[row.node], row.source);
        // Audio rooms (the environmental-reverb volume): payloads
        // verbatim, nodes through the map — the audio runtime
        // evaluates each room's shape against the MERGED global
        // transform at the listener, every update (never a cached
        // merged id — the map is rebuilt per resolve).
        for (const tour::AudioRoomRow& row : cs.tables.audioRooms)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                tour::SetAudioRoom(m_hierarchy, nodeMap[row.node], row.room);
        for (const tour::PhysicsBodyRow& row : cs.tables.physicsBodies)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                tour::SetPhysicsBody(m_hierarchy, nodeMap[row.node], row.body);
        for (const tour::TriggerVolumeRow& row : cs.tables.triggerVolumes)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                tour::SetTriggerVolume(m_hierarchy, nodeMap[row.node], row.trigger);
        // Project-defined schema associations (node_schema.h): the
        // cooked value bytes ride VERBATIM (no decode at fold time
        // — the generated project::types own the decode), nodes
        // through the map. Game code iterates the merged table +
        // reads each row's node transform from the merged scene
        // (the instance-qualified identity).
        for (const ::tour::SchemaAssocRow& row : cs.tables.schemaAssocs)
            if (row.node < nodeMap.size() && nodeMap[row.node] != UINT32_MAX)
                SetSchemaAssoc(m_hierarchy, nodeMap[row.node], row.schemaId, row.values);
        if (!envTaken_ && cs.envAuthored) {
            m_hierarchy.environment = cs.environment;
            m_hierarchy.envAuthored = true;
            m_hierarchy.defaultEnvironment = cs.defaultEnvironment;
            envTaken_ = true;
        }
        // Render settings (the postfx LOOK — see
        // ::tour::SceneRenderSettings): first-wins like the resolved env
        // above. Without this the world scene kept struct defaults
        // and the renderer's PushPostfxEnv seed never saw an
        // authored look at all (pak-hosted worlds lost the block;
        // the editor's borrowed single-world path never noticed —
        // it reads its own scene). (The GI/shadow quality knobs are
        // NOT part of this — host-owned session state; see
        // RenderQualityConfig.)
        if (!renderTaken_ && cs.hasRenderSettings) {
            m_hierarchy.renderSettings = cs.renderSettings;
            m_hierarchy.defaultRenderSettings = cs.defaultRenderSettings;
            m_hierarchy.hasRenderSettings = true;
            renderTaken_ = true;
        }
        // Default camera (world settings' typed camera.default field):
        // cluster slot -> world slot through the map, first-wins
        // across pages like the resolved env (the owning scene's
        // default stands; UINT32_MAX = none is a no-op).
        if (!defaultCamTaken_ && cs.defaultCameraNode != UINT32_MAX &&
            cs.defaultCameraNode < clusterSlotCount &&
            nodeMap[cs.defaultCameraNode] != UINT32_MAX) {
            m_hierarchy.defaultCameraNode = nodeMap[cs.defaultCameraNode];
            defaultCamTaken_ = true;
        }
        // Active environment (tour env.current / editor selection):
        // same first-wins remap. The merged look resolves from the
        // winning id after the loop (see below); UINT32_MAX = none.
        if (!activeEnvTaken_ && cs.activeEnvironment != UINT32_MAX &&
            cs.activeEnvironment < clusterSlotCount &&
            nodeMap[cs.activeEnvironment] != UINT32_MAX) {
            m_hierarchy.activeEnvironment = nodeMap[cs.activeEnvironment];
            activeEnvTaken_ = true;
        }

        // (Per-cluster merge-dirty marking is gone with the synthetic
        // root: the resolve tail's ::tour::MarkAllRootsChanged marks EVERY merged
        // root, which is exactly the merge boundary now.)
    }
}

void World::UnmergePage(WorldPage& page) {
    UnmergePageImpl(page, false);
}

std::unique_ptr<WorldPage> World::DetachStreamedPage(WorldPage& page) {
    return UnmergePageImpl(page, true);
}

std::unique_ptr<WorldPage> World::UnmergePageImpl(WorldPage& page, bool streaming) {
    if (worldSceneInstances.Count() != 0)
        throw std::logic_error("cannot unmerge WorldPage during direct World instance lifetime");
    // The dynamic cluster is runtime-created state, never streamed out.
    if (page.isDynamic)
        return {};
    for (auto it = pages.begin(); it != pages.end(); ++it) {
        if (it->get() != &page)
            continue;
        RetirePageDependents(*this, page);
        const uint32_t clusterOrdinal = uint32_t(it - pages.begin());

        // 1. Mark every location entry owned by this page dead (null
        //    cluster). The derived-cache iterators (LOD chains, lightmap
        //    charts, static BVH) all skip null-cluster entries, and no
        //    live node references them after the retire below. Entries
        //    are NOT compacted — surviving world indices stay stable.
        if (streaming) {
            // Game nodes live outside the retiring subtree. Do not leave one
            // pointing into a mesh slot that a different page can inherit.
            for (auto handle : gameNodes_) {
                const auto node = ::tour::NodeHandleSlot(handle);
                const auto* row = FindMesh(m_hierarchy, node);
                if (row && row->mesh < meshLocations.size() &&
                    meshLocations[row->mesh].cluster == &page) {
                    tour::RemoveMesh(m_hierarchy, node);
                    gameMeshBindings_.erase(handle);
                }
            }
        }
        auto dropOwned = [&](auto& locs, auto& free) {
            for (size_t i = locs.size(); i-- > 0;) {
                if (locs[i].cluster != &page)
                    continue;
                if (streaming)
                    free.push_back(static_cast<uint32_t>(i));
                locs[i].cluster = nullptr;
            }
        };
        dropOwned(meshLocations, streamSlots_.meshes);
        dropOwned(materialLocations, streamSlots_.materials);
        dropOwned(lightLocations, streamSlots_.lights);
        dropOwned(cameraLocations, streamSlots_.cameras);
        dropOwned(decalLocations, streamSlots_.decals);
        ++materialTopologyRevision;

        // 2. Retire the page's merged nodes. ::tour::deleteSceneNodes does the
        //    full discipline: collect the page's subtrees, unlink doomed
        //    nodes from any SURVIVING parent (a bare ::tour::RetireNodeSlot leaves
        //    the parent's child/sibling chains pointing at dead slots),
        //    retire each slot, then rebuild the node->rows index + static
        //    cache. Survivors' node ids do not move.
        if (clusterOrdinal < pageMergedNodes.size()) {
            std::vector<uint32_t> doomed;
            doomed.reserve(pageMergedNodes[clusterOrdinal].size());
            for (::tour::NodeId node : pageMergedNodes[clusterOrdinal])
                if (node != UINT32_MAX)
                    doomed.push_back(node);
            tour::deleteSceneNodes(m_hierarchy, doomed);
            pageMergedNodes[clusterOrdinal].clear();
        }

        // 3. Drop the page's material-dedup entries (keyed by its stable
        //    pageOrdinal) so a later re-load of a fresh page cannot
        //    collide with the stale keys.
        const uint32_t ord = page.pageOrdinal;
        for (auto m = worldMatByClusterMat_.begin(); m != worldMatByClusterMat_.end();) {
            if ((m->first >> 32) == ord)
                m = worldMatByClusterMat_.erase(m);
            else
                ++m;
        }

        // 4. Erase the page + its retained node map (parallel, dense-index
        //    contract). No full resolve here — the caller rebuilds the
        //    derived caches once per settled batch.
        gpuScenePageIds.erase(&page);
        pageMergedNodes.erase(pageMergedNodes.begin() + clusterOrdinal);
        // Drop the page's BVH subtree ROOT from the parallel root list
        // (the subtree's nodes + primitives are orphaned, not compacted —
        // surviving page roots keep their node indices).
        if (clusterOrdinal < staticBvhPageRoots_.size())
            staticBvhPageRoots_.erase(staticBvhPageRoots_.begin() + clusterOrdinal);
        // Drop the page's cached draw chunk (parallel to `pages`); the next
        // RebuildDerivedCaches concatenates the survivors' chunks fresh.
        if (clusterOrdinal < pageDrawChunks_.size())
            pageDrawChunks_.erase(pageDrawChunks_.begin() + clusterOrdinal);
        // SHARED-ASSET PARKING (mirrors UnloadCluster): live external
        // refs keep the cluster's resource rows alive — park, don't
        // destroy. The fold is still retired above (parked == unloaded).
        if (page.assetRefs > 0) {
            retainedPages.push_back(std::move(*it));
            pages.erase(it);
            return {};
        }
        auto detached = std::move(*it);
        pages.erase(it);
        detached->world = nullptr;
        detached->pageOrdinal = UINT32_MAX;
        return detached;
    }
    return {};
}

void World::RebuildDerivedCaches(bool incremental) {
    // Active-environment pick: the winning id resolves the merged
    // look from the merged block table (first scene loaded wins).
    // Falls back to the first-wins authored/default copy above when
    // no scene selected a block (or the target went stale).
    if (m_hierarchy.activeEnvironment != UINT32_MAX) {
        if (const ::tour::EnvRow* row = FindEnv(m_hierarchy, m_hierarchy.activeEnvironment)) {
            m_hierarchy.environment = row->environment;
            m_hierarchy.envAuthored = true;
        } else
            m_hierarchy.activeEnvironment = UINT32_MAX;
    }

    // Layered materials: remap cluster-local layer ids to world material
    // slots. Layer ids in MaterialValues are cluster-local pool indices
    // (cook/pak domain); the GPU buffer is indexed by world materialId, so
    // each referenced layer material needs a world slot — appended here
    // when no node references it directly (the dedup loop above only
    // creates slots for node-referenced materials).
    for (uint32_t clusterOrdinal = 0; clusterOrdinal < (uint32_t)pages.size(); ++clusterOrdinal) {
        WorldPage* cluster = pages[clusterOrdinal].get();
        if (!cluster)
            continue;
        cluster->materials.forEachHandle([&](WorldPageMaterialHandle handle) {
            Material* mat = cluster->materials.get(handle);
            if (!mat || mat->values.layerMaterials.w == 0)
                return;
            if (cluster->streamedDistrict) {
                const auto source = cluster->districtLayerSources.try_emplace(
                    handle.index(), mat->values.layerMaterials);
                mat->values.layerMaterials = source.first->second;
            }
            for (int layer = 0; layer < 3; ++layer) {
                const int32_t localIdx = mat->values.layerMaterials[layer];
                if (localIdx < 0)
                    continue;
                const uint64_t matKey = (static_cast<uint64_t>(cluster->pageOrdinal) << 32) |
                                        static_cast<uint32_t>(localIdx);
                auto hit = worldMatByClusterMat_.find(matKey);
                uint32_t worldMatIdx = 0;
                if (hit != worldMatByClusterMat_.end()) {
                    worldMatIdx = hit->second;
                } else {
                    WorldPageMaterialHandle layerHandle =
                        cluster->materials.getHandle(static_cast<uint32_t>(localIdx));
                    if (layerHandle.empty())
                        continue;
                    ++materialTopologyRevision;
                    worldMatIdx =
                        PlaceLocation(materialLocations,
                                      streamSlots_.materials,
                                      MaterialLocation{.cluster = cluster, .handle = layerHandle});
                    worldMatByClusterMat_[matKey] = worldMatIdx;
                }
                mat->values.layerMaterials[layer] = static_cast<int32_t>(worldMatIdx);
            }
        });
    }

    // Material-less surfaces (Caldera strips materials) fall back to the
    // cooked "editor://default" material. Resolve its world index here, BEFORE
    // the per-material userdata/shader-family arrays are sized below, so the
    // fallback participates in those re-keys like any node-referenced
    // material. Appends a world slot on first use; a node-referenced slot
    // (or a later re-resolve) finds the existing one.
    defaultMaterialIndex = kInvalidIndex;
    if (!pages.empty() && pages[0]) {
        WorldPage* cl = pages[0].get();
        if (const std::optional<WorldPageMaterialHandle> hit =
                cl->FindMaterialByUri("editor://default")) {
            const uint32_t existing = WorldIndexOfMaterial(materialLocations, cl, *hit);
            if (existing != UINT32_MAX) {
                defaultMaterialIndex = existing;
            } else {
                defaultMaterialIndex = static_cast<uint32_t>(materialLocations.size());
                ++materialTopologyRevision;
                materialLocations.push_back(MaterialLocation{.cluster = cl, .handle = *hit});
            }
        }
    }

    // MATERIAL USERDATA RE-KEY: re-emit the captured defaults into
    // the new index layout (values keyed by the stable (owner,
    // handle) pair; unset entries read 0 — the neutral default).
    materialUserData.assign(materialLocations.size(), 0u);
    for (size_t i = 0; i < materialLocations.size(); ++i) {
        const MaterialLocation& loc = materialLocations[i];
        if (!loc.cluster || !loc.handle.valid())
            continue;
        for (const auto& [c, h, v] : oldMaterialUserData_) {
            if (c == loc.cluster && h == loc.handle) {
                materialUserData[i] = v;
                break;
            }
        }
    }

    // MATERIAL SHADER-FAMILY RE-KEY (same shape as the userdata
    // re-key above — the family assignments survive the rebuild
    // keyed by the stable (owner, handle) pair; unset entries read
    // StandardLit, the fail-safe stock pick).
    materialShaderFamily.assign(materialLocations.size(),
                                uint8_t(tour::MaterialShaderFamily::StandardLit));
    for (size_t i = 0; i < materialLocations.size(); ++i) {
        const MaterialLocation& loc = materialLocations[i];
        if (!loc.cluster || !loc.handle.valid())
            continue;
        for (const auto& [c, h, v] : oldMaterialShaderFamily_) {
            if (c == loc.cluster && h == loc.handle) {
                materialShaderFamily[i] = v;
                break;
            }
        }
    }

    // The runtime MESH entities' mirrors: the resolve wiped the
    // merged scene, so each entity's durable transform node remaps
    // through its owner's map and the mesh + material rows are
    // RE-ESTABLISHED on it (the bindings are the stable (cluster,
    // pool handle) pairs — the world indices were just rebuilt).
    // Runs BEFORE the flags/drawItems build below (it used to run
    // at the tail, which left the freshly re-mirrored entity rows
    // outside drawItems until a SECOND resolve — spawned entities
    // never reached forEachRenderItem consumers at all): every
    // iterator flag, the compact draw list, the LOD chains and the
    // static BVH now see the entity mirrors exactly like cooked
    // content. The bound material-instance HANDLE VALUE joins into
    // entityInstanceByNode for the drawItems build (the per-item
    // userdata linkage; the VALUE stays live in the pool).
    std::unordered_map<::tour::NodeId, uint64_t> entityInstanceByNode;
    for (MeshEntity& e : meshEntities) {
        if (!e.alive || !e.transformOwner || !e.meshOwner)
            continue;
        e.mergedNode = UINT32_MAX;
        // The durable node's merged id (find the owner's ordinal).
        for (size_t ci = 0; ci < pages.size(); ++ci) {
            if (pages[ci].get() != e.transformOwner || ci >= pageMergedNodes.size())
                continue;
            const auto& merged = pageMergedNodes[ci];
            if (e.clusterNode < merged.size() && merged[e.clusterNode] != UINT32_MAX)
                e.mergedNode = merged[e.clusterNode];
            break;
        }
        if (e.mergedNode == UINT32_MAX || e.mergedNode >= m_hierarchy.hierarchy.size())
            continue;
        const uint32_t worldMeshIdx = WorldIndexOfMesh(meshLocations, e.meshOwner, e.mesh);
        if (worldMeshIdx != UINT32_MAX)
            SetMesh(m_hierarchy, e.mergedNode, worldMeshIdx);
        if (e.material.valid()) {
            const uint32_t worldMatIdx =
                WorldIndexOfMaterial(materialLocations, e.materialOwner, e.material);
            if (worldMatIdx != UINT32_MAX)
                SetMaterial(m_hierarchy, e.mergedNode, worldMatIdx);
        }
        if (e.materialInstance)
            entityInstanceByNode[e.mergedNode] = e.materialInstance.value;
    }
    // (The animators' target pages persist through resolves —
    // their rest poses + cursors stand; the next Update re-flushes
    // the pose onto the rebuilt cluster scene.)

    ::tour::RebuildStaticCache(m_hierarchy);
    // Full-recalc marking at the merge boundary: EVERY root participates
    // (a flat world carries one root per merged cluster-scene root —
    // multi-root cooks, the deliberate WorldSun) so all merged globals
    // recompose from their authored locals. SKIPPED on the incremental
    // streaming path: MergePage already copied each page's authored global
    // (float + double) transforms into the merged scene, so recomputing them
    // is pure O(total) waste — the new page's globals are exact, and
    // UnmergePage only removes subtrees (never invalidates survivors).
    if (!incremental) {
        ::tour::MarkAllRootsChanged(m_hierarchy);
        ::tour::recalculateGlobalTransforms(m_hierarchy);
    }

    RefreshRuntimeSceneCaches(incremental);

    // (The mesh entities' mirrors were re-established EARLIER in
    // this resolve — before the flags/drawItems build, so their
    // rows take part in the iterator lists; see the moved block
    // above. The animators' target pages persist through
    // resolves — their rest poses + cursors stand; the next Update
    // re-flushes the pose onto the rebuilt cluster scene.)
}

namespace {
// The TRS convenience API must not silently discard authored skew or
// perspective. Reject such transforms instead of damaging their contents.
bool DecomposeNodeTrs(const glm::mat4& frame,
                      glm::vec3& position,
                      glm::quat& rotation,
                      glm::vec3& scale) {
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; ++row)
            if (!std::isfinite(frame[col][row]))
                return false;
    glm::vec3 skew{};
    glm::vec4 perspective{};
    if (!glm::decompose(frame, scale, rotation, position, skew, perspective))
        return false;
    if (glm::length(skew) > 1e-4f ||
        glm::length(perspective - glm::vec4(0.f, 0.f, 0.f, 1.f)) > 1e-4f)
        return false;
    return std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z) &&
           std::isfinite(scale.x) && std::isfinite(scale.y) && std::isfinite(scale.z) &&
           std::isfinite(rotation.x) && std::isfinite(rotation.y) && std::isfinite(rotation.z) &&
           std::isfinite(rotation.w);
}

bool FiniteVec3(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

} // namespace

bool World::SetNodePosition(::tour::NodeHandle node, const glm::vec3& position) {
    if (!::tour::NodeHandleValid(m_hierarchy, node) || !FiniteVec3(position))
        return false;
    glm::mat4 frame = m_hierarchy.localTransform[::tour::NodeHandleSlot(node)];
    frame[3] = glm::vec4(position, 1.0f);
    return tour::SetLocalTransform(m_hierarchy, node, frame);
}

bool World::SetNodeRotation(::tour::NodeHandle node, const glm::quat& rotation) {
    const float lengthSq = glm::dot(rotation, rotation);
    if (!::tour::NodeHandleValid(m_hierarchy, node) || !std::isfinite(lengthSq) ||
        lengthSq < 1e-12f)
        return false;
    glm::vec3 position{}, scale{};
    glm::quat previous{};
    if (!DecomposeNodeTrs(
            m_hierarchy.localTransform[::tour::NodeHandleSlot(node)], position, previous, scale))
        return false;
    const glm::mat4 frame = glm::translate(glm::mat4(1.0f), position) *
                            glm::mat4_cast(glm::normalize(rotation)) *
                            glm::scale(glm::mat4(1.0f), scale);
    return tour::SetLocalTransform(m_hierarchy, node, frame);
}

bool World::SetNodeScale(::tour::NodeHandle node, const glm::vec3& scale) {
    if (!::tour::NodeHandleValid(m_hierarchy, node) || !FiniteVec3(scale))
        return false;
    glm::vec3 position{}, previousScale{};
    glm::quat rotation{};
    if (!DecomposeNodeTrs(m_hierarchy.localTransform[::tour::NodeHandleSlot(node)],
                          position,
                          rotation,
                          previousScale))
        return false;
    const glm::mat4 frame = glm::translate(glm::mat4(1.0f), position) * glm::mat4_cast(rotation) *
                            glm::scale(glm::mat4(1.0f), scale);
    return tour::SetLocalTransform(m_hierarchy, node, frame);
}

::tour::NodeHandle World::AddNode(const glm::mat4& localFrame, ::tour::NodeHandle parent) {
    // Explicit parenting ONLY (the flat-world contract): an omitted or
    // invalid-by-value parent spawns ROOT-LEVEL; a live parent links the
    // child under it (addNode maintains the child/sibling chains) with
    // the caller's frame PARENT-RELATIVE. A dead/stale parent HANDLE is
    // a generation-checked refusal, never a silent root spawn.
    int parentSlot = -1;
    if (parent != ::tour::kNodeInvalidHandle) {
        if (!::tour::NodeHandleValid(m_hierarchy, parent))
            return ::tour::kNodeInvalidHandle;
        parentSlot = int(::tour::NodeHandleSlot(parent));
    }
    const int level = parentSlot >= 0 ? m_hierarchy.hierarchy[size_t(parentSlot)].level + 1 : 0;
    const int node = addNode(m_hierarchy, parentSlot, level);
    if (node < 0)
        return ::tour::kNodeInvalidHandle;
    // Preserve the ABA guarantee even across the legacy full-scene
    // resolve: its replacement Scene may reuse the same slot number.
    uint32_t& highWater = gameSlotGeneration_[::tour::NodeId(node)];
    const uint32_t sceneGeneration = ::tour::NodeGenerationOf(m_hierarchy, ::tour::NodeId(node));
    const uint32_t generation = std::max(highWater + 1u, sceneGeneration);
    if (generation >= tour::kNodeGenMask) {
        ::tour::RetireNodeSlot(m_hierarchy, ::tour::NodeId(node));
        return ::tour::kNodeInvalidHandle;
    }
    highWater = generation;
    m_hierarchy.nodeGeneration[size_t(node)] = tour::kNodeSlotAliveBit | generation;
    const ::tour::NodeHandle handle = ::tour::MakeNodeHandle(m_hierarchy, ::tour::NodeId(node));
    gameNodes_.insert(handle);
    if (!gpuSceneGameNodeRegistration)
        gpuSceneGameNodeRegistration = nextGpuScenePageId++;
    (void)tour::SetLocalTransform(m_hierarchy, handle, localFrame);
    // Root-level nodes carry the frame as their global directly; a
    // parented node recomposes through the ordinary recalc below.
    if (parentSlot < 0) {
        m_hierarchy.globalTransform[size_t(node)] = localFrame;
        ::tour::markAsChanged(m_hierarchy, node);
    } else {
        ::tour::markAsChanged(m_hierarchy, node); // recompose under the parent chain
    }
    RefreshRuntimeSceneCaches();
    return handle;
}

bool World::RemoveNode(::tour::NodeHandle handle) {
    if (!IsGameNode(handle))
        return false;
    const ::tour::NodeId node = ::tour::NodeHandleSlot(handle);
    // Only unowned game nodes can be removed through this entry point:
    // authored/cluster nodes are managed by their scene owners.
    for (const auto& maps : pageMergedNodes)
        for (const ::tour::NodeId source : maps)
            if (source == node)
                return false;
    for (const MeshEntity& entity : meshEntities)
        if (entity.alive && entity.mergedNode == node)
            return false;
    for (const AudioSourceEntity& entity : audioEntities)
        if (entity.alive && entity.mergedNode == node)
            return false;
    ::tour::deleteSceneNodes(m_hierarchy, {node});
    gameNodes_.erase(handle);
    gameMeshBindings_.erase(handle);
    RefreshRuntimeSceneCaches();
    return true;
}

// Rebuild runtime draw/cull caches after in-place node or component
// edits without invoking the destructive cluster resolve.
void World::RefreshRuntimeSceneCaches(bool streamedBatch) {
    std::unordered_map<::tour::NodeId, uint64_t> entityInstanceByNode;
    for (const MeshEntity& entity : meshEntities)
        if (entity.alive && entity.mergedNode != UINT32_MAX && entity.materialInstance)
            entityInstanceByNode[entity.mergedNode] = entity.materialInstance.value;
    // Build the per-node iterator flags from the resolved scene: renderable
    // nodes are those carrying a mesh; material drives Opaque vs Transparent.
    // Hidden subtrees (Clarisse-style visibility overrides) are excluded:
    // they keep None so no pass iterates them (see drawItems below).
    // TEST RIG (see the CastVolumetricShadow site below): parsed
    // once at the cook, before the loop.
    const bool sFogShadowMarkAllTestRig = [] {
        const char* e = std::getenv("TOURMALINE_FOG_SHADOW_MARK_ALL");
        return e && std::atoi(e) != 0;
    }();
    flags.assign(m_hierarchy.hierarchy.size(), IteratorFlagBit_None);
    // Stable slots in surviving cooked pages retain their classifications.
    // Reuse the same cached draw chunks used below, never the flags at an
    // old node index (a detached page can donate that slot in this batch).
    if (streamedBatch) {
        for (size_t i = 0; i < std::min(pages.size(), pageDrawChunks_.size()); ++i) {
            const auto& chunk = pageDrawChunks_[i];
            if (pages[i] && !pages[i]->isDynamic && chunk.built)
                for (const auto& item : chunk.items)
                    if (item.node < flags.size())
                        flags[item.node] = item.flags;
        }
    }
    for (const ::tour::MeshRow& row : m_hierarchy.tables.meshes) {
        const ::tour::NodeId node = row.node;
        if (node >= flags.size() || flags[node] != IteratorFlagBit_None)
            continue;
        if (!::tour::IsVisibleNode(m_hierarchy, int(node)))
            continue;

        IteratorFlags f = static_cast<IteratorFlags>(IteratorFlagBit_Renderable) |
                          static_cast<IteratorFlags>(IteratorFlagBit_StaticVertexFmt);
        if (::tour::IsStaticNode(m_hierarchy, (int)node))
            f |= static_cast<IteratorFlags>(IteratorFlagBit_Static);
        // The coarse fog-tile caster mark (scene-owned, material-
        // independent - see the bit's note): large occluders the
        // dedicated volumetric shadow pass renders. TEST RIG
        // (TOURMALINE_FOG_SHADOW_MARK_ALL=1, the headless A/B
        // override - the editor's per-node checkbox is the
        // authoring surface, this only exists so the tile machinery
        // is validatable without authored content): mark EVERY
        // opaque surface caster as a volumetric caster too.
        if (::tour::IsCastsVolumetricShadowNode(m_hierarchy, int(node)) ||
            (sFogShadowMarkAllTestRig && FindMaterial(m_hierarchy, node) != nullptr))
            f |= static_cast<IteratorFlags>(IteratorFlagBit_CastVolumetricShadow);

        // Material-driven classification. Falls back to Opaque if node has
        // no material (e.g. default).
        if (const ::tour::MaterialRow* matRow = FindMaterial(m_hierarchy, node)) {
            uint32_t matIdx = matRow->material;
            if (matIdx < materialLocations.size()) {
                const MaterialLocation& loc = materialLocations[matIdx];
                if (loc.cluster && loc.handle.valid()) {
                    if (auto* mat = loc.cluster->materials.get(loc.handle)) {
                        if (mat->isTransparent())
                            f |= static_cast<IteratorFlags>(IteratorFlagBit_Transparent);
                        else {
                            f |= static_cast<IteratorFlags>(IteratorFlagBit_Opaque);
                            // Cook-classified non-casters (decal overlays,
                            // see SMVK_materials_shadows) drop out of the
                            // shadow passes only; Opaque keeps them in the
                            // depth prepass / main view.
                            if (mat->castsShadows)
                                f |= static_cast<IteratorFlags>(IteratorFlagBit_CastShadow);

                            // Masked (cutout) still casts shadow but via alpha-tested path.
                            // Transparent (BLEND) does not cast: full-quad depth would
                            // darken behind glass/foliage. Shadow passes additionally
                            // filter Opaque so this flag is defense-in-depth.
                            if (mat->isCutout())
                                f |= static_cast<IteratorFlags>(IteratorFlagBit_Masked);
                        }
                    } else {
                        f |= static_cast<IteratorFlags>(IteratorFlagBit_Opaque) |
                             static_cast<IteratorFlags>(IteratorFlagBit_CastShadow);
                    }
                } else {
                    f |= static_cast<IteratorFlags>(IteratorFlagBit_Opaque) |
                         static_cast<IteratorFlags>(IteratorFlagBit_CastShadow);
                }
            } else {
                f |= static_cast<IteratorFlags>(IteratorFlagBit_Opaque) |
                     static_cast<IteratorFlags>(IteratorFlagBit_CastShadow);
            }
        } else {
            f |= static_cast<IteratorFlags>(IteratorFlagBit_Opaque) |
                 static_cast<IteratorFlags>(IteratorFlagBit_CastShadow);
        }

        flags[node] = f;
    }

    // Compact draw list for the hot-pass iterator (forEachRenderItem): one
    // entry per renderable node with mesh + material indices precomputed.
    // Pages never share hierarchy and materials are PER-PAGE (contiguous
    // world material ranges assigned in merge order), so the material sort
    // decomposes into per-page chunks concatenated in ordinal order. Cooked
    // pages sort + cache their chunk once; the dynamic page (runtime
    // entities) is rebuilt every batch.
    drawItems.clear();
    drawItems.reserve(m_hierarchy.tables.meshes.size());
    flagLists.clear();
    if (pageDrawChunks_.size() < pages.size())
        pageDrawChunks_.resize(pages.size());
    for (uint32_t i = 0; i < (uint32_t)pages.size(); ++i) {
        WorldPage* cluster = pages[i].get();
        if (!cluster)
            continue;
        PageDrawChunk& chunk = pageDrawChunks_[i];
        if (cluster->isDynamic || !chunk.built) {
            chunk.items = BuildPageDrawChunk(*cluster, i, entityInstanceByNode);
            chunk.built = true;
        }
        drawItems.insert(drawItems.end(), chunk.items.begin(), chunk.items.end());
    }
    // Gameplay-owned nodes are NOT page-merged (their mesh rows live on the
    // merged scene directly via NodeRef::SetMesh), so the page loop above
    // misses them. Append them so the renderer and the GPU-scene synchronizer
    // reconcile them under their stable World-owned identities.
    for (::tour::NodeHandle handle : gameNodes_) {
        if (!IsGameNode(handle))
            continue;
        const ::tour::NodeId node = ::tour::NodeHandleSlot(handle);
        if (node >= flags.size() || !(flags[node] & IteratorFlagBit_Renderable))
            continue;
        const ::tour::MeshRow* wrow = FindMesh(m_hierarchy, node);
        if (!wrow)
            continue;
        const ::tour::MaterialRow* matRow = FindMaterial(m_hierarchy, node);
        uint64_t instanceLink = 0;
        if (const auto it = entityInstanceByNode.find(node); it != entityInstanceByNode.end())
            instanceLink = it->second;
        RenderItem item{};
        item.node = node;
        item.mesh = wrow->mesh;
        item.material = matRow ? matRow->material : defaultMaterialIndex;
        item.flags = flags[node];
        item.materialInstance = instanceLink;
        item.psoClass = PsoClassFor(item);
        drawItems.push_back(item);
    }
    // Each cached page is already ordered. A small arriving district
    // should not trigger another stable sort of the entire pinned scene.
    const auto byPso = [](const RenderItem& a, const RenderItem& b) {
        return a.psoClass == b.psoClass ? a.material < b.material : a.psoClass < b.psoClass;
    };
    const auto suffix = std::is_sorted_until(drawItems.begin(), drawItems.end(), byPso);
    if (suffix != drawItems.end()) {
        std::stable_sort(suffix, drawItems.end(), byPso);
        std::inplace_merge(drawItems.begin(), suffix, drawItems.end(), byPso);
    }
    // Per-bin contiguous offsets: psoBinOffset_[c]..psoBinOffset_[c+1] is
    // class c's range (sentinel psoBinOffset_[17] == drawItems.size()).
    RebuildPsoBinOffsets();
    // SoA flags mirror, rebuilt AFTER the sort so index i means the
    // same item in both arrays (the SIMD scan in ItemIndicesFor
    // walks this column).
    itemFlags.clear();
    itemFlags.reserve(drawItems.size());
    for (const RenderItem& item : drawItems)
        itemFlags.push_back(item.flags);

    RebuildLodChains();
    RebuildLightmapChartTable();
    // The cooked-tree adoption lane: adopt when a fresh pak cluster
    // carries the static-cull section and nothing diverged since the
    // cook, else the ordinary rebuild (see RefreshStaticBvh).
    RefreshStaticBvh();
    ++gpuSceneTopologyRevision; // authored/runtime topology or binding remap
    dirtyCull = true;
}

std::vector<World::RenderItem> World::BuildPageDrawChunk(
    WorldPage& page,
    uint32_t ordinal,
    const std::unordered_map<::tour::NodeId, uint64_t>& entityInstanceByNode) {
    // The dynamic page's renderable rows normally live on the MERGED scene
    // as entity mirrors (the cross-cluster mesh binding rides the
    // MeshEntity). The durable dyn-scene mesh table is ALSO honored for the
    // direct-authoring style — RuntimeProcedurals writes rows onto
    // dyn.scene.tables.meshes without an entity mirror — otherwise those
    // meshes never reach drawItems and neither raster path draws them. The
    // two sources are disjoint (entity mirrors carry their rows on the
    // merged scene, not on this page's own table), so there is no double draw.
    if (ordinal >= pageMergedNodes.size())
        return {};
    const std::vector<::tour::NodeId>& nodeMap = pageMergedNodes[ordinal];
    std::vector<RenderItem> chunk;
    if (page.isDynamic)
        chunk.reserve(meshEntities.size() + page.m_hierarchy.tables.meshes.size());
    else
        chunk.reserve(page.m_hierarchy.tables.meshes.size());
    for (const ::tour::MeshRow& crow : page.m_hierarchy.tables.meshes) {
        if (crow.node >= nodeMap.size() || nodeMap[crow.node] == UINT32_MAX)
            continue;
        const ::tour::NodeId node = nodeMap[crow.node];
        if (node >= flags.size())
            continue;
        if (!::tour::IsVisibleNode(m_hierarchy, int(node)))
            continue; // hidden override: not drawn, not picked, not baked-listed
        const ::tour::MeshRow* wrow = FindMesh(m_hierarchy, node);
        if (!wrow)
            continue;
        const ::tour::MaterialRow* matRow = FindMaterial(m_hierarchy, node);
        uint64_t instanceLink = 0;
        if (const auto it = entityInstanceByNode.find(node); it != entityInstanceByNode.end())
            instanceLink = it->second;
        chunk.push_back(RenderItem{
            .node = node,
            .mesh = wrow->mesh,
            .material = matRow ? matRow->material : defaultMaterialIndex,
            .flags = flags[node],
            .materialInstance = instanceLink,
        });
    }
    if (page.isDynamic) {
        for (const MeshEntity& e : meshEntities) {
            if (!e.alive || e.mergedNode == UINT32_MAX || e.mergedNode >= flags.size())
                continue;
            if (!::tour::IsVisibleNode(m_hierarchy, int(e.mergedNode)))
                continue;
            const ::tour::MeshRow* wrow = FindMesh(m_hierarchy, e.mergedNode);
            if (!wrow)
                continue;
            const ::tour::MaterialRow* matRow = FindMaterial(m_hierarchy, e.mergedNode);
            uint64_t instanceLink = 0;
            if (const auto it = entityInstanceByNode.find(e.mergedNode);
                it != entityInstanceByNode.end())
                instanceLink = it->second;
            chunk.push_back(RenderItem{
                .node = e.mergedNode,
                .mesh = wrow->mesh,
                .material = matRow ? matRow->material : defaultMaterialIndex,
                .flags = flags[e.mergedNode],
                .materialInstance = instanceLink,
            });
        }
    }
    for (RenderItem& item : chunk)
        item.psoClass = PsoClassFor(item);
    std::stable_sort(chunk.begin(), chunk.end(), [](const RenderItem& a, const RenderItem& b) {
        if (a.psoClass != b.psoClass)
            return a.psoClass < b.psoClass;
        return a.material < b.material;
    });
    return chunk;
}

uint8_t World::PsoClassFor(const RenderItem& item) const {
    // Transparent (BLEND) is a separate pass, never a raster bin: class 16.
    if ((item.flags & tour::IteratorFlagBit_Transparent) != 0)
        return 16u;
    // Raster bins 0-7 (doubleSided | masked | projectLit), plus bit 3 for
    // the shadow-caster split: classes 8-15 are the CastShadow subset, a
    // contiguous raw range the shadow pass walks without a per-item test.
    uint8_t c = 0;
    if ((item.flags & tour::IteratorFlagBit_Masked) != 0)
        c |= 2u;
    if (const Material* mat = GetMaterial(item.material)) {
        if (mat->doubleSided)
            c |= 1u;
    }
    if (ShaderFamilyOf(item.material) == tour::MaterialShaderFamily::ProjectLit)
        c |= 4u;
    if ((item.flags & tour::IteratorFlagBit_CastShadow) != 0)
        c |= 8u;
    return c;
}

void World::RebuildPsoBinOffsets() {
    psoBinOffset_.fill(0);
    for (const RenderItem& item : drawItems)
        psoBinOffset_[item.psoClass + 1]++;
    for (uint32_t c = 1; c < psoBinOffset_.size(); ++c)
        psoBinOffset_[c] += psoBinOffset_[c - 1];
}

void World::RebuildDrawOrder() {
    // Direct editor mesh edits can remove and restore the same number
    // of rows and reorder pick candidates without a full scene resolve.
    InvalidateMeshBounds();
    for (RenderItem& item : drawItems)
        item.psoClass = PsoClassFor(item);
    std::stable_sort(
        drawItems.begin(), drawItems.end(), [](const RenderItem& a, const RenderItem& b) {
            if (a.psoClass != b.psoClass)
                return a.psoClass < b.psoClass;
            return a.material < b.material;
        });
    RebuildPsoBinOffsets();
    // Rebuild the flags SoA mirror in the new order (ItemIndicesFor walks it
    // by index, so index i must mean the same item in both arrays).
    itemFlags.clear();
    itemFlags.reserve(drawItems.size());
    for (const RenderItem& item : drawItems)
        itemFlags.push_back(item.flags);
    flagLists.clear();
}

StaticMesh* World::GetMesh(uint32_t meshIndex) {
    if (meshIndex >= meshLocations.size())
        return nullptr;

    const MeshLocation& loc = meshLocations[meshIndex];
    if (loc.cluster == nullptr || !loc.handle.valid())
        return nullptr;

    return loc.cluster->staticMeshes.get(loc.handle);
}

const StaticMesh* World::GetMesh(uint32_t meshIndex) const {
    if (meshIndex >= meshLocations.size())
        return nullptr;

    const MeshLocation& loc = meshLocations[meshIndex];
    if (loc.cluster == nullptr || !loc.handle.valid())
        return nullptr;

    return loc.cluster->staticMeshes.get(loc.handle);
}

const ImpostorProxy* World::GetImpostorProxy(uint32_t meshIndex) const {
    if (meshIndex >= meshLocations.size())
        return nullptr;
    const MeshLocation& loc = meshLocations[meshIndex];
    if (loc.cluster == nullptr || !loc.handle.valid())
        return nullptr;
    return loc.cluster->GetImpostorProxy(loc.handle);
}

void World::MarkMaterialDirty(uint32_t materialIndex) {
    if (materialIndex >= materialLocations.size())
        return;
    ++materialValueRevision;
    if (dirtyMaterialFlags_.size() < materialLocations.size())
        dirtyMaterialFlags_.resize(materialLocations.size(), uint8_t(0));
    if (!dirtyMaterialFlags_[materialIndex]) {
        dirtyMaterialFlags_[materialIndex] = 1;
        dirtyMaterialSlots_.push_back(materialIndex);
    }
}

std::vector<uint32_t> World::TakeMaterialDirtySlots() {
    std::vector<uint32_t> out;
    out.swap(dirtyMaterialSlots_);
    for (uint32_t index : out)
        if (index < dirtyMaterialFlags_.size())
            dirtyMaterialFlags_[index] = 0;
    return out;
}

Material* World::GetMaterial(uint32_t materialIndex) {
    if (materialIndex >= materialLocations.size())
        return nullptr;

    const MaterialLocation& loc = materialLocations[materialIndex];
    if (loc.cluster == nullptr || !loc.handle.valid())
        return nullptr;

    Material* result = loc.cluster->materials.get(loc.handle);
    if (result)
        MarkMaterialDirty(materialIndex);
    return result;
}

const Material* World::GetMaterial(uint32_t materialIndex) const {
    if (materialIndex >= materialLocations.size())
        return nullptr;

    const MaterialLocation& loc = materialLocations[materialIndex];
    if (loc.cluster == nullptr || !loc.handle.valid())
        return nullptr;

    return loc.cluster->materials.get(loc.handle);
}

const LodInfo* World::GetLodInfo(uint32_t meshIndex) const {
    if (meshIndex >= meshLodInfos.size())
        return nullptr;
    return &meshLodInfos[meshIndex];
}

// Resolve every world mesh's cooked "/lodN" chain once (called at the
// end of ResolveAndFixup_pages; hot paths below only index the
// cache). Sibling URIs are composed into the frame arena and consumed
// immediately; only resolved MeshLocations + errors are stored.
// Shader LODs are NOT stamped here: the shading program is resolved
// per (level, material) at draw time (see UseVertexLitShaderAt), so
// materials program their own far-level shading via ShaderLodPolicy.
void World::RebuildLodChains() {
    lodChains.clear();
    lodChains.resize(meshLocations.size());
    lodChainStats = {};
    InvalidateLodCache();
    // A corrupt/missing AABB must not be advertised to GPU instance
    // culling as complete conservative bounds.
    const auto validBounds = [](const glm::vec3& mn, const glm::vec3& mx) {
        for (int a = 0; a < 3; ++a)
            if (!std::isfinite(mn[a]) || !std::isfinite(mx[a]) || mn[a] > mx[a])
                return false;
        return true;
    };
    for (uint32_t i = 0; i < (uint32_t)meshLocations.size(); ++i) {
        LodChain& chain = lodChains[i];
        const MeshLocation& lod0 = meshLocations[i];
        if (lod0.cluster == nullptr || !lod0.handle.valid())
            continue;
        LodChain::Level baseLevel{lod0, 0.0f};
        if (const StaticMesh* baseMesh = lod0.cluster->staticMeshes.get(lod0.handle)) {
            baseLevel.boundsMin = baseMesh->geometry.aabbMin;
            baseLevel.boundsMax = baseMesh->geometry.aabbMax;
            baseLevel.boundsKnown = validBounds(baseLevel.boundsMin, baseLevel.boundsMax);
        }
        chain.levels.push_back(baseLevel);
        const StringViewT base = BaseMeshUriForLod(lod0.cluster->GetMeshUri(lod0.handle));
        if (base.empty())
            continue;
        for (uint32_t li = 1; li < 16; ++li) {
            const StringViewT uri = LodSiblingUri(base, li);
            bool found = false;
            float err = 0.0f;
            bool shadowOnly = false;
            for (const auto& clusterPtr : pages) {
                if (!clusterPtr)
                    continue;
                if (auto hit = clusterPtr->GetMeshLod(uri)) {
                    err = hit->simplifyError;
                    shadowOnly = hit->shadowOnly;
                    found = true;
                    break;
                }
            }
            if (!found)
                break;
            auto meshHit = ResolveMeshAcrossClusters(uri);
            if (!meshHit || meshHit->cluster == nullptr || !meshHit->handle.valid()) {
                // Geometry streaming: metadata registered but no
                // pool mesh - a DEFERRED sibling. The old code broke
                // the chain here, which would strand every RESIDENT
                // level beyond the gap (LOD0 + pinned LOD3 with
                // LOD1/LOD2 deferred would leave LOD3 unreachable).
                // Append the deferred level (invalid mesh,
                // resident=false) and CONTINUE - the picker compacts
                // the resident subset, the demand pass sees the
                // full chain.
                LodChain::Level deferred{MeshLocation{}, err, false};
                deferred.shadowOnly = shadowOnly;
                for (const auto& clusterPtr : pages) {
                    if (!clusterPtr)
                        continue;
                    if (const auto* record = clusterPtr->FindDeferredMeshLod(uri)) {
                        deferred.boundsMin = record->src.aabbMin;
                        deferred.boundsMax = record->src.aabbMax;
                        deferred.boundsKnown = validBounds(deferred.boundsMin, deferred.boundsMax);
                        break;
                    }
                }
                chain.levels.push_back(deferred);
                chain.anyDeferred = true;
                continue;
            }
            LodChain::Level resident{*meshHit, err, true};
            resident.shadowOnly = shadowOnly;
            if (const StaticMesh* levelMesh = meshHit->cluster->staticMeshes.get(meshHit->handle)) {
                resident.boundsMin = levelMesh->geometry.aabbMin;
                resident.boundsMax = levelMesh->geometry.aabbMax;
                resident.boundsKnown = validBounds(resident.boundsMin, resident.boundsMax);
            }
            chain.levels.push_back(resident);
        }
        if (chain.levels.size() > 1) {
            ++lodChainStats.meshes;
            lodChainStats.siblings += uint32_t(chain.levels.size() - 1);
        }
    }
}

// ---------------------------------------------------------------------------
// Per-node LOD decision cache (full rate by default, halfrate parity
// opt-out; see world.h).
// ---------------------------------------------------------------------------

void World::InvalidateLodCache() {
    nodeLod_.clear();
    nodeLodStamp_.clear();
    nodeLodCountFrame_.clear();
    lodStatDraws_ = 0;
    lodStatSwitched_ = 0;
    lodTick_ = 0;
    lodLastFrameId_ = ~uint64_t(0);
}

uint32_t World::LodIndexForNode(::tour::NodeId node,
                                uint32_t worldMesh,
                                const LodFrameInputs& inputs) const {
    // Frame rollover: adopt this frame's inputs, tick the parity,
    // reset the per-frame decision stats (see the header block).
    if (inputs.frameId != lodLastFrameId_) {
        lodLastFrameId_ = inputs.frameId;
        lodInputs_ = inputs;
        ++lodTick_;
        lodStatDraws_ = 0;
        lodStatSwitched_ = 0;
    }
    if (node < 0)
        return 0;
    const uint32_t n = node;
    if (n >= nodeLod_.size()) {
        nodeLod_.assign(m_hierarchy.hierarchy.size(), 0);
        nodeLodStamp_.assign(m_hierarchy.hierarchy.size(), 0);
    }
    if (n >= nodeLod_.size())
        return 0; // node outside the graph
    const bool computedThisFrame = nodeLodStamp_[n] == inputs.frameId;
    if (!computedThisFrame) {
        // Full rate (default): every node recomputes every frame.
        // Halfrate: parity split — half the nodes per frame.
        const bool refreshDue = lodFullRate || (lodTick_ & 1) == (n & 1);
        const bool hasOld = nodeLodStamp_[n] != 0;
        if (refreshDue || !hasOld) {
            // Hysteresis anchors on the node's live level: the stale
            // cached value is the current state the band makes sticky.
            // The instance's own world scale turns the MESH-LOCAL
            // sibling errors into world errors at the pick (the
            // serialized errors are scale-free by design).
            const float instanceScale = (n < m_hierarchy.globalTransform.size())
                                            ? MaxScaleOfMatrix(m_hierarchy.globalTransform[n])
                                            : 1.0f;
            nodeLod_[n] = static_cast<uint8_t>(
                SelectLodIndex(worldMesh,
                               LodDistanceForNode(node, worldMesh, lodInputs_.eye),
                               lodInputs_.viewportHeight,
                               lodInputs_.fovY,
                               lodInputs_.pixelBudget,
                               nodeLod_[n],
                               instanceScale,
                               lodInputs_.hysteresis));
            nodeLodStamp_[n] = inputs.frameId;
            // Geometry streaming (the DESIRED half of the
            // desired/resident/drawn triad): over chains with
            // deferred siblings, run the SAME selection over the
            // FULL chain (deferred levels included) and record every
            // non-resident level the camera actually wants. This is
            // the streamer's entire demand signal - the sharpest
            // (lowest) miss per mesh wins, drained between frames by
            // ConsumeLodDemand. Chains without deferred siblings
            // skip this entirely (their hot path is unchanged).
            if (worldMesh < lodChains.size() && lodChains[worldMesh].anyDeferred) {
                const LodChain& chain = lodChains[worldMesh];
                const uint32_t nl = (uint32_t)std::min<size_t>(chain.levels.size(), 16);
                if (nl > 1) {
                    float allErrors[16];
                    for (uint32_t l = 0; l < nl; ++l)
                        allErrors[l] = chain.levels[l].error * instanceScale;
                    const float dist = LodDistanceForNode(node, worldMesh, lodInputs_.eye);
                    if (dist > 0.0f && lodInputs_.pixelBudget >= 0.0f) {
                        const uint32_t desired =
                            SelectLodIndexForDistance(allErrors,
                                                      nl,
                                                      dist,
                                                      lodInputs_.viewportHeight,
                                                      lodInputs_.fovY,
                                                      lodInputs_.pixelBudget,
                                                      nodeLod_[n],
                                                      lodInputs_.hysteresis);
                        for (uint32_t l = (desired > kLodDemandPrefetchLevels
                                               ? desired - kLodDemandPrefetchLevels
                                               : 0);
                             l <= desired;
                             ++l) {
                            if (!chain.levels[l].resident) {
                                auto it = lodDemand_.find(worldMesh);
                                if (it == lodDemand_.end() || l < it->second)
                                    lodDemand_[worldMesh] = l;
                                // keep walking the prefetch window:
                                // the finest miss wins the entry
                            } else if (lodTouchTracking_) {
                                // RESIDENT but desired (typically the
                                // promoted level the hysteresis band
                                // has not switched the draws to yet):
                                // TOUCH it - the eviction idle clock
                                // must never expire a level the camera
                                // still wants (the evict/re-promote
                                // ping-pong otherwise cycles it every
                                // idleFrames frames for nothing).
                                lodDrawnSet_.insert((uint64_t(worldMesh) << 32) | l);
                            }
                        }
                    }
                }
            }
        }
    }
    // Per-frame decision stats: count the node ONCE per frame (the
    // first leg to ask - filter, prepass, shadow, direct, motion -
    // marks it; every later leg reads the cache and skips the count).
    // A separate mark from nodeLodStamp_: halfrate parity-skips do
    // NOT stamp the decision but still SERVE (and count) the stale
    // level this frame.
    if (nodeLodCountFrame_.size() != nodeLod_.size())
        nodeLodCountFrame_.assign(nodeLod_.size(), ~uint64_t(0));
    if (n < nodeLodCountFrame_.size() && nodeLodCountFrame_[n] != inputs.frameId) {
        nodeLodCountFrame_[n] = inputs.frameId;
        ++lodStatDraws_;
        if (nodeLod_[n] > 0)
            ++lodStatSwitched_;
    }
    // Geometry streaming: record the SERVED level (computed or
    // cache-served) as a touch - the streamer's promote registry
    // only evicts what nothing drew AND nothing demanded within the
    // idle window. Packed mesh<<32|level; the set drains between
    // frames. Zero cost when streaming is off (tracking unarmed).
    if (lodTouchTracking_)
        lodDrawnSet_.insert((uint64_t(worldMesh) << 32) | nodeLod_[n]);
    return nodeLod_[n];
}

float World::LodDistanceForNode(::tour::NodeId node,
                                uint32_t worldMesh,
                                const glm::vec3& eye) const {
    const auto originDistance = [&]() {
        if (node < 0 || (uint32_t)node >= m_hierarchy.globalTransform.size())
            return 0.0f;
        return glm::length(glm::vec3(m_hierarchy.globalTransform[(uint32_t)node][3]) - eye);
    };
    const StaticMesh* m = GetMesh(worldMesh);
    if (!m || node < 0 || (uint32_t)node >= m_hierarchy.globalTransform.size())
        return originDistance();
    const glm::mat4& model = m_hierarchy.globalTransform[(uint32_t)node];
    // Match the GPU-scene work-select distance exactly
    // (gpu_scene_work_select.cs.hlsl): center = model * aabbCenter,
    // radius = halfDiagonal * maxColumnScale. The max column length is the
    // tightest cheap bound (exact for pure rotation / pure scale / uniform
    // scale+rotation; only slightly under the max singular value for
    // rotated non-uniform scale, which we accept). The shared LOD selection
    // must feed IDENTICAL distance to both legs.
    //
    // FUTURE (not implemented): the tight AND always-conservative radius is
    // sigma_max (largest singular value of the 3x3 basis) * halfDiagonal.
    // Max-column is exact except for rotated non-uniform scale, where it
    // under-bounds and the LOD can switch one level coarser a touch early
    // (a potential pop). If that ever bites, replace this bound with
    // sigma_max in BOTH legs (CPU here + gpu_scene_work_select.cs.hlsl) —
    // a few extra FLOPs per instance, computed identically on both sides.
    const glm::vec3 localCenter = (m->geometry.aabbMin + m->geometry.aabbMax) * 0.5f;
    const glm::vec3 halfDiagonal = (m->geometry.aabbMax - m->geometry.aabbMin) * 0.5f;
    const float localRadius = glm::length(halfDiagonal);
    const glm::vec3 bx(model[0]), by(model[1]), bz(model[2]);
    const glm::vec3 center = glm::vec3(model * glm::vec4(localCenter, 1.0f));
    const float maxScale = std::max({glm::length(bx), glm::length(by), glm::length(bz)});
    const float radius = localRadius * maxScale;
    if (!(radius > 0.0f) || !std::isfinite(center.x + center.y + center.z) ||
        !std::isfinite(radius))
        return originDistance();
    return std::max(0.0f, glm::length(center - eye) - radius);
}

static void EnsureLodChainsCached(const World& w) {
    if (w.lodChains.size() != w.meshLocations.size())
        const_cast<World&>(w).RebuildLodChains();
}

World::LodChainStats World::CookedLodStats() const {
    EnsureLodChainsCached(*this);
    return lodChainStats;
}

uint32_t World::LodChainLength(uint32_t meshIndex) const {
    EnsureLodChainsCached(*this);
    if (meshIndex >= lodChains.size())
        return 1;
    const size_t n = lodChains[meshIndex].levels.size();
    return n == 0 ? 1 : (uint32_t)n;
}

std::optional<World::MeshLocation> World::ResolveLodMesh(uint32_t meshIndex,
                                                         uint32_t lodIndex) const {
    EnsureLodChainsCached(*this);
    if (meshIndex >= lodChains.size())
        return std::nullopt;
    const LodChain& chain = lodChains[meshIndex];
    if (lodIndex >= chain.levels.size())
        return std::nullopt;
    const MeshLocation& loc = chain.levels[lodIndex].mesh;
    if (loc.cluster == nullptr || !loc.handle.valid())
        return std::nullopt;
    return loc;
}

StaticMesh* World::GetLodMesh(uint32_t meshIndex, uint32_t lodIndex) {
    auto hit = ResolveLodMesh(meshIndex, lodIndex);
    if (!hit || hit->cluster == nullptr || !hit->handle.valid())
        return GetMesh(meshIndex); // missing sibling: fall back to LOD0
    if (StaticMesh* m = hit->cluster->staticMeshes.get(hit->handle))
        return m;
    return GetMesh(meshIndex);
}

const StaticMesh* World::CoarsestRenderableMesh(uint32_t meshIndex) const {
    EnsureLodChainsCached(*this);
    if (meshIndex < lodChains.size()) {
        const auto& levels = lodChains[meshIndex].levels;
        for (size_t end = levels.size(); end > 1; --end) {
            const auto& level = levels[end - 1];
            const auto& loc = level.mesh;
            if (level.resident && !level.shadowOnly && loc.cluster && loc.handle.valid()) {
                if (const auto* mesh = loc.cluster->staticMeshes.get(loc.handle))
                    return mesh;
            }
        }
    }
    return GetMesh(meshIndex);
}

float World::LodErrorAt(uint32_t meshIndex, uint32_t lodIndex) const {
    EnsureLodChainsCached(*this);
    if (meshIndex >= lodChains.size())
        return 0.0f;
    const LodChain& chain = lodChains[meshIndex];
    if (lodIndex >= chain.levels.size())
        return 0.0f;
    return chain.levels[lodIndex].error;
}

World::FarShading World::FarShadingAt(uint32_t meshIndex,
                                      uint32_t lodIndex,
                                      uint32_t materialIndex) const {
    EnsureLodChainsCached(*this);
    FarShading out{};
    if (meshIndex >= lodChains.size())
        return out;
    const LodChain& chain = lodChains[meshIndex];
    // Farthest level of a cooked chain only (length > 1); every other
    // level and out-of-range probes resolve default (full-lit).
    if (chain.levels.size() <= 1 || lodIndex >= chain.levels.size() ||
        lodIndex + 1 < chain.levels.size())
        return out;
    // Invalid materials resolve default (their draws are skipped
    // elsewhere, and default keeps every consumer on the base path).
    const Material* mat = GetMaterial(materialIndex);
    if (!mat)
        return out;
    // ProjectLit materials stay FULL-LIT at every level (design §9
    // "LOD"): the quality-specialized far twins are the standard
    // family's programs (the family's own spec twins do not exist),
    // so a spec'd far level would silently drop the hooks. Default
    // keeps the far level on the family's lit program (the direct
    // pick consults the family), so the effect survives to the
    // farthest LOD — the documented v1 cost.
    if (ShaderFamilyOf(materialIndex) == tour::MaterialShaderFamily::ProjectLit)
        return out;
    // Vertex-lit whole-program substitution is KILLED: the farthest level
    // never swaps to the cheap per-vertex program. It stays on the lit
    // program (with the material's quality specialization when declared),
    // so a far LOD shades exactly like LOD0 modulo the quality knobs. The
    // allowFarVertexLit flag is retained on the wire + struct but ignored
    // here — far LODs render full-lit instead of demoting.
    out.quality = mat->shaderLod.farQuality;
    return out;
}

uint32_t World::SelectLodIndex(uint32_t meshIndex,
                               float distance,
                               float viewportHeightPx,
                               float fovYRadians,
                               float maxPixelError,
                               uint32_t currentLod,
                               float instanceWorldScale,
                               float hysteresis) const {
    if (!(distance > 0.0f) || !(maxPixelError >= 0.0f))
        return 0;
    EnsureLodChainsCached(*this);
    if (meshIndex >= lodChains.size())
        return 0;
    const LodChain& chain = lodChains[meshIndex];
    if (chain.levels.size() <= 1)
        return 0;
    // SelectLodIndexForDistance walks a plain error array; the levels
    // are SoA-flavored (mesh/error/shader), so stage the errors on the
    // stack (chains are capped at 16 levels by RebuildLodChains). The
    // serialized errors are MESH-LOCAL (scale-free), so scale by the
    // INSTANCE's world scale here - per-instance exact, and immune to
    // the cross-run compounding a cook-time scaling pass had (a 0.008
    // root shrank the error 125x per re-cook and the picker served the
    // coarsest LOD centimeters from the camera).
    const float scale = (instanceWorldScale > 0.0f && std::isfinite(instanceWorldScale))
                            ? instanceWorldScale
                            : 1.0f;
    // Geometry streaming: select over the RESIDENT subset only - a
    // deferred middle sibling degrades to whichever resident
    // neighbor is in error budget (the DRAWN level of the
    // desired/resident/drawn triad; a deferred level can never be
    // selected, so every submitted draw references resident geometry
    // by construction). levelIdx maps the compacted slot back to the
    // true level index, and the hysteresis anchor (currentLod, a
    // true index - the drawn level is always resident) maps forward
    // to its compacted slot.
    float errors[16];
    uint32_t levelIdx[16];
    uint32_t nr = 0;
    uint32_t anchorSlot = 0;
    const uint32_t n = (uint32_t)std::min<size_t>(chain.levels.size(), 16);
    for (uint32_t i = 0; i < n; ++i) {
        if (!chain.levels[i].resident)
            continue;
        // Shadow-only proxy levels (the AABB box) are never selected by the
        // CPU direct-draw path: the GPU-driven shadow selector owns them (it
        // gates them on lodProjection.w == ortho). Skipping here keeps the
        // lit view correct and the direct-draw shadow at its meshopt coarsest.
        if (chain.levels[i].shadowOnly)
            continue;
        errors[nr] = chain.levels[i].error * scale;
        levelIdx[nr] = i;
        if (i == currentLod)
            anchorSlot = nr;
        ++nr;
    }
    if (nr <= 1)
        return 0;
    return levelIdx[SelectLodIndexForDistance(errors,
                                              nr,
                                              distance,
                                              viewportHeightPx,
                                              fovYRadians,
                                              maxPixelError,
                                              anchorSlot,
                                              hysteresis)];
}

// ---------------------------------------------------------------------------
// Geometry LOD streaming (Renderer/geometry_streamer.h): the demand
// drain + the promote orchestration. See the world.h block.
// ---------------------------------------------------------------------------

void World::ConsumeLodDemand(std::vector<std::pair<uint32_t, uint32_t>>& out) {
    out.clear();
    out.reserve(lodDemand_.size());
    for (const auto& [mesh, level] : lodDemand_)
        out.emplace_back(mesh, level);
    lodDemand_.clear();
}

void World::ConsumeLodDrawn(std::vector<std::pair<uint32_t, uint32_t>>& out) {
    out.clear();
    out.reserve(lodDrawnSet_.size());
    for (const uint64_t k : lodDrawnSet_)
        out.emplace_back(uint32_t(k >> 32), uint32_t(k & 0xFFFFFFFFu));
    lodDrawnSet_.clear();
}

void World::RecordGpuLodFeedback(uint32_t worldMesh, uint32_t drawnLod, uint32_t desiredLod) {
    if (!lodTouchTracking_)
        return;
    // The GPU selector drew this resident level - keep it idle-clock fresh.
    lodDrawnSet_.insert((uint64_t(worldMesh) << 32) | drawnLod);
    // Demand the desired (finer) level when it is not the drawn one: the
    // streamer promotes it, matching the CPU LodIndexForNode demand lane.
    if (desiredLod < drawnLod) {
        auto it = lodDemand_.find(worldMesh);
        if (it == lodDemand_.end() || desiredLod < it->second)
            lodDemand_[worldMesh] = desiredLod;
    }
}

bool World::HasDeferredLods() const {
    for (const auto& clusterPtr : pages) {
        if (clusterPtr && clusterPtr->DeferredLodCount() > 0)
            return true;
    }
    return false;
}

bool World::HasLodRecords() const {
    for (const auto& clusterPtr : pages) {
        if (clusterPtr && clusterPtr->HasLodRecords())
            return true;
    }
    return false;
}

std::optional<WorldPage::PromotedLod> World::PromoteLodLevel(uint32_t meshIndex,
                                                             uint32_t lodIndex) {
    EnsureLodChainsCached(*this);
    if (meshIndex >= lodChains.size() || meshIndex >= meshLocations.size())
        return std::nullopt;
    const LodChain& chain = lodChains[meshIndex];
    if (lodIndex >= chain.levels.size() || chain.levels[lodIndex].resident)
        return std::nullopt; // not deferred (or already promoted)
    // The sibling's uri derives from the LOD0 base exactly like
    // RebuildLodChains does (the "<base>/lodN" convention).
    const MeshLocation& lod0 = meshLocations[meshIndex];
    if (lod0.cluster == nullptr || !lod0.handle.valid())
        return std::nullopt;
    const StringViewT base = BaseMeshUriForLod(lod0.cluster->GetMeshUri(lod0.handle));
    if (base.empty())
        return std::nullopt;
    const StringViewT uri = LodSiblingUri(base, lodIndex);
    // STAGE 6 (the pager lane): a host-installed LOD page source
    // supplies the sibling's ENTRY BYTES (a pager page) — the
    // pinned whole image is then NOT needed for the promote. No
    // source / no page = the classic image-pin lane (unchanged).
    if (LodPageSourceRef()) {
        char uriBuf[1024];
        const size_t uriLen = uri.size() < sizeof(uriBuf) - 1 ? uri.size() : sizeof(uriBuf) - 1;
        std::memcpy(uriBuf, uri.data(), uriLen);
        uriBuf[uriLen] = '\0';
        std::optional<LodPagePin> pin = LodPageSourceRef()(uriBuf);
        if (pin && pin->data && pin->size) {
            std::optional<WorldPage::PromotedLod> r;
            for (const auto& clusterPtr : pages) {
                if (!clusterPtr)
                    continue;
                r = clusterPtr->PromoteDeferredMeshLodFromPage(uriBuf, pin->data, pin->size);
                if (r)
                    break;
            }
            if (pin->release)
                pin->release(); // after the synchronous upload
            if (r)
                return r;
        }
    }
    // Any cluster may hold the deferred record (the overlay rule) -
    // walk in registration order like ResolveMeshAcrossClusters.
    for (const auto& clusterPtr : pages) {
        if (!clusterPtr)
            continue;
        if (auto r = clusterPtr->PromoteDeferredMeshLod(uri))
            return r;
    }
    return std::nullopt;
}

uint64_t World::EvictLodLevel(uint32_t meshIndex, uint32_t lodIndex) {
    EnsureLodChainsCached(*this);
    if (meshIndex >= lodChains.size() || meshIndex >= meshLocations.size())
        return 0;
    const LodChain& chain = lodChains[meshIndex];
    // Only PROMOTED siblings evict (never the LOD0 base - it is the
    // scene's referenced mesh and the chain's level 0; the pinned
    // coarsest fallback has no streaming record at all, so it is
    // structurally safe too).
    if (lodIndex == 0 || lodIndex >= chain.levels.size() || !chain.levels[lodIndex].resident)
        return 0;
    const MeshLocation& lod0 = meshLocations[meshIndex];
    if (lod0.cluster == nullptr || !lod0.handle.valid())
        return 0;
    const StringViewT base = BaseMeshUriForLod(lod0.cluster->GetMeshUri(lod0.handle));
    if (base.empty())
        return 0;
    const StringViewT uri = LodSiblingUri(base, lodIndex);
    for (const auto& clusterPtr : pages) {
        if (!clusterPtr)
            continue;
        if (const uint64_t bytes = clusterPtr->EvictMeshLod(uri))
            return bytes;
    }
    return 0;
}

// Scene-wide lightmap chart transform table: every StaticMesh's
// lmChartXforms concatenated in first-seen order over meshLocations
// (LOD0) then LOD siblings, so the layout is sorted by world mesh
// index, then LOD level, then chart index. Meshes without a lightmap
// contribute nothing (their draws gate on lmChunk anyway).
void World::RebuildLightmapChartTable() {
    lmChartTable.clear();
    lmChartBase_.clear();
    auto appendMesh = [&](const MeshLocation& loc) {
        if (loc.cluster == nullptr || !loc.handle.valid())
            return;
        const LmChartKey key{loc.cluster, loc.handle.index()};
        if (lmChartBase_.contains(key))
            return; // already appended (LOD0 == chain level 0)
        const StaticMesh* m = loc.cluster->staticMeshes.get(loc.handle);
        if (!m || m->lmChartXforms.empty() || m->lmChunk == 0xFFFFFFFFu)
            return;
        lmChartBase_.emplace(key, static_cast<uint32_t>(lmChartTable.size()));
        lmChartTable.insert(lmChartTable.end(), m->lmChartXforms.begin(), m->lmChartXforms.end());
    };
    for (uint32_t i = 0; i < (uint32_t)meshLocations.size(); ++i)
        appendMesh(meshLocations[i]);
    for (uint32_t i = 0; i < (uint32_t)lodChains.size(); ++i) {
        for (const LodChain::Level& lv : lodChains[i].levels)
            appendMesh(lv.mesh);
    }
    // A per-World counter restarts at 1 on every scene load. Reusing it
    // as a GPU cache key can retain the previous world's chart transforms.
    // Assign process-unique revisions on every rebuild instead.
    static std::atomic<uint64_t> nextChartRevision{0};
    lmChartVersion = nextChartRevision.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t World::ChartOffsetFor(MeshLocation loc) const {
    if (loc.cluster == nullptr || !loc.handle.valid())
        return 0;
    const auto it = lmChartBase_.find(LmChartKey{loc.cluster, loc.handle.index()});
    return it != lmChartBase_.end() ? it->second : 0;
}

uint32_t World::ChartOffsetFor(uint32_t meshIndex, uint32_t lodIndex) const {
    EnsureLodChainsCached(*this);
    if (meshIndex < lodChains.size() && lodIndex < lodChains[meshIndex].levels.size())
        return ChartOffsetFor(lodChains[meshIndex].levels[lodIndex].mesh);
    if (meshIndex < meshLocations.size())
        return ChartOffsetFor(meshLocations[meshIndex]);
    return 0;
}

std::optional<World::MeshLocation> World::ResolveMeshAcrossClusters(StringViewT uri) const {
    for (const auto& clusterPtr : pages) {
        if (!clusterPtr)
            continue;
        if (auto hit = clusterPtr->FindMeshByUri(uri))
            return MeshLocation{.cluster = clusterPtr.get(), .handle = *hit};
    }
    return std::nullopt;
}

std::optional<World::MaterialLocation> World::ResolveMaterialAcrossClusters(StringViewT uri) const {
    for (const auto& clusterPtr : pages) {
        if (!clusterPtr)
            continue;
        if (auto hit = clusterPtr->FindMaterialByUri(uri))
            return MaterialLocation{.cluster = clusterPtr.get(), .handle = *hit};
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Static BVH for CPU frustum culling (see world.h).
// ---------------------------------------------------------------------------

void World::InvalidateStaticBvh() {
    staticBvhValid_ = false;
    sceneBoundsCacheValid_ = false;
    liveBoundsKey_ = {};
    liveBounds_ = Aabb::empty();
    subtreeMemo_ = {};
    staticBvhAdopted_ = false;
    staticBvh_.nodes.clear();
    staticBvh_.primIndices.clear();
    staticBvh_.primToNode.clear();
    staticBvhPrims_.clear();
    staticBvhPageRoots_.clear();
}

namespace {
::tour::Aabb WorldAabbForMesh(const StaticMesh* mesh, const glm::mat4& model) {
    if (!mesh)
        return ::tour::Aabb::empty();
    const auto& g = mesh->geometry;
    return ::tour::Aabb{g.aabbMin, g.aabbMax}.transformed(model);
}
} // namespace

void World::RebuildStaticBvh() {
    // The single-page cooked tree cannot cover a multi-page world: discard
    // it on the first MergePage that grows the world, then rebuild every
    // page's subtree (a one-time transition cost on the streaming path).
    if (staticBvhAdopted_ && pages.size() > 1)
        InvalidateStaticBvh();
    // A district can re-enter many times. Bound orphaned subtrees without
    // rebuilding the survivor forest at every boundary crossing.
    if (staticBvhPrims_.size() > 2 * m_hierarchy.tables.meshes.size() + 4096)
        InvalidateStaticBvh();
    EnsureLodChainsCached(*this);

    // The DIRECT world-scene-instances path (the editor's instancing lane)
    // holds no pages: rebuild the whole tree from the merged scene's mesh
    // table (the pre-streaming full fold — no per-page granularity there).
    if (pages.empty()) {
        std::vector<Partition> prims;
        prims.reserve(m_hierarchy.tables.meshes.size());
        for (const ::tour::MeshRow& row : m_hierarchy.tables.meshes) {
            const ::tour::NodeId node = row.node;
            if (!::tour::IsStaticNode(m_hierarchy, (int)node))
                continue;
            if (row.mesh >= meshLocations.size())
                continue;
            StaticMesh* base = GetMesh(row.mesh);
            if (!base)
                continue;
            const glm::mat4& model = m_hierarchy.globalTransform[node];
            ::tour::Aabb bounds = WorldAabbForMesh(base, model);
            if (row.mesh < lodChains.size()) {
                const LodChain& chain = lodChains[row.mesh];
                for (size_t li = 1; li < chain.levels.size(); ++li) {
                    const MeshLocation& loc = chain.levels[li].mesh;
                    if (!loc.cluster || !loc.handle.valid())
                        continue;
                    if (const StaticMesh* m = loc.cluster->staticMeshes.get(loc.handle))
                        bounds.expand(WorldAabbForMesh(m, model));
                }
            }
            prims.push_back(Partition{bounds, bounds.centroid(), node});
        }
        const uint32_t N = static_cast<uint32_t>(prims.size());
        staticBvh_.primIndices.resize(N);
        for (uint32_t i = 0; i < N; ++i)
            staticBvh_.primIndices[i] = i;
        staticBvh_.nodes.reserve(N * 2);
        staticBvh_.primToNode.clear();
        staticBvhPrims_ = std::move(prims);
        if (N > 0)
            buildRecursive(staticBvh_, staticBvhPrims_, 0, N, /*maxLeafSize=*/4);
        staticBvh_.primToNode.resize(N);
        for (uint32_t slot = 0; slot < N; ++slot)
            staticBvh_.primToNode[slot] = staticBvhPrims_[staticBvh_.primIndices[slot]].node;
        staticBvhPageRoots_.assign(N > 0 ? 1u : 0u, 0);
        staticBvhAdopted_ = false;
        staticBvhValid_ = true;
        return;
    }

    // Per-page incremental build: append a subtree for any page without a
    // cached subtree yet (a freshly merged page, or every page after a
    // full resolve reset the primitive list). Pages never share hierarchy,
    // so each subtree is independent and appends without rebalancing.
    if (staticBvhPageRoots_.size() < pages.size())
        staticBvhPageRoots_.resize(pages.size(), UINT32_MAX);
    for (uint32_t i = 0; i < (uint32_t)pages.size(); ++i) {
        if (staticBvhPageRoots_[i] != UINT32_MAX)
            continue;
        if (!pages[i])
            continue;
        staticBvhPageRoots_[i] = BuildPageStaticBvhSubtree(*pages[i]);
    }
    staticBvhAdopted_ = false;
    staticBvhValid_ = true;
}

uint32_t World::BuildPageStaticBvhSubtree(WorldPage& page) {
    // The page's dense ordinal (its merged-node map is the per-page
    // cluster-slot -> world-node join).
    uint32_t ordinal = UINT32_MAX;
    for (uint32_t i = 0; i < (uint32_t)pages.size(); ++i)
        if (pages[i].get() == &page) {
            ordinal = i;
            break;
        }
    if (ordinal == UINT32_MAX || ordinal >= pageMergedNodes.size())
        return UINT32_MAX;
    const std::vector<::tour::NodeId>& nodeMap = pageMergedNodes[ordinal];

    std::vector<Partition> prims;
    prims.reserve(page.m_hierarchy.tables.meshes.size());
    for (const ::tour::MeshRow& crow : page.m_hierarchy.tables.meshes) {
        if (crow.node >= nodeMap.size() || nodeMap[crow.node] == UINT32_MAX)
            continue;
        const ::tour::NodeId worldNode = nodeMap[crow.node];
        if (!::tour::IsStaticNode(m_hierarchy, (int)worldNode))
            continue;
        const ::tour::MeshRow* wrow = FindMesh(m_hierarchy, worldNode);
        if (!wrow || wrow->mesh >= meshLocations.size())
            continue;
        StaticMesh* base = GetMesh(wrow->mesh);
        if (!base)
            continue;
        const glm::mat4& model = m_hierarchy.globalTransform[worldNode];
        ::tour::Aabb bounds = WorldAabbForMesh(base, model);
        // LOD-chain union: any LodIndexForNode selection stays inside.
        if (wrow->mesh < lodChains.size()) {
            const LodChain& chain = lodChains[wrow->mesh];
            for (size_t li = 1; li < chain.levels.size(); ++li) {
                const MeshLocation& loc = chain.levels[li].mesh;
                if (!loc.cluster || !loc.handle.valid())
                    continue;
                if (const StaticMesh* m = loc.cluster->staticMeshes.get(loc.handle))
                    bounds.expand(WorldAabbForMesh(m, model));
            }
        }
        prims.push_back(Partition{bounds, bounds.centroid(), worldNode});
    }
    if (prims.empty())
        return UINT32_MAX; // no static meshes: no subtree

    // Append the page's primitives (contiguous primitive-id range == the
    // primIndices slot range) and build its subtree in place.
    const uint32_t primBase = static_cast<uint32_t>(staticBvh_.primIndices.size());
    const uint32_t count = static_cast<uint32_t>(prims.size());
    staticBvhPrims_.insert(staticBvhPrims_.end(), prims.begin(), prims.end());
    staticBvh_.primIndices.resize(primBase + count);
    for (uint32_t i = 0; i < count; ++i)
        staticBvh_.primIndices[primBase + i] = primBase + i;
    staticBvh_.nodes.reserve(staticBvh_.nodes.size() + count * 2);
    const uint32_t root =
        buildRecursive(staticBvh_, staticBvhPrims_, primBase, count, /*maxLeafSize=*/4);
    staticBvh_.primToNode.resize(primBase + count);
    for (uint32_t slot = primBase; slot < primBase + count; ++slot) {
        const uint32_t primId = staticBvh_.primIndices[slot];
        staticBvh_.primToNode[slot] = staticBvhPrims_[primId].node;
    }
    return root;
}

void World::RefreshStaticBvh() {
    if (AdoptCookedStaticBvh())
        return;
    RebuildStaticBvh();
}

bool World::AdoptCookedStaticBvh() {
    // Failure reporting (one stderr line, failure only): adoption misses
    // are never silent - the fallback rebuild is correct but the operator
    // should know the cooked tree went unused.
    auto whyNot = [&](const char* reason) {
        std::fprintf(stderr, "[World] cooked static-cull BVH not adopted: %s\n", reason);
        return false;
    };
    if (staticBvhValid_)
        return false; // already cached this resolve cycle
    // Single contributing cluster with an UNCONSUMED cooked tree (the
    // section rides the pak's scene blob; multi-cluster/additive worlds
    // rebuild - the per-cluster trees do not merge).
    WorldPage* seed = nullptr;
    for (const MeshLocation& loc : meshLocations) {
        if (!loc.cluster || !loc.handle.valid())
            continue;
        if (seed && loc.cluster != seed)
            return whyNot("multiple contributing pages");
        seed = loc.cluster;
    }
    if (!seed)
        return false;
    if (seed->cookedStaticBvh.nodes.empty())
        return whyNot("cluster carries no cooked tree (pre-section pak or consumed)");
    if (seed->cookedStaticBvhStateHash == 0)
        return whyNot("cooked tree without a state hash");
    // The adoption-guard hash (tour::StaticCullStateHash - the SAME fold
    // the cook baked): dense parents + local-transform bytes + the static
    // mesh rows' (node, base-mesh AABB) bytes. Everything the baked tree
    // covers; any post-load edit (transform, reparent, row add/remove,
    // mesh swap) mismatches. The parents/locals roundtrip through the
    // blob bit-exactly, so an untouched world matches by construction.
    // The seed is CONSUMED either way - a mismatched tree can never
    // become valid again, and a consumed seed keeps later resolves on
    // the ordinary rebuild path.
    const uint32_t baked = seed->cookedStaticBvhNodeCount;
    std::vector<int32_t> parents;
    parents.reserve(m_hierarchy.hierarchy.size());
    for (const NodeLinks& h : m_hierarchy.hierarchy)
        parents.push_back(h.parent);
    std::vector<::tour::StaticCullRow> rows;
    rows.reserve(m_hierarchy.tables.meshes.size());
    for (const ::tour::MeshRow& row : m_hierarchy.tables.meshes) {
        if (!::tour::IsStaticNode(m_hierarchy, int(row.node)))
            continue;
        const StaticMesh* mesh = GetMesh(row.mesh);
        if (!mesh)
            continue; // RebuildStaticBvh skips these rows too
        rows.push_back(
            ::tour::StaticCullRow{row.node, mesh->geometry.aabbMin, mesh->geometry.aabbMax});
    }
    // Fold the COOKED PREFIX only: the world may APPEND runtime-owned
    // nodes after the cooked content (the dynamic spawn cluster's merge)
    // which carry no baked-cull state — they must not break the match.
    // Any change INSIDE the prefix (transform, reparent, row edit) still
    // flips it. A world SMALLER than the bake is a structural mismatch:
    // rebuild. (The baked asset FINGERPRINT stored in the pak stays
    // stable across all of this; this fold is the RUNTIME validation of
    // the current static-cull state — a stable fingerprint alone cannot
    // prove an edited scene is safe to cull with the baked tree.)
    if (baked == 0 || m_hierarchy.hierarchy.size() < baked) {
        seed->cookedStaticBvh = ::tour::BvhTree{}; // consumed: never valid
        seed->cookedStaticBvhStateHash = 0;
        seed->cookedStaticBvhNodeCount = 0;
        return whyNot("scene shrank below the baked node prefix");
    }
    const uint64_t hash = ::tour::StaticCullStateHash(parents.data(),
                                                      m_hierarchy.localTransform.data(),
                                                      baked,
                                                      rows.data(),
                                                      static_cast<uint32_t>(rows.size()));
    if (hash != seed->cookedStaticBvhStateHash) {
        seed->cookedStaticBvh = ::tour::BvhTree{}; // consumed: never valid again
        seed->cookedStaticBvhStateHash = 0;
        seed->cookedStaticBvhNodeCount = 0;
        return whyNot("state hash mismatch (post-load edit or fold drift)");
    }
    if (seed->cookedStaticBvh.primIndices.size() != rows.size())
        return whyNot("prim count differs from the current static rows");
    staticBvh_ = std::move(seed->cookedStaticBvh);
    staticBvhValid_ = true;
    // The adopted cooked tree is a single balanced tree rooted at node 0;
    // register it as the ONE page subtree root so the multi-root traversal
    // (StaticVisibilityMask) walks it. The first MergePage that grows the
    // world discards it (see RebuildStaticBvh).
    staticBvhPageRoots_.assign(1, 0);
    staticBvhAdopted_ = true;
    std::fprintf(stderr,
                 "[World] adopted the cooked static-cull BVH (%u prims, %zu nodes)\n",
                 static_cast<uint32_t>(staticBvh_.primIndices.size()),
                 staticBvh_.nodes.size());
    seed->cookedStaticBvh = ::tour::BvhTree{}; // consumed either way
    seed->cookedStaticBvhStateHash = 0;
    seed->cookedStaticBvhNodeCount = 0;
    return true;
}

World::SubtreeBounds World::ComputeSubtreeBounds(uint32_t root) const {
    const auto& scene = m_hierarchy;
    const auto& links = scene.hierarchy;
    if (!IsLiveSlot(scene, root) || root >= scene.globalTransform.size())
        return {};
    auto& memo = subtreeMemo_;
    const auto key = CurrentBoundsKey();
    if (memo.root == root && memo.key == key)
        return memo.bounds;
    memo = {{}, key, root};

    const auto& frame = scene.globalTransform[root];
    const float det = glm::determinant(frame);
    const bool invertible = std::isfinite(det) && std::abs(det) > 1e-9f;
    const auto inverse = invertible ? glm::inverse(frame) : glm::mat4(1.f);
    // One dense row lookup per descendant. No scene-wide membership table
    // and no vector proportional to the number of siblings in a selection.
    uint32_t n = root;
    for (size_t visited = 0; n < links.size() && visited < links.size(); ++visited) {
        const auto* row = FindMesh(scene, n);
        const auto* mesh = row ? GetMesh(row->mesh) : nullptr;
        if (mesh && n < scene.globalTransform.size()) {
            const auto& g = mesh->geometry;
            const Aabb box{g.aabbMin, g.aabbMax};
            const auto& model = scene.globalTransform[n];
            memo.bounds.world.expand(box.transformed(model));
            if (invertible)
                memo.bounds.local.expand(box.transformed(inverse * model));
        }
        if (links[n].firstChild >= 0) {
            n = links[n].firstChild;
            continue;
        }
        while (n < links.size() && n != root && links[n].nextSibling < 0)
            n = links[n].parent;
        if (n >= links.size() || n == root)
            break;
        n = links[n].nextSibling;
    }
    return memo.bounds;
}

::tour::Aabb World::ComputeSceneBounds() const {
    if (sceneBoundsCacheValid_ && sceneBoundsRevision_ == gpuSceneTopologyRevision)
        return sceneBoundsCache_;
    sceneBoundsCache_ = ComputeLiveSceneBounds();
    sceneBoundsCacheValid_ = true;
    sceneBoundsRevision_ = gpuSceneTopologyRevision;
    return sceneBoundsCache_;
}

::tour::Aabb World::ComputeLiveSceneBounds() const {
    const auto key = CurrentBoundsKey();
    if (key == liveBoundsKey_)
        return liveBounds_;
    ::tour::Aabb out = ::tour::Aabb::empty();
    for (const ::tour::MeshRow& row : m_hierarchy.tables.meshes) {
        if (row.mesh >= meshLocations.size())
            continue;
        const MeshLocation& loc = meshLocations[row.mesh];
        if (loc.cluster == nullptr || !loc.handle.valid())
            continue;
        const StaticMesh* base = loc.cluster->staticMeshes.get(loc.handle);
        if (!base)
            continue;
        if (row.node >= m_hierarchy.globalTransform.size())
            continue;
        out.expand(WorldAabbForMesh(base, m_hierarchy.globalTransform[row.node]));
    }
    liveBounds_ = out;
    liveBoundsKey_ = key;
    return out;
}

const ::tour::BvhTree& World::EnsureStaticBvh() const {
    if (!staticBvhValid_)
        const_cast<World*>(this)->RebuildStaticBvh();
    return staticBvh_;
}

std::vector<uint8_t> World::StaticVisibilityMask(const glm::vec4* planes, int planeCount) const {
    const ::tour::BvhTree& tree = EnsureStaticBvh();
    if (tree.nodes.empty() || tree.primIndices.empty() || !planes || planeCount <= 0)
        return {};
    std::vector<int> slots;
    slots.reserve(tree.primIndices.size());
    // Traverse every page's subtree root: pages never share hierarchy, so
    // the world cull is the union of the per-page subtrees' culls (the
    // top-level "root" is the root list, not a single balancing node).
    std::vector<int> rootSlots;
    for (uint32_t root : staticBvhPageRoots_) {
        if (root == UINT32_MAX)
            continue;
        ::tour::frustumCullBVH(tree, (int)root, planes, planeCount, rootSlots);
        slots.insert(slots.end(), rootSlots.begin(), rootSlots.end());
    }
    std::vector<uint8_t> mask(m_hierarchy.hierarchy.size(), 0);
    // Dynamic (non-static) nodes pass through: the caller sphere-tests
    // them per item. Static nodes default to culled; visible ones are
    // stamped below.
    for (size_t i = 0; i < mask.size(); ++i) {
        if (!::tour::IsStaticNode(m_hierarchy, (int)i))
            mask[i] = 1;
    }
    for (int slot : slots) {
        if (slot < 0 || (size_t)slot >= tree.primToNode.size())
            continue;
        const uint32_t node = tree.primToNode[(size_t)slot];
        if (node < mask.size())
            mask[node] = 1;
    }
    return mask;
}

// ---------------------------------------------------------------------------
// SIMD flag-list cooking (see world.h flagLists).
// ---------------------------------------------------------------------------

const std::vector<uint32_t>& World::ItemIndicesFor(IteratorFlags requiredFlags,
                                                   IteratorFlags excludedFlags) const {
    const uint64_t key = (uint64_t{excludedFlags} << 32) | requiredFlags;
    if (auto it = flagLists.find(key); it != flagLists.end())
        return it->second;

    std::vector<uint32_t> indices;
    simd::SelectIndices(itemFlags, requiredFlags, indices);
    if (excludedFlags)
        std::erase_if(indices, [&](uint32_t i) { return (itemFlags[i] & excludedFlags) != 0; });
    return flagLists.emplace(key, std::move(indices)).first->second;
}

} // namespace tour

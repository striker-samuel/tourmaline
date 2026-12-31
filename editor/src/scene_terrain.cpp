// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_brush_trace.h"
#include "editor_ecotope.h"
#include "editor_sculpt.h"
#include <Engine/Placement/spline_placement_asset.h>
#include <Engine/Rendergraph/terrain_rivers.h>
#include <Engine/Rendergraph/terrain_surfaces.h>

#include <SDL3/SDL_filesystem.h>
#include <filesystem>
#include <fstream>

namespace editor {
namespace fs = std::filesystem;

// Reserve a previously nonexistent, private staging directory. Never
// overwrite the active terrain, its metadata or other scenes using it.
namespace {
struct TerrainStage {
    fs::path root;
    explicit TerrainStage(const fs::path& path) : root(path) {
        if (!fs::create_directory(root))
            throw std::runtime_error("Cannot reserve terrain staging folder");
    }
    ~TerrainStage() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};
bool inside(const fs::path& project, const fs::path& path) {
    const auto rel = fs::weakly_canonical(path).lexically_relative(project);
    return !rel.empty() && *rel.begin() != "..";
}
} // namespace

bool EditorApp::StartExchange(bool exporting, bool metres, bool masks, bool flipZ) {
    auto& ex = m_terrainExchange;
    if (m_terrainCopy.worker.valid() || ex.worker.valid() || !m_world || !m_landscape.loaded() ||
        !m_assetDb.IsOpen() || m_projectRoot.empty() || !m_landscape.before.empty())
        return false;
    auto* doc = m_ecotopes.bound(m_landscape.directory);
    if (!doc || doc->drawing() || m_ecotopes.dirty() || doc->resizing())
        return false;
    if (!exporting &&
        (!ex.current(m_projectGeneration, m_landscape.guid) || ex.request.folder.empty()))
        return false;
    if (exporting)
        ex = {};
    if (m_terrainCopy.exchange)
        m_terrainCopy = {};
    ex.exporting = exporting;
    ex.error.clear();
    ex.report = {};
    ex.project = m_projectGeneration;
    ex.source = m_landscape.guid;
    try {
        const auto project = fs::canonical(m_projectRoot);
        const auto cache = project / ".tourmaline";
        const auto root = cache / "terrain-exchange";
        std::string source, guid, error;
        if (!m_assetDb.PathForGuid(ex.source, source) ||
            !smvk::cache::ReadAssetMeta(source, guid, error) || guid != ex.source ||
            fs::path(source).extension() != ".terrain" ||
            fs::path(source).parent_path() != doc->root || !inside(project, source) ||
            !inside(project, doc->root) || !inside(project, root))
            throw std::runtime_error("Select a terrain registered in the current project.");
        fs::create_directories(cache);
        if (exporting) {
            ex.folderId = tour::GenerateUuid();
            ex.request.folder = root / ex.folderId;
            ex.request.metres = metres;
            ex.request.masks = masks;
            ex.request.flipZ = flipZ;
        }
        if (!ex.folderId.empty() &&
            (!inside(project, ex.request.folder) || ex.request.folder != root / ex.folderId ||
             fs::is_symlink(ex.request.folder)))
            throw std::runtime_error("Invalid terrain exchange folder.");
        const char* base = SDL_GetBasePath();
        if (!base)
            throw std::runtime_error("Cannot locate editor tools.");
        ex.request.script = fs::u8path(base) / "tools" / "terrain_bridge.py";
        if (!fs::is_regular_file(ex.request.script))
            throw std::runtime_error("Missing tools/terrain_bridge.py beside the editor.");
        auto stage = std::make_shared<TerrainStage>(cache / ("exchange-" + tour::GenerateUuid()));
        ex.worker = std::async(std::launch::async,
                               [stage, sourceRoot = doc->root, request = ex.request, exporting] {
                                   return request.run(sourceRoot, stage->root, exporting);
                               });
        return true;
    } catch (const std::exception& e) {
        ex.error = e.what();
        Log("Terrain exchange failed: " + ex.error);
        return false;
    }
}

void EditorApp::PollTerrainExchange() {
    auto& ex = m_terrainExchange;
    if (!ex.worker.valid() ||
        ex.worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    try {
        ex.report = ex.worker.get();
        if (ex.project != m_projectGeneration) {
            ex = {};
            return;
        }
        Log(ex.exporting
                ? "Terrain exported to " + ex.request.folder.generic_string()
                : "Terrain review found " + std::to_string(ex.report.tiles) + " modified tiles.");
    } catch (const std::exception& e) {
        ex.error = e.what();
        Log("Terrain exchange: " + ex.error);
    }
}

bool EditorApp::StartTerrainCopy(bool exchange) {
    auto& job = m_terrainCopy;
    auto& ex = m_terrainExchange;
    if (job.worker.valid() || ex.worker.valid() || !m_world || !m_landscape.loaded() ||
        !m_assetDb.IsOpen() || m_projectRoot.empty() || !m_landscape.before.empty())
        return false;
    auto* document = m_ecotopes.bound(m_landscape.directory);
    if (!document || document->resizing() == exchange)
        return false;
    if (exchange && (!ex.current(m_projectGeneration, m_landscape.guid) || !ex.report.tiles ||
                     ex.report.review.empty()))
        return false;
    job = {};
    job.exchange = exchange;
    job.project = m_projectGeneration;
    job.source = m_landscape.guid;
    try {
        auto copy = exchange ? document->snapshotGrid({}, 0)
                             : document->snapshotGrid(m_landscape.edited, m_landscape.width);
        std::string source, guid, error;
        if (!m_assetDb.PathForGuid(job.source, source) ||
            !smvk::cache::ReadAssetMeta(source, guid, error) || guid != job.source ||
            fs::path(source).parent_path() != copy.root ||
            fs::path(source).extension() != ".terrain")
            throw std::runtime_error("Cannot resolve terrain source in this project");
        const auto project = fs::canonical(m_projectRoot);
        const auto cache = project / ".tourmaline";
        const auto parent = copy.root.parent_path();
        if (!inside(project, cache) || !inside(project, parent) || !inside(project, source) ||
            !inside(project, copy.root))
            throw std::runtime_error("Terrain must be inside the open project");
        fs::create_directories(cache);
        job.terrainGuid = tour::GenerateUuid();
        job.sceneGuid = tour::GenerateUuid();
        const auto name = m_landscape.name + "_" +
                          (exchange ? "DCC" : std::to_string(copy.target.width())) + "_" +
                          job.terrainGuid.substr(0, 8);
        const auto destination = parent / name;
        job.terrain = destination / (name + ".terrain");
        job.scene = destination / (name + ".tour");
        auto stage = std::make_shared<TerrainStage>(cache / ("grid-" + job.terrainGuid));
        // A resize bakes edits into new height samples. An exchange keeps
        // the scene sculpt layer on top of the replacement source tiles.
        SceneTerrain layer;
        layer.guid = job.terrainGuid;
        layer.width = exchange ? m_landscape.width : copy.target.width();
        if (exchange)
            layer.edited = m_landscape.edited;
        const auto snapshot = stage->root / job.scene.filename();
        if (!SaveTourTo(snapshot.generic_string(), false, true, tour::HeightEncoding::Runs, &layer))
            throw std::runtime_error("Cannot snapshot this scene");
        const auto directory = stage->root / "content";
        const auto terrain = directory / job.terrain.filename();
        const auto scene = directory / job.scene.filename();
        fs::copy_file(source, stage->root / terrain.filename());
        job.worker = std::async(
            std::launch::async,
            [copy = std::move(copy),
             stage,
             directory,
             destination,
             terrain,
             scene,
             snapshot,
             exchange,
             request = ex.request,
             accepted = ex.report,
             terrainId = job.terrainGuid,
             sceneId = job.sceneGuid] {
                copy.write(directory);
                if (exchange)
                    request.patch(directory, stage->root, accepted);
                fs::rename(stage->root / terrain.filename(), terrain);
                fs::rename(snapshot, scene);
                std::string err;
                if (!smvk::cache::WriteAssetMeta(
                        terrain.generic_string(), terrainId, "terrain", err) ||
                    !smvk::cache::WriteAssetMeta(scene.generic_string(), sceneId, "scene", err))
                    throw std::runtime_error("Cannot create asset identities: " + err);
                if (fs::exists(destination))
                    throw std::runtime_error("Terrain destination already exists");
                fs::rename(directory, destination);
            });
        return true;
    } catch (const std::exception& e) {
        job.error = e.what();
        Log("Terrain copy failed: " + job.error);
        return false;
    }
}

void EditorApp::PollTerrainCopy() {
    PollTerrainExchange();
    auto& job = m_terrainCopy;
    if (!job.worker.valid() ||
        job.worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    try {
        job.worker.get();
        if (job.project != m_projectGeneration) {
            job = {};
            return;
        }
        auto publish = [&](const fs::path& path, const std::string& id, const char* importer) {
            std::string error;
            if (!m_assetDb.IsOpen() ||
                !m_assetDb.AdoptFile(path.generic_string(), id, importer, error))
                throw std::runtime_error("Copy saved. Rescan the project to register " +
                                         path.filename().string() + " " + error);
            NotifyAssetChanged(
                path.generic_string(), AssetUpdates::Kind::Asset, AssetUpdates::Source::Editor, 0);
        };
        publish(job.terrain, job.terrainGuid, "terrain");
        publish(job.scene, job.sceneGuid, "scene");
        Log("Created terrain and scene copy: " + ProjectRelativePath(job.scene.generic_string()));
    } catch (const std::exception& e) {
        job.error = e.what();
        if (job.exchange)
            m_terrainExchange.report = {};
        Log("Terrain copy: " + job.error);
    }
}

tcp::Result EditorApp::TcpExchange(const tcp::Action& a) {
    using Op = tcp::ExchangeOp;
    auto& ex = m_terrainExchange;
    const auto& copy = m_terrainCopy;
    if (!m_landscape.loaded())
        return {"not_ready"};
    if (a.exchange != Op::Query) {
        if (a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if (!m_tcpConfig.projectWrites)
            return {"project_read_only"};
        if (ex.worker.valid() || copy.worker.valid())
            return {"busy"};
        auto* doc = m_ecotopes.bound(m_landscape.directory);
        if (!doc)
            return {"not_ready"};
        if (m_ecotopes.dirty() || doc->drawing() || !m_landscape.before.empty())
            return {"dirty_source"};
        if (doc->resizing())
            return {"pending_grid"};
        // A locally chosen DCC folder stays local. The remote action
        // surface operates only on exchanges created by this editor.
        if (a.exchange != Op::Export &&
            (!ex.current(m_projectGeneration, m_landscape.guid) || ex.folderId.empty()))
            return {"export_required"};
        if (a.exchange == Op::Copy) {
            if (ex.report.review.empty() || !ex.report.tiles)
                return {"review_required"};
            if (!StartTerrainCopy(true))
                return {"copy_failed"};
        } else {
            if (a.exchange == Op::ReviewPhotoshop && ex.request.metres)
                return {"png_required"};
            if (a.exchange != Op::Export)
                ex.request.photoshop = a.exchange == Op::ReviewPhotoshop;
            if (!StartExchange(
                    a.exchange == Op::Export, a.exchangeMetres, a.exchangeMasks, a.exchangeFlip))
                return {"exchange_failed"};
        }
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& info = result.data.emplace<tcp::ExchangeInfo>();
    if (!ex.current(m_projectGeneration, m_landscape.guid))
        return result;
    info.folderId = ex.folderId;
    info.tiles = ex.report.tiles;
    info.height = ex.report.samples[0];
    for (size_t i = 1; i < ex.report.samples.size(); ++i)
        info.masks += ex.report.samples[i];
    if (ex.worker.valid())
        info.job = ex.exporting ? "exporting" : "reviewing";
    else if (!ex.error.empty())
        info.job = "error";
    else if (copy.exchange && copy.project == m_projectGeneration &&
             copy.source == m_landscape.guid) {
        if (copy.worker.valid())
            info.job = "copying";
        else if (!copy.error.empty())
            info.job = "error";
        else {
            info.job = "copied";
            info.asset = copy.terrainGuid;
            info.sceneAsset = copy.sceneGuid;
        }
    } else if (!ex.report.review.empty())
        info.job = "reviewed";
    else if (!ex.request.folder.empty())
        info.job = "exported";
    return result;
}

tcp::Result EditorApp::TcpResolution(const tcp::Action& a) {
    using Op = tcp::ResolutionOp;
    using tour::worldchannels::Surface;
    if (a.resolution != Op::Query && a.resolution != Op::Assets && a.resolution != Op::Channel &&
        a.mode != tcp::WorkMode::Active)
        return {"active_required"};
    auto* doc = m_ecotopes.bound(m_landscape.directory);
    if (!m_landscape.loaded() || !doc)
        return {"not_ready"};
    const float world = doc->meta.worldSize;
    auto& grid = doc->grid;
    auto& profile = doc->resolution;
    switch (a.resolution) {
    case Op::Channel: {
        auto rows = m_ecotopes.gridChannels(m_world ? &*m_world : nullptr);
        if (uint64_t(a.cursor) >= rows.size())
            return {"invalid_cursor"};
        tcp::Result result;
        result.scene = m_tcpScene;
        auto& info = result.data.emplace<tcp::ResolutionInfo>();
        info.channelCount = unsigned(rows.size());
        info.channel = std::move(rows[size_t(a.cursor)]);
        return result;
    }
    case Op::Resize: {
        auto resized = grid;
        resized.metres = a.gridSpacing;
        resized.filter = ecotope::Resample(a.gridFilter);
        if (!resized.setWidth(a.gridWidth) || !resized.setMaskWidth(a.gridMask) || !resized.valid())
            return {"invalid_grid"};
        grid = resized;
        break;
    }
    case Op::Grid:
        if (!grid.setWidth(a.gridWidth))
            return {"invalid_grid"};
        break;
    case Op::Spacing:
        if (!grid.setPitch(grid.metres, a.gridSpacing))
            return {"invalid_spacing"};
        break;
    case Op::Preset:
        if (!ecotope::setWorldPreset(profile, a.term.data()))
            return {"invalid_preset"};
        break;
    case Op::Saved:
        profile = doc->meta.resolution;
        grid = doc->originalGrid();
        break;
    case Op::Copy:
        if (!m_tcpConfig.projectWrites)
            return {"project_read_only"};
        if (m_ecotopes.dirty())
            return {"dirty_source"};
        if (m_terrainCopy.worker.valid() || m_terrainExchange.worker.valid())
            return {"busy"};
        if (!doc->resizing())
            return {"unchanged_grid"};
        if (!StartTerrainCopy())
            return {"copy_failed"};
        break;
    case Op::Assets:
    case Op::Query:
        break;
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& info = result.data.emplace<tcp::ResolutionInfo>();
    info.source = doc->sourceWidth();
    info.sourcePitch = world / info.source;
    info.width = grid.width();
    info.pitch = grid.pitch(grid.metres);
    info.targetMetres = grid.metres;
    info.maskWidth = grid.maskWidth();
    info.filter = ecotope::filterNames[size_t(grid.filter)].data();
    info.world = world;
    info.cooked = profile.Cells(Surface::Height, info.source);
    info.dirty = m_ecotopes.dirty();
    info.divisors[0] = unsigned(profile.world);
    static_assert(size_t(Surface::Count) + 1 == std::tuple_size_v<decltype(info.divisors)>);
    for (size_t i = 0; i < size_t(Surface::Count); ++i)
        info.divisors[i + 1] = unsigned(profile.Get(Surface(i)));
    const auto& job = m_terrainCopy;
    if (job.project == m_projectGeneration && job.source == m_landscape.guid) {
        info.job = job.status();
        if (a.resolution == Op::Assets && !job.worker.valid() && job.error.empty()) {
            info.terrain = job.terrainGuid;
            info.sceneAsset = job.sceneGuid;
        }
    }
    return result;
}

bool EditorApp::BindTerrain(const std::string& guid, const tour::Doc* scene) {
    SceneTerrain asset;
    asset.guid = guid;
    if (scene) {
        asset.width = scene->terrainWidth;
        asset.edited = scene->terrainHeights;
    }
    try {
        std::string path, error;
        auto resolve = [&] {
            std::string verified;
            if (!m_assetDb.IsOpen() || !m_assetDb.PathForGuid(guid, path) ||
                fs::path(path).extension() != ".terrain" ||
                !smvk::cache::ReadAssetMeta(path, verified, error) || verified != guid)
                return false;
            const auto rel = fs::relative(path, m_projectRoot);
            return !rel.empty() && *rel.begin() != "..";
        };
        if (!resolve()) {
            smvk::cache::RescanStats stats;
            if (!m_assetDb.IsOpen() || !m_assetDb.RescanProject(stats, error) || !resolve())
                throw std::runtime_error("missing project terrain " + guid + " " + error);
        }
        asset.name = fs::path(path).stem().string();
        asset.directory = fs::path(path).parent_path();
        std::ifstream in{fs::path(path)};
        std::string word;
        int version;
        if (!(in >> word >> version) || word != "terrain" || version != 1)
            throw std::runtime_error("expected terrain 1");
        std::optional<std::array<float, 5>> camera;
        while (in >> word) {
            if (word == "water" && !asset.water) {
                float level;
                if (!(in >> level) || !std::isfinite(level))
                    throw std::runtime_error("invalid water level");
                asset.water = level;
            } else if (word == "view" && !camera) {
                for (float& v : camera.emplace())
                    if (!(in >> v) || !std::isfinite(v))
                        throw std::runtime_error("invalid terrain view");
            } else
                throw std::runtime_error("unknown or duplicate terrain property " + word);
        }
        tour::TerrainSource source;
        std::vector<const tour::WorldPage*> pages;
        for (const auto& page : m_world->pages)
            pages.push_back(page.get());
        std::string placementError;
        asset.placement = ecotope::LoadTerrainPreview(asset.directory,
                                                      source,
                                                      pages,
                                                      placementError,
                                                      m_cook.contentDir,
                                                      asset.edited.empty() ? 0u : asset.width);
        if (!placementError.empty())
            Log("Terrain placement preview unavailable: " + placementError);
        std::unique_ptr<tour::worldchannels::WorldChannels> channels;
        try {
            // Assemble source bindings before replacing anything in the live world.
            // A missing graph should leave the heightfield editable for repairs.
            if (fs::exists(asset.directory / "world.effects")) {
                channels = std::make_unique<tour::worldchannels::WorldChannels>(
                    m_world->channels ? m_world->channels->World() : 1);
                ecotope::LoadTerrainEffects(
                    asset.directory, source, *channels, [&](const std::string& id) -> fs::path {
                        const auto file = m_guidResolver.PathForGuid(id);
                        std::string identity, err;
                        if (file.empty() || fs::path(file).extension() != ".procedural" ||
                            !smvk::cache::ReadAssetMeta(file, identity, err) || identity != id)
                            throw std::runtime_error("unresolved procedural asset " + id);
                        const auto rel = fs::relative(file, m_projectRoot);
                        if (rel.empty() || *rel.begin() == "..")
                            throw std::runtime_error("procedural asset outside project " + id);
                        return file;
                    });
            }
        } catch (const std::exception& e) {
            channels.reset();
            Log(std::string("Terrain effects preview unavailable: ") + e.what());
        }
        std::vector<uint8_t> rivers;
        if (!tour::terrain_rivers::Read(asset.directory, source.water, rivers))
            throw std::runtime_error("invalid terrain rivers.bin");
        std::vector<uint8_t> placement;
        if (!tour::SplinePlacementAsset::Read(asset.directory, source.splinePlacement, placement))
            throw std::runtime_error("invalid terrain spline.placement");
        const auto& field = source.hfield;
        const auto& m = field.meta;
        const auto width = field.tilesPerAxis() * m.hRes;
        if (!field.valid() || !m.heightR16 || (!asset.edited.empty() && asset.width != width))
            throw std::runtime_error("height grid does not match scene");
        asset.width = width;
        const auto v = camera.value_or(std::array<float, 5>{m.originX + .5f * m.worldSize,
                                                            m.originZ + .5f * m.worldSize,
                                                            .4f * m.worldSize,
                                                            0,
                                                            -35});
        if (v[0] < m.originX || v[0] > m.originX + m.worldSize || v[1] < m.originZ ||
            v[1] > m.originZ + m.worldSize || v[2] <= 0 || v[2] > m.worldSize * 2 ||
            std::abs(v[4]) > 90)
            throw std::runtime_error("view outside terrain");
        for (auto [index, height] : asset.edited)
            SceneTerrain::set(source.hfield, index, height);
        SetupDefaultCameras();
        auto& cam = m_editorCams[0];
        for (auto& camera : m_editorCams)
            camera.terrainFocus.reset();
        cam.target = {v[0], smvk::terrain::SampleHeight(field, v[0], v[1]), v[1]};
        asset.samplePoint = {v[0], v[1]};
        cam.dist = v[2];
        cam.yaw = glm::radians(v[3]);
        cam.pitch = glm::radians(v[4]);
        cam.farClip = std::max(cam.farClip, m.worldSize * 2 + v[2]);
        for (int i = 1; i < 4; ++i) {
            auto& helper = m_editorCams[i];
            helper.target = cam.target;
            helper.farClip = cam.farClip;
            helper.dist = m.worldSize;
            helper.orthoHalfH = v[2] * .55f;
        }
        const float spacing = m.hTileSize / m.hRes;
        m_paintRadius = std::clamp(2.5f * spacing, 8.f, 128.f);
        m_scatterBrushRadius = std::min(256.f, m_paintRadius);
        m_paintStrength = std::clamp(.1f * spacing, .5f, 1.f);
        source.hasTerrain = true;
        if (channels) {
            if (!m_world->channels)
                m_world->channels = std::move(channels);
            else if (!m_world->channels->Adopt(*channels))
                throw std::runtime_error("conflicting world effect channels");
        }
        m_world->terrainSource = std::move(source);
        asset.ready = true;
        m_landscape = std::move(asset);
        m_map = {};
        m_worldMapGroup = UINT32_MAX;
        m_terrainRefreshPending = true;
        Log("Scene terrain: " + m_landscape.name + " (" + std::to_string(width) +
            " samples per axis)");
        return true;
    } catch (const std::exception& e) {
        // Keep unresolved references and all their edits across automatic saves.
        if (scene)
            m_landscape = std::move(asset);
        Log(std::string("Terrain load failed: ") + e.what());
        return false;
    }
}

// Explicit authoring operation. Rebuild only derived sources, keeping
// cameras, live height edits, history, effects and reference state intact.
void EditorApp::RebuildRoadLayers() {
    m_landscape.rebuildRoads = false;
    if (!m_world || !m_landscape.loaded() || m_cookRunning || m_bakeRunning || m_ecotopes.dirty() ||
        m_ecotopes.loadingSource() || m_mapPainting || m_brushPressed)
        return;
    try {
        auto& current = m_world->terrainSource;
        tour::TerrainSource fresh;
        std::vector<const tour::WorldPage*> pages;
        for (const auto& page : m_world->pages)
            pages.push_back(page.get());
        std::string warning;
        auto placement = ecotope::LoadTerrainPreview(
            m_landscape.directory, fresh, pages, warning, m_cook.contentDir, m_landscape.width);
        if (!warning.empty())
            throw std::runtime_error(warning);
        const auto& a = current.hfield.meta;
        const auto& b = fresh.hfield.meta;
        if (a.worldSize != b.worldSize || a.gBlock != b.gBlock || a.originX != b.originX ||
            a.originZ != b.originZ || a.resolution != b.resolution ||
            current.masks.size() != fresh.masks.size() || current.ecotopes != fresh.ecotopes)
            throw std::runtime_error("Terrain layout or palette changed. Reopen the scene.");
        if (auto* doc = m_ecotopes.bound(m_landscape.directory))
            doc->reloadRoads();
        StopWysiwyg();
        current.masks = std::move(fresh.masks);
        current.ecotopePaint = std::move(fresh.ecotopePaint);
        current.surfaceMaps = std::move(fresh.surfaceMaps);
        current.ecotopeCollections = std::move(fresh.ecotopeCollections);
        m_landscape.placement = std::move(placement);
        m_landscape.maskRevisions.clear();
        m_terrainRefreshPending = true;
        Log("Rebuilt spline roads and placement from the terrain source.");
    } catch (const std::exception& e) {
        Log(std::string("Road rebuild failed. ") + e.what());
    }
}

void EditorApp::AttachTerrainAsset(const std::string& path) {
    if (!m_world || m_cookRunning || !m_assetDb.IsOpen())
        return;
    AdoptProjectAsset(path, "terrain");
    std::string guid;
    if (!m_assetDb.GuidForPath(path, guid)) {
        Log("Terrain must be a project asset.");
        return;
    }
    if (!m_landscape.guid.empty()) {
        if (guid != m_landscape.guid) {
            Log("Scene already has a terrain binding.");
            return;
        }
        if (m_landscape.loaded())
            return;
        tour::Doc restore;
        restore.terrainWidth = m_landscape.width;
        restore.terrainHeights = m_landscape.edited;
        BindTerrain(guid, &restore);
    } else if (BindTerrain(guid))
        AutosaveTour();
}

bool EditorApp::FocusTerrain(int vp, float x, float y, float nearest) {
    if (!m_landscape.loaded() || m_viewports[vp].boundNode >= 0)
        return false;
    auto& cam = m_editorCams[m_viewports[vp].camIdx];
    const auto& view = m_viewports[vp];
    glm::vec3 origin, point;
    const auto dir =
        MouseRay(x, y, {uint32_t(view.rect.w), uint32_t(view.rect.h)}, view.viewProj, origin);
    if (!SceneTerrain::intersect(m_world->terrainSource.hfield, origin, dir, nearest, point))
        return false;
    // Store only the hit. Even an off-axis pick must leave the entire
    // view/projection unchanged. F is the explicit request to reframe.
    cam.terrainFocus = point;
    return true;
}

void EditorApp::SculptTerrain(glm::vec3 hit,
                              float strengthScale,
                              float radius,
                              bool eraser,
                              const tour::brush::Tip& tip,
                              int operation) {
    auto& field = m_world->terrainSource.hfield;
    if (m_paintLast.x < -1e8f)
        m_landscape.flatten = hit.y;
    const brush::SculptDab dab{
        hit, radius, m_paintStrength * strengthScale, operation, eraser, m_landscape.flatten, tip};
    std::vector<std::pair<uint32_t, uint16_t>> stamp;
    dab.visit(field, [&](const brush::SculptDab::Change& change) {
        stamp.emplace_back(change.index, change.after);
    });
    // Smooth samples the entire old neighborhood before modifying any texels.
    for (auto [index, value] : stamp) {
        const auto old = m_landscape.paint(field, index, value);
        if (old != value)
            m_landscape.before.try_emplace(index, old);
    }
}

void EditorApp::FinishTerrainStroke(bool cancel) {
    m_landscape.lastStrokeSamples = m_landscape.lastStrokeRaised = 0;
    if (!m_groupStroke.dabs.empty()) {
        EditCmd cmd{};
        cmd.verb = EditVerb::TerrainPaint;
        cmd.node = m_strokeGroup;
        cmd.groupStroke = std::exchange(m_groupStroke, {});
        if (cancel)
            ExecTerrainPaint(cmd, false);
        else {
            ShowVerbToast(cmd);
            PushDone(std::move(cmd));
        }
        return;
    }
    if (cancel) {
        if (m_world)
            for (const auto& [index, original] : m_landscape.before)
                m_landscape.paint(m_world->terrainSource.hfield, index, original);
        m_landscape.before.clear();
        return;
    }
    if (m_landscape.before.empty())
        return;
    EditCmd cmd{};
    cmd.verb = EditVerb::TerrainPaint;
    cmd.node = UINT32_MAX;
    auto& f = m_world->terrainSource.hfield;
    cmd.landscapePatch.reserve(m_landscape.before.size());
    for (auto [index, old] : m_landscape.before) {
        const auto value = uint16_t(std::lround(
            65535.f *
            smvk::terrain::GlobalH01At(f, index % m_landscape.width, index / m_landscape.width)));
        if (old == value)
            continue;
        m_landscape.lastStrokeRaised += value > old;
        cmd.landscapePatch.push_back({index, old, value, m_landscape.hasOverride(index)});
    }
    m_landscape.before.clear();
    m_landscape.lastStrokeSamples = cmd.landscapePatch.size();
    if (cmd.landscapePatch.empty())
        return;
    m_landscape.applyOverrides(cmd.landscapePatch, true);
    if (brush_trace::current)
        brush_trace::current->samples += cmd.landscapePatch.size();
    m_placement.preview.dirty = true;
    PushDone(std::move(cmd));
}

void EditorApp::ReplayTerrainStroke(const EditCmd& cmd, bool forward) {
    if (auto* sample = brush_trace::current) {
        sample->tool = "sculpt";
        sample->action = forward ? "redo" : "undo";
        sample->samples += cmd.landscapePatch.size();
    }
    if (!m_landscape.loaded())
        return;
    m_landscape.applyOverrides(cmd.landscapePatch, forward);
    for (const auto& item : cmd.landscapePatch) {
        const auto value = forward ? item.after : item.before;
        m_landscape.paint(m_world->terrainSource.hfield, item.index, value);
    }
    m_placement.preview.dirty = true;
}
} // namespace editor

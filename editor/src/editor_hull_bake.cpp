// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_ray_crowns.h"
#include <Engine/Placement/baked_placement_runtime.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Placement/placement_eval.h>
#include <Engine/Renderer/ray_ground_bake.h>
#include <Engine/Renderer/ray_hulls.h>
#include <Engine/WorldPartition/env_tile_pak.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <glm/gtc/quaternion.hpp>

namespace editor {
namespace {
using namespace tour::ray_hulls;

// Inputs come from the authoring world, including off-screen tiles. Never
// depend on what the renderer happened to stream into its active slots.
struct HullJob {
    const tour::World& world;
    Plan plan;
    Bake bake;
    std::vector<std::string> palette;

    uint32_t material(const std::string& uri) {
        const auto i = std::find(palette.begin(), palette.end(), uri);
        if (i != palette.end())
            return uint32_t(i - palette.begin());
        palette.push_back(uri);
        return uint32_t(palette.size() - 1);
    }

    bool canopy(const crowns::Library* library, std::string_view contentPrefix) {
        crowns::Projector projector;
        std::vector<const crowns::Shape*> samples;
        const auto& src = world.terrainSource;
        const auto& collections = src.ecotopeCollections;
        if (!src.hasTerrain || !collections || collections->canopy.empty())
            return !library;
        const auto& field = src.hfield;
        const auto& meta = field.meta;
        const float side = tour::CanopyConfig::TileSize(meta);
        if (!field.valid() || !(side > 0) || !meta.hRes)
            return false;
        std::vector<tour::TrunkShape> shapes;
        std::vector<float> bottom;
        std::vector<uint32_t> materials;
        float reach = 0.f;
        for (const auto id : collections->canopy) {
            if (id >= collections->assets.size())
                return false;
            const auto& uri = collections->assets[id].uri;
            if (library) {
                const auto* shape = crowns::Find(*library, uri, contentPrefix);
                if (!shape) {
                    std::fprintf(stderr, "[HullBake] Missing crown asset '%s'\n", uri.c_str());
                    return false;
                }
                samples.push_back(shape);
                const auto extent = shape->reach * tour::CanopyConfig::MaxScale;
                if (extent > Plan::Width)
                    return false;
                reach = std::max(reach, extent);
            }
            const auto resolved = world.ResolveMeshAcrossClusters(uri);
            if (!resolved)
                return false;
            const auto count = shapes.size();
            for (const auto& item : world.drawItems) {
                if (item.mesh >= world.meshLocations.size())
                    continue;
                const auto& loc = world.meshLocations[item.mesh];
                if (loc.cluster != resolved->cluster || loc.handle != resolved->handle)
                    continue;
                const auto* mesh = world.GetMesh(item.mesh);
                const auto* mat = world.GetMaterial(item.material);
                if (!mesh || mesh->skinned || !mat || mat->alphaMode != tour::AlphaMode::Mask)
                    continue;
                const auto& geo = mesh->geometry;
                const auto size = geo.aabbMax - geo.aabbMin;
                shapes.push_back({std::max(.1f, (size.x + size.z) * .25f), size.y});
                reach = std::max(reach, shapes.back().radius * tour::CanopyConfig::MaxScale);
                bottom.push_back(geo.aabbMin.y);
                materials.push_back(material(uri));
                break;
            }
            if (shapes.size() == count)
                return false;
        }
        const tour::WorldMaskGrid masks{&src.masks,
                                        smvk::terrain::BlocksPerAxis(meta),
                                        smvk::terrain::kMaskTileRes,
                                        src.maskPages,
                                        meta.resolution,
                                        collections};
        const auto halo = tour::WorldTileHaloMeters(0, meta.hTileSize / float(meta.hRes));
        const glm::vec2 origin(meta.originX, meta.originZ);
        const auto center =
            glm::vec2(plan.x, plan.z) * float(Plan::Width) + float(Plan::Width) * .5f;
        const float half = plan.side() * .5f + reach;
        const auto lo = glm::max(origin, center - half);
        const auto hi = glm::min(origin + float(meta.worldSize), center + half);
        if (lo.x >= hi.x || lo.y >= hi.y)
            return true;
        const auto first = glm::ivec2(glm::floor(lo / side));
        const auto last = glm::ivec2(glm::ceil(hi / side));
        tour::WorldTileData data;
        std::vector<tour::TreeCylinder> trees;
        for (int z = first.y; z < last.y; ++z) {
            for (int x = first.x; x < last.x; ++x) {
                if (bake.overflow)
                    return false;
                if (!tour::BuildWorldTileDomain(
                        field, masks, side, x, z, halo, data, tour::CanopyConfig::Stride(meta)))
                    return false;
                trees.clear();
                tour::QueryCanopy(data, {x, 0, z}, shapes, lo, hi, trees);
                for (const auto& tree : trees) {
                    if (library) {
                        if (!projector.add(bake,
                                           plan,
                                           *samples[tree.species],
                                           {tree.root.x, tree.root.y, tree.root.z},
                                           tour::YawFromId(tree.id),
                                           tree.scale,
                                           materials[tree.species])) {
                            bake.overflow = true;
                            return false;
                        }
                        continue;
                    }
                    const float y = tree.root.y + tree.scale * bottom[tree.species];
                    bake.Add({tree.root.x,
                              tree.root.z,
                              y,
                              y + tree.height,
                              tree.radius,
                              tree.radius,
                              materials[tree.species],
                              true},
                             &plan);
                }
            }
        }
        return true;
    }

    void placed() {
        for (const auto& set : world.BakedPlacementCookedData()) {
            std::vector<uint32_t> ids(set.protoGeometry.size(), material(""));
            for (size_t id = 0; id < ids.size() && id < set.protoUris.size(); ++id) {
                const auto& uri = set.protoUris[id];
                if (uri.empty())
                    continue;
                ids[id] = material(uri);
                const auto resolved = world.ResolveMeshAcrossClusters(uri);
                if (!resolved)
                    continue;
                for (const auto& item : world.drawItems) {
                    if (item.mesh >= world.meshLocations.size())
                        continue;
                    const auto& loc = world.meshLocations[item.mesh];
                    if (loc.cluster == resolved->cluster && loc.handle == resolved->handle) {
                        const auto* mat = world.GetMaterial(item.material);
                        if (mat && mat->alphaMode == tour::AlphaMode::Blend)
                            ids[id] = UINT32_MAX;
                        break;
                    }
                }
            }
            for (const auto& tile : set.tiles) {
                if (bake.overflow)
                    return;
                for (const auto& inst : tile.instances) {
                    if (inst.prototypeId >= tile.localProtos.size())
                        continue;
                    const auto id = tile.localProtos[inst.prototypeId];
                    if (id >= ids.size() || ids[id] == UINT32_MAX)
                        continue;
                    const auto& p = set.protoGeometry[id];
                    const auto r = inst.rotation;
                    if (!p.indexCount || !(glm::dot(r, r) > 1.e-8f))
                        continue;
                    const auto rot = glm::mat3_cast(glm::normalize(glm::quat(r.w, r.x, r.y, r.z)));
                    const auto center =
                        inst.position + rot * ((p.boundsMin + p.boundsMax) * .5f * inst.scale);
                    const auto h = glm::abs((p.boundsMax - p.boundsMin) * .5f * inst.scale);
                    const auto radius =
                        glm::abs(rot[0]) * h.x + glm::abs(rot[1]) * h.y + glm::abs(rot[2]) * h.z;
                    bake.Add({center.x,
                              center.z,
                              center.y - radius.y,
                              center.y + radius.y,
                              radius.x,
                              radius.z,
                              ids[id],
                              false},
                             &plan);
                }
            }
        }
    }
};
} // namespace

bool EditorApp::AllowHullReplacement() {
    if (m_pendingHullFile.empty())
        return true;
    m_showHullPrompt = true;
    return false;
}

const char* EditorApp::HullAction(tcp::Action::RayOp op) {
    using Op = tcp::Action::RayOp;
    namespace fs = std::filesystem;
    // Saving only copies already published CPU bytes. It must still work
    // from the exit dialog with the panel closed or a different view active.
    const bool saving = op == Op::Save;
    if (!m_world || (!saving && (!m_wysiwyg || !m_wysiwygValid || m_previewUnlit || !m_rayPanel)))
        return "lit_required";
    if (m_bakeRunning || m_cookRunning || m_gameSession.Active() ||
        (m_wysiwyg && m_wysiwyg->BakeBusy()) || m_dragVp >= 0 || m_pending.active ||
        m_gizmoDragging || m_transposeDrag)
        return "busy";
    if (op == Op::RebuildGround) {
        const auto start = std::chrono::steady_clock::now();
        const auto& src = m_world->terrainSource;
        const auto& f = src.hfield;
        if (!src.hasTerrain || !f.valid())
            return "no_terrain";
        const auto nh = f.tilesPerAxis(), ns = smvk::terrain::BlocksPerAxis(f.meta);
        if (!ns || !nh || (!src.masks.empty() && src.masks.size() != size_t(ns) * ns))
            return "invalid_ground_tiles";
        // Preview the same final page the cooker generates. No writes to
        // the source, the saved placement bake or the project registry.
        GroundBake grid(f.meta);
        for (unsigned z = 0; z < nh; ++z)
            for (unsigned x = 0; x < nh; ++x)
                if (!grid.Height(x, z, f.Tile(size_t(z) * nh + x)))
                    return "invalid_ground_tiles";
        const bool unpainted = src.masks.empty() && !src.maskPages;
        if (!unpainted) {
            for (unsigned z = 0; z < ns; ++z)
                for (unsigned x = 0; x < ns; ++x) {
                    const auto i = size_t(z) * ns + x;
                    const auto& tile = src.maskPages ? src.maskPages->Sample<1>(i) : src.masks[i];
                    if (!grid.Mask(x, z, tile))
                        return "invalid_ground_tiles";
                }
        }
        std::vector<uint8_t> data;
        if (!grid.Finish(data, unpainted))
            return "invalid_ground_tiles";
        const auto size = data.size();
        const auto built = std::chrono::steady_clock::now();
        if (!m_wysiwyg->InstallRayGround(GroundPage::Own(std::move(data))))
            return "ground_upload_failed";
        m_wysiwyg->InvalidateBakeAll();
        const auto end = std::chrono::steady_clock::now();
        using Ms = std::chrono::duration<double, std::milli>;
        std::fprintf(stderr,
                     "[GroundBake] bytes=%zu build_ms=%.2f install_ms=%.2f\n",
                     size,
                     Ms(built - start).count(),
                     Ms(end - built).count());
        return nullptr;
    }
    const auto worldName = fs::path(m_tourPath).stem().string();
    const auto stem = tour::SceneBakeStem(worldName.empty() ? SceneIdForHost() : worldName);
    const auto file = saving && !m_pendingHullFile.empty() ? m_pendingHullFile : stem + ".rayhulls";
    const auto vfs = "gi/" + file;
    std::vector<uint8_t> bytes;
    const auto start = std::chrono::steady_clock::now();
    const bool measured = op == Op::RebuildCrowns;
    const bool rebuild = op == Op::Rebuild || measured;
    std::error_code ec;
    fs::path path;
    if (measured || !rebuild) {
        const auto project = fs::canonical(m_projectRoot, ec);
        if (m_projectRoot.empty() || ec ||
            fs::weakly_canonical(project / "bakes", ec) != project / "bakes" || ec)
            return "project_required";
        path = project / "bakes" / (measured ? "canopy.crowns" : file);
        if (fs::weakly_canonical(path, ec) != path || ec)
            return "invalid_bake_path";
    }
    if (rebuild) {
        if (!m_raySettings.cell)
            return "select_hull_cells";
        const auto target = ActiveCam().target;
        if (!(std::abs(target.x) < 1.e6f && std::abs(target.z) < 1.e6f))
            return "pivot_out_of_bounds";
        Plan plan{m_raySettings.cell - 1,
                  m_raySettings.openings,
                  int(std::floor(target.x / Plan::Width)),
                  int(std::floor(target.z / Plan::Width)),
                  m_raySettings.radius};
        if (!plan.valid())
            return "invalid_hull_plan";
        crowns::Library library;
        if (measured) {
            std::ifstream input(path, std::ios::binary | std::ios::ate);
            const auto size = input.tellg();
            if (size <= 0 || size > std::streamoff(crowns::MaxBytes))
                return "missing_crown_library";
            std::vector<uint8_t> data(static_cast<size_t>(size));
            input.seekg(0);
            if (!input.read(reinterpret_cast<char*>(data.data()), size) ||
                !crowns::Decode(data, library))
                return "invalid_crown_library";
        }
        HullJob job{*m_world, plan, {}, {}};
        job.placed();
        const auto placed = job.bake.stats.stamps;
        if (!job.canopy(measured ? &library : nullptr,
                        (fs::path(m_cook.contentDir) / "").generic_string()))
            return job.bake.overflow ? "reduce_hull_area"
                   : measured        ? "incomplete_crown_sources"
                                     : "missing_canopy_source";
        if (measured && placed == job.bake.stats.stamps)
            return "no_crowns_in_area";
        if (!job.bake.stats.stamps)
            return "no_placements_in_area";
        if (!job.bake.Build(plan.lod, plan.openings, plan.x, plan.z) ||
            !Encode(job.bake, plan, job.palette, bytes))
            return "reduce_hull_area";
    } else {
        if (op == Op::Save) {
            const auto live = m_world->ReadBakeBytes(vfs);
            if (live.empty() || (m_pendingHullFile.empty() &&
                                 (!m_wysiwyg || !m_wysiwyg->RayInspectionStatus().loaded)))
                return "no_bake";
            fs::create_directory(path.parent_path(), ec);
            if (ec)
                return "create_failed";
            const auto temp =
                path.parent_path() /
                (file + "." + std::to_string(start.time_since_epoch().count()) + ".tmp");
            std::ofstream output(temp, std::ios::binary);
            output.write(reinterpret_cast<const char*>(live.data()), std::streamsize(live.size()));
            output.close();
            if (output)
                fs::rename(temp, path, ec);
            if (!output || ec) {
                fs::remove(temp, ec);
                return "save_failed";
            }
            m_pendingHullFile.clear();
            Log("Saved bakes/" + file);
            return nullptr;
        }
        if (op != Op::Load)
            return "invalid_hull_action";
        if (!m_pendingHullFile.empty())
            return "unsaved_bake";
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (size <= 0 || size > std::streamoff(Asset::MaxBytes))
            return "missing_bake";
        bytes.resize(size_t(size));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char*>(bytes.data()), size))
            return "read_failed";
    }
    const auto built = std::chrono::steady_clock::now();
    if (m_world->pages.empty())
        return "no_world_page";
    if (!m_wysiwyg->InstallPlacementHulls(bytes))
        return "invalid_bake_or_upload_failed";
    if (!m_world->InjectBakePayload(vfs, std::move(bytes)))
        return "no_world_page";
    const auto state = m_wysiwyg->RayInspectionStatus();
    m_raySettings.cell = state.plan.lod + 1;
    m_raySettings.radius = state.plan.radius;
    m_raySettings.openings = state.plan.openings;
    if (rebuild)
        m_pendingHullFile = file;
    m_wysiwyg->InvalidateBakeAll();
    const auto end = std::chrono::steady_clock::now();
    using Ms = std::chrono::duration<double, std::milli>;
    std::fprintf(stderr,
                 "[HullBake] %s x=%d z=%d radius=%d lod=%d openings=%d stamps=%u triangles=%u "
                 "build_ms=%.2f install_ms=%.2f\n",
                 measured  ? "rebuild-crowns"
                 : rebuild ? "rebuild"
                           : "load",
                 state.plan.x,
                 state.plan.z,
                 state.plan.radius,
                 state.plan.lod,
                 state.plan.openings,
                 state.stats.stamps,
                 state.stats.triangles,
                 Ms(built - start).count(),
                 Ms(end - built).count());
    return nullptr;
}
} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_ray_placement.h"
#include <Engine/Asset/pak.h>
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

    crowns::Projector projector;
    const crowns::Library& library;
    std::string contentPrefix;

    // Measured samples carry their own geometry. Only bounds require a
    // resident mesh. Imported clouds already carry their own surface bounds.
    bool prototype(const std::string& uri,
                   const placement::RayOutput& output,
                   placement::RayPrototype& proto,
                   bool cloud = false) {
        proto.material = material(uri);
        if (output.shape == placement::RayShape::Isosurface) {
            proto.samples = crowns::Find(library, uri, contentPrefix);
            if (!proto.samples) {
                std::fprintf(
                    stderr, "[HullBake] Missing isosurface samples for '%s'\n", uri.c_str());
                return false;
            }
        }
        const auto resolved = world.ResolveMeshAcrossClusters(uri);
        if (resolved) {
            for (const auto& item : world.drawItems) {
                if (item.mesh >= world.meshLocations.size())
                    continue;
                const auto& loc = world.meshLocations[item.mesh];
                if (loc.cluster != resolved->cluster || loc.handle != resolved->handle)
                    continue;
                const auto* mesh = world.GetMesh(item.mesh);
                const auto* mat = world.GetMaterial(item.material);
                if (!mesh || mesh->skinned || !mat)
                    continue;
                if (mat->alphaMode == tour::AlphaMode::Blend) {
                    proto.material = UINT32_MAX;
                    return true;
                }
                if (!cloud) {
                    proto.lo = mesh->geometry.aabbMin;
                    proto.hi = mesh->geometry.aabbMax;
                }
                return true;
            }
        }
        return cloud || proto.samples;
    }

    bool canopy(placement::RaySelection& selection) {
        const auto& src = world.terrainSource;
        const auto& collections = src.ecotopeCollections;
        if (!src.hasTerrain || !collections || collections->canopy.empty())
            return false;
        const auto& field = src.hfield;
        const auto& meta = field.meta;
        const float side = tour::CanopyConfig::TileSize(meta);
        if (!field.valid() || !(side > 0) || !meta.hRes)
            return false;
        const auto& output = selection.output;
        const auto count = collections->canopy.size();
        if (output.prototype >= int(count))
            return false;
        // Keep every row in the selection table. Filtering before the shared
        // canopy query would change the species chosen for surviving trees.
        std::vector<tour::TrunkShape> shapes(count);
        std::vector<placement::RayPrototype> protos(count);
        for (size_t i = 0; i < count; ++i) {
            if (!output.matches(uint32_t(i)))
                continue;
            const auto id = collections->canopy[i];
            if (id >= collections->assets.size() ||
                !prototype(collections->assets[id].uri, output, protos[i]))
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
        const float half = plan.side() * .5f + Plan::Width;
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
                    const auto& proto = protos[tree.species];
                    if (!output.matches(tree.species) || proto.material == UINT32_MAX)
                        continue;
                    tour::RenderInstance inst;
                    inst.position = tree.root;
                    inst.scale = glm::vec3(tree.scale);
                    inst.prototypeId = tree.species;
                    inst.stableLow = tree.id.w[0];
                    const float halfYaw = .5f * tour::YawFromId(tree.id);
                    inst.rotation = {0, std::sin(halfYaw), 0, std::cos(halfYaw)};
                    if (!selection.consider(inst, proto))
                        return false;
                }
            }
        }
        return true;
    }

    bool placed(placement::RaySelection& selection) {
        bool matched = false;
        const auto& output = selection.output;
        for (const auto& set : world.BakedPlacementCookedData()) {
            std::vector<placement::RayPrototype> protos(set.protoGeometry.size());
            for (size_t id = 0; id < protos.size(); ++id) {
                const auto& p = set.protoGeometry[id];
                auto& proto = protos[id];
                if (!p.indexCount || !output.matches(uint32_t(id))) {
                    proto.material = UINT32_MAX;
                    continue;
                }
                matched = true;
                proto.lo = p.boundsMin;
                proto.hi = p.boundsMax;
                if (!prototype(id < set.protoUris.size() ? set.protoUris[id] : std::string{},
                               output,
                               proto,
                               true))
                    return false;
            }
            for (const auto& tile : set.tiles) {
                for (auto inst : tile.instances) {
                    if (inst.prototypeId >= tile.localProtos.size())
                        return false;
                    inst.prototypeId = tile.localProtos[inst.prototypeId];
                    if (inst.prototypeId >= protos.size())
                        return false;
                    const auto& proto = protos[inst.prototypeId];
                    if (proto.material != UINT32_MAX && !selection.consider(inst, proto))
                        return false;
                }
            }
        }
        return matched;
    }

    bool layer(placement::RaySelection& selection,
               const tour::PrototypeTable& table,
               std::span<const tour::RenderInstance> instances) {
        std::vector<placement::RayPrototype> protos(table.size());
        for (uint32_t i = 0; i < protos.size(); ++i)
            if (selection.output.matches(i) &&
                !prototype(table.at(i).assetUri, selection.output, protos[i]))
                return false;
        for (const auto& inst : instances) {
            if (!selection.output.matches(inst.prototypeId))
                continue;
            if (inst.prototypeId >= protos.size())
                return false;
            const auto& proto = protos[inst.prototypeId];
            if (proto.material != UINT32_MAX && !selection.consider(inst, proto))
                return false;
        }
        return true;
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
        m_gizmoDragging || m_transposeDrag || m_placement.painting())
        return "busy";
    if (op == Op::Graph) {
        if (m_placement.openRayGraph())
            AutosaveTour();
        ImGui::SetWindowFocus("Placement Graph");
        return nullptr;
    }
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
        std::vector<GroundFocus> groundFocus;
        AppendGroundFocus(groundFocus, m_world->m_hierarchy, [&](auto node) {
            return m_deletedNodes.contains(node);
        });
        GroundBake grid(f.meta, groundFocus);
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
        const auto crc = tour::PakCrc32(data.data(), data.size());
        if (!m_wysiwyg->InstallRayGround(GroundPage::Own(std::move(data), crc)))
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
    const bool rebuild = op == Op::Rebuild || op == Op::RebuildCrowns;
    placement::RayPlan outputs;
    if (rebuild) {
        outputs = placement::CompileRayPlan(m_placement.graphs);
        if (!outputs.error.empty()) {
            Log(outputs.error);
            return "invalid_rt_graph";
        }
        if (outputs.graphs.empty())
            return "no_active_rt_outputs";
        if (op == Op::RebuildCrowns && !outputs.measured)
            return "select_isosurface_in_graph";
    }
    const bool measured = outputs.measured;
    std::error_code ec;
    fs::path path;
    if (measured || !rebuild) {
        const auto project = fs::canonical(m_projectRoot, ec);
        if (m_projectRoot.empty() || ec ||
            fs::weakly_canonical(project / "bakes", ec) != project / "bakes" || ec)
            return "project_required";
        path = project / "bakes";
        if (!rebuild)
            path /= file;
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
        std::string activeBundle;
        HullJob job{*m_world,
                    plan,
                    {},
                    {},
                    {},
                    library,
                    (fs::path(m_cook.contentDir) / "").generic_string()};
        for (const auto& [graphId, branches] : outputs.graphs) {
            std::vector<tour::RenderInstance> instances;
            std::unique_ptr<placement::PreviewCache> layer;
            for (const auto& output : branches) {
                // Only one bounded library is resident at a time. Selection
                // and all its sample pointers die at the end of the branch.
                if (output.shape == placement::RayShape::Isosurface &&
                    activeBundle != output.bundle) {
                    const auto bundle = path / (output.bundle + ".crowns");
                    if (fs::weakly_canonical(bundle, ec) != bundle || ec)
                        return "invalid_bake_path";
                    std::ifstream input(bundle, std::ios::binary | std::ios::ate);
                    const auto size = input.tellg();
                    if (size <= 0 || size > std::streamoff(crowns::MaxBytes)) {
                        Log("Missing or oversized sample bundle " + output.bundle);
                        return "missing_crown_library";
                    }
                    std::vector<uint8_t> data(static_cast<size_t>(size));
                    input.seekg(0);
                    if (!input.read(reinterpret_cast<char*>(data.data()), size) ||
                        !crowns::Decode(data, library))
                        return "invalid_crown_library";
                    activeBundle = output.bundle;
                }
                placement::RaySelection selection{output, plan};
                const auto before = job.bake.stats.stamps;
                if (output.source == placement::NodeKind::Layer) {
                    // Private evaluation uses the graph's authored budget and
                    // all its painted cells, even for an inactive graph.
                    if (!layer) {
                        layer = std::make_unique<placement::PreviewCache>();
                        EvaluatePlacement(graphId, *layer, &instances);
                        if (!layer->ok) {
                            Log(layer->error);
                            return "rt_layer_evaluation_failed";
                        }
                    }
                    if (!job.layer(selection, layer->compiled.prototypes, instances))
                        return "invalid_rt_prototype";
                } else if (output.source == placement::NodeKind::Canopy) {
                    if (!job.canopy(selection))
                        return "invalid_rt_canopy";
                } else if (output.source == placement::NodeKind::Clouds) {
                    if (!job.placed(selection))
                        return "invalid_rt_cloud";
                } else {
                    return "invalid_rt_graph";
                }
                if (!selection.emit(job.bake, job.projector))
                    return "check_hull_extent_or_budget";
                std::fprintf(
                    stderr,
                    "[HullBake] graph=%llu node=%u shape=%d eligible=%zu kept=%zu stamps=%u\n",
                    static_cast<unsigned long long>(graphId),
                    output.node,
                    int(output.shape),
                    selection.eligible,
                    selection.kept,
                    job.bake.stats.stamps - before);
            }
        }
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
    if (rebuild) {
        m_placement.rememberRayInputs();
        m_pendingHullFile = file;
    } else {
        // RHUL stores final triangles, never the source graph.
        m_placement.forgetRayInputs();
    }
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

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Exercise the real editor history, file writer and loader without a window or GPU.
#include "editor_app.h"
#include "editor_camera_gestures.h"
#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Scene/scene.h>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace editor {
namespace fs = std::filesystem;

namespace {
void require(bool ok, const std::string& message) {
    if (!ok)
        throw std::runtime_error(message);
    std::cout << "PASS " << message << std::endl;
}
std::string bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}
void populate(tour::TransformHierarchy& scene) {
    for (const char* name : {"Root", "Left", "Right"}) {
        const bool root = scene.hierarchy.empty();
        const int node = addNode(scene, root ? -1 : 0, root ? 0 : 1);
        scene.localTransform[node] = glm::mat4(1);
        SetNodeNameIndex(scene, node, uint32_t(scene.nodeNames.size()));
        scene.nodeNames.push_back(name);
    }
}
} // namespace

struct CommandPersistenceFixture {
    static std::unique_ptr<EditorApp> open(const fs::path& path) {
        auto app = std::make_unique<EditorApp>();
        app->m_world = tour::MakeProcess<tour::World>();
        populate(app->m_world->m_hierarchy);
        app->m_world->pageMergedNodes = {{0, 1, 2}};
        app->m_sourceSlots = {0, 1, 2};
        app->m_gltfPath = path.string();
        app->m_tourPath = path.string();
        return app;
    }

    static void importReference(const fs::path& path) {
        auto app = open(path);
        app->m_projectRoot = path.parent_path().generic_string();
        const auto mesh = path.parent_path() / "Lab.geometry";
        std::ofstream(mesh) << "geometry";
        app->m_references.resize(2);
        app->m_references[0].root = true;
        app->m_references[0].source = "Root.geometry";
        auto& ref = app->m_references[1];
        ref.name = "Lab";
        ref.guid = "0123456789abcdef0123456789abcdef";
        ref.hasTranslate = true;
        ref.translate.x = 7.f;
        app->m_refResolved = {"", mesh.generic_string()};
        app->m_refPlaceholders = {UINT32_MAX, 1};
        ::tour::setNodeName(app->m_world->m_hierarchy, 1, "REF Lab", false);
        auto& binding = app->m_referenceLayout.prefabs[1];
        binding.layers.push_back({"Lab.tour", 123});
        binding.firstLocalNode = 1;
        binding.localEdits = "rename -n 1 \"Work lamp\";\n";
        app->SetSelection(1);
        require(!app->ImportSceneReference(0), "reject root import");
        app->m_referenceLayout.unloaded.insert(1);
        require(!app->ImportSceneReference(1), "reject unloaded import");
        app->m_referenceLayout.unloaded.clear();
        require(app->ImportSceneReference(1) && app->m_selected == 1 && app->TourDirty() &&
                    ::tour::getNodeName(app->m_world->m_hierarchy, 1) == "Lab" &&
                    !app->IsRefPlaceholder(1) && app->ReferenceForNode(1) == SIZE_MAX &&
                    !app->IsPrefabReference(1) && !app->ImportSceneReference(1),
                "import detaches once without disturbing selection");
        require(app->Undo() && app->IsPrefabReference(1) && app->ReferenceForNode(1) == 1 &&
                    ::tour::getNodeName(app->m_world->m_hierarchy, 1) == "REF Lab" &&
                    app->m_references[1].guid == "0123456789abcdef0123456789abcdef",
                "undo restores occurrence and prefab identity");
        require(app->Redo() && app->SaveTour(), "redo and save imported source");
        std::string err;
        tour::Doc saved;
        require(tour::LoadTour(path.string(), saved, err) && saved.references.size() == 2 &&
                    saved.references[1].local && saved.references[1].localRoot &&
                    saved.references[1].source == "Lab.geometry" &&
                    saved.references[1].translate.x == 7.f &&
                    saved.references[1].localEdits.find("Work lamp") != std::string::npos &&
                    bytes(path).find("0123456789abcdef0123456789abcdef") == std::string::npos,
                "saved scene owns the placement and edits without the prefab GUID");
    }

    static inline int starts = 0, stops = 0, ticks = 0;
    static inline std::vector<tour_node_v1> captured;
    static inline std::vector<uint8_t> recording;
    static inline uint64_t instance = 0, asset = 0;

    static int32_t TOUR_CALL linked(const tour_play_context_v1* in, tour_play_session_v1* out) {
        if (!tour_play_valid_v1(in, out))
            return TOUR_BAD_REQUEST;
        ++starts;
        const auto& api = *in->host;
        instance = in->instance_id;
        uint64_t count = 0;
        if (api.node_count(api.user, in->scene, &count) != TOUR_OK)
            return TOUR_GAME_ERROR;
        captured.resize(size_t(count));
        for (size_t i = 0; i < count; ++i)
            if (api.node_at(api.user, in->scene, i, &captured[i]) != TOUR_OK)
                return TOUR_GAME_ERROR;
        recording.clear();
        if (in->mode == TOUR_REPLAY) {
            recording.assign(in->replay_data, in->replay_data + in->replay_size);
            if (recording.size() != 3 || recording[0] != instance || recording[1] != 0 ||
                recording[2] != 42)
                return TOUR_BAD_REQUEST;
        }
        if (instance != 1) {
            if (count != 2 || api.asset_at(api.user, in->scene, 2, 0, &asset) != TOUR_OK ||
                api.asset_at(api.user, in->scene, 1, 0, &asset) != TOUR_UNSUPPORTED ||
                api.asset_at(api.user, in->scene, 3, 0, &asset) != TOUR_BAD_REQUEST)
                return TOUR_GAME_ERROR;
        }
        out->tick = [](void*, double) -> int32_t {
            ++ticks;
            return TOUR_OK;
        };
        out->stop = [](void*) { ++stops; };
        return TOUR_OK;
    }

    static void thumbnails(const fs::path& path) {
        auto page = std::make_unique<tour::WorldPage>(nullptr);
        auto app = open(path);
        auto& world = *app->m_world;
        const auto guid = tour::GenerateUuid();
        const auto material = page->materials.create(tour::Material{});
        page->RegisterMaterialUri("asset://" + guid, material);
        world.materialLocations.push_back({page.get(), material});
        app->m_workspace = Workspace::World;
        app->m_projectRoot = path.parent_path().string();
        std::string err;
        std::ofstream(path) << "guid=" << guid << "\n";
        const auto thumb = path.string() + ".png";
        std::ofstream(thumb) << "previous";
        require(app->m_assetDb.Open(app->m_projectRoot, app->m_projectRoot, err) &&
                    app->m_assetDb.AdoptFile(path.string(), guid, "material", err),
                "thumbnail registry");
        const auto revision = world.materialValueRevision;
        using Op = tcp::Action::ThumbnailOp;
        tcp::Action a{};
        a.verb = tcp::Verb::Thumbnail;
        std::copy(guid.begin(), guid.end(), a.term.begin());
        auto run = [&](Op op) {
            a.thumbnail = op;
            return app->TcpThumbnail(a);
        };
        auto error = [&](Op op, std::string_view code) {
            const auto response = run(op);
            return response.error && code == response.error;
        };
        require(error(Op::Sphere, "active_required"), "thumbnail requires an active work unit");
        a.mode = tcp::WorkMode::Active;
        require(!run(Op::Cube).error && app->PreviewMaterial() && app->m_previewGuid == guid,
                "material preview round trips an imported asset URI");
        require(revision == world.materialValueRevision && world.TakeMaterialDirtySlots().empty(),
                "material preview does not invalidate texture demand");
        require(error(Op::SaveCube, "project_read_only"), "thumbnail requires project permission");
        app->m_tcpConfig.projectWrites = true;
        require(error(Op::SaveCube, "stale_preview"), "no export before first render");
        app->m_previewReady = true;
        require(error(Op::SaveSphere, "stale_preview"), "thumbnail rejects a stale shape");
        require(!run(Op::SaveCube).error && fs::equivalent(app->m_matBallOutPath, thumb),
                "thumbnail queues only the registered sidecar");
        app->ExportMatBallPng();
        require(bytes(thumb) == "previous" && std::string_view(app->m_thumbnailSave) == "failed",
                "failed GPU readback preserves previous thumbnail");
        std::ofstream(path) << "guid=" << tour::GenerateUuid() << "\n";
        require(error(Op::SaveCube, "invalid_asset"), "thumbnail rejects replaced source");
        std::ofstream(path) << "guid=" << guid << "\n";
        ++world.materialTopologyRevision;
        require(!app->PreviewMaterial() && error(Op::SaveCube, "stale_preview"),
                "thumbnail never follows a recycled material slot");
        app->DropTextureThumbs();
        require(!app->m_showMaterialPreview && app->m_previewGuid.empty() &&
                    app->m_matBallOutPath.empty(),
                "thumbnail resets with its scene");
    }

    static void play(const fs::path& path) {
        auto app = open(path);
        app->SetGameEntry(&linked);
        auto& world = *app->m_world;
        auto& scene = world.m_hierarchy;
        auto append = [&](int parent, int level) {
            const int node = addNode(scene, parent, level);
            scene.localTransform[node] = glm::mat4(1);
            world.pageMergedNodes[0].push_back(node);
            app->m_sourceSlots.push_back(node);
            return node;
        };
        // Same actor, two placements under different parent transforms.
        append(1, 2);
        append(2, 2);
        append(3, 3);
        append(4, 3);
        for (uint32_t i = 0; i < 2; ++i) {
            auto& ref = app->m_references.emplace_back();
            ref.name = i == 0 ? "West" : "East";
            ref.source = "content/actor.tour";
            app->m_refPlaceholders.push_back(i + 3);
            tour::SceneAudioSource audio{};
            audio.sounds.push_back(tour::AudioSoundRef{"step", "step.wav", 4001 + i, 1.0f, true});
            SetAudioSource(scene, 5 + i, audio);
        }
        scene.localTransform[0][3].x = 1000;
        scene.localTransform[1][3].x = -20;
        scene.localTransform[2][3].x = 20;
        scene.localTransform[3][3].x = -2;
        scene.localTransform[4][3].x = 2;
        std::ofstream(path, std::ios::binary) << "original";
        const auto disk = bytes(path);
        require(app->QueueGamePlay(3), "queue right instance");
        EditCmd move;
        move.verb = EditVerb::Translate;
        move.node = 6;
        move.afterVec = {7.f, 8.f, 9.f};
        app->Do(move);
        const auto cursor = app->m_historyCursor;
        const auto position = scene.localTransform[6];
        require(cursor && app->TourDirty() && position[3].x == 7, "unsaved edit before dispatch");
        app->ApplyGamePlayRequest();
        app->TickGamePlay(.016f);
        require(app->m_gameSession.Active() && starts == 1 && ticks == 1 && instance == 3 &&
                    captured.size() == 2 && captured[0].parent_id == 0 &&
                    captured[0].local[12] == 1022 && captured[1].parent_id == 1 &&
                    captured[1].local[12] == 7 && asset == 4002,
                "only right instance, including unsaved edits, world placement and scoped assets");
        app->m_playQueue.Stop();
        app->ApplyGamePlayRequest();
        app->TickGamePlay(.016f);
        require(stops == 1 && ticks == 1 && !app->m_gameSession.Active() && bytes(path) == disk &&
                    app->TourDirty() && cursor == app->m_historyCursor &&
                    position == scene.localTransform[6],
                "stop preserves scene, disk, dirty state and history");
        require(app->QueueGamePlay(2), "queue left instance");
        app->ApplyGamePlayRequest();
        require(instance == 2 && captured.size() == 2 && captured[0].local[12] == 978 &&
                    captured[1].local[12] == 0 && asset == 4001,
                "same source resolves independently on the left");
        app->StopGamePlay();
        require(stops == 2 && app->Undo() && scene.localTransform[6][3].x == 0 && app->Redo() &&
                    scene.localTransform[6] == position,
                "undo and redo still operate on right instance");

        const auto file = path.parent_path() / "play.bin";
        std::ofstream(file, std::ios::binary).write("\x03\0\x2a", 3);
        require(app->QueueGamePlay(2, false, &file), "queue recording for wrong scene");
        app->ApplyGamePlayRequest();
        require(!app->m_gameSession.Active() && stops == 2,
                "wrong instance refuses replay with no fallback");
        std::ofstream(file, std::ios::binary).write("bad", 3);
        require(app->QueueGamePlay(3, false, &file), "queue corrupt recording");
        app->ApplyGamePlayRequest();
        require(!app->m_gameSession.Active() && stops == 2, "corrupt replay does not fall back");
        std::ofstream(file, std::ios::binary).write("\x03\0\x2a", 3);
        require(app->QueueGamePlay(3, false, &file), "queue compatible recording");
        fs::remove(file);
        app->ApplyGamePlayRequest();
        require(app->m_gameSession.Active() && recording == std::vector<uint8_t>{3, 0, 42},
                "replay owns embedded zero bytes through entry");
        require(app->QueueGamePlay(3, true), "queue restart");
        app->ApplyGamePlayRequest();
        require(app->m_gameSession.Active() && recording.empty() && stops == 3,
                "restart is fresh play");
        app->StopGamePlay();
        const int before = starts;
        require(app->QueueGamePlay(3), "queue before document replacement");
        app->StopGamePlay();
        app->ApplyGamePlayRequest();
        require(starts == before && stops == 4 && !app->m_playBridge.metrics.nodes &&
                    !app->m_playBridge.metrics.recordingBytes,
                "document replacement cancels queued entry and retires old metrics");
        app->StopGamePlay();
        require(app->m_playMessage.empty(), "idle replacement retires stale game messages");
        require(app->QueueGamePlay(3), "queue before reference replacement");
        std::swap(app->m_refPlaceholders[0], app->m_refPlaceholders[1]);
        app->ApplyGamePlayRequest();
        require(starts == before, "ordinal reuse cannot launch another reference");
        app->m_referenceLayout.unloaded.insert(0);
        require(!app->QueueGamePlay(2), "unloaded reference is not widened to root");
        app->m_tourPath.clear();
        app->m_gltfPath.clear();
        require(app->QueueGamePlay(1), "sourceless root allowed");
        app->ApplyGamePlayRequest();
        require(instance == 1 && captured.size() == 7, "root enumerates the authored hierarchy");
        app->StopGamePlay();
    }

    static void orphan(const fs::path& path) {
        auto app = open(path);
        tour::Doc doc;
        auto& move = doc.commands.emplace_back();
        move.verb = tour::Verb::SetTranslate;
        move.uuid = tour::GenerateUuid();
        const auto missing = move.uuid;
        move.node = 1;
        move.vec = {8.f, 0.f, 0.f};
        auto& cube = doc.commands.emplace_back();
        cube.verb = tour::Verb::SetCubemapAttr;
        cube.uuid = tour::GenerateUuid();
        const auto cubeKey = cube.uuid;
        cube.node = UINT32_MAX;
        cube.text = "radius";
        cube.number = 8;
        std::string err;
        require(tour::SaveTour(path.string(), doc, err) && app->LoadTour(),
                "read stale UUID from disk");
        require(app->m_orphanTourCmds.size() == 2 &&
                    app->m_world->m_hierarchy.localTransform[1][3].x == 0.f,
                "stale UUID cannot edit reused slot");
        require(app->SaveTour(), "unresolved input can be saved");
        tour::Doc after;
        require(tour::LoadTour(path.string(), after, err), "load saved unresolved input");
        const auto found =
            std::find_if(after.commands.begin(), after.commands.end(), [&](const auto& c) {
                return c.verb == tour::Verb::SetTranslate && c.uuid == missing && c.node == 1 &&
                       c.vec.x == 8.f;
            });
        require(found != after.commands.end(), "orphan identity and value survive");
        require(std::any_of(after.commands.begin(),
                            after.commands.end(),
                            [&](const auto& c) {
                                return c.verb == tour::Verb::SetCubemapAttr && c.uuid == cubeKey &&
                                       c.node == UINT32_MAX && c.number == 8;
                            }),
                "UUID-only cubemap edit survives without becoming a family reference");
        auto fresh = open(path);
        tour::SetNodeUuid(fresh->m_world->m_hierarchy, 2, missing);
        require(fresh->LoadTour() && fresh->m_orphanTourCmds.size() == 1 &&
                    fresh->m_world->m_hierarchy.localTransform[2][3].x == 8.f,
                "restored identity follows moved slot");
        tour::Command attr;
        attr.verb = tour::Verb::SetAudioAttr;
        attr.name = "Right"; // a payload, not a key
        attr.uuid = tour::GenerateUuid();
        uint32_t target = 0;
        require(!tour::ResolveCommandTarget(fresh->m_world->m_hierarchy, attr, 1, target),
                "attribute payload cannot resolve a stale key");
    }

    static void terrainPivot(const fs::path& path) {
        auto app = open(path);
        auto& field = app->m_world->terrainSource.hfield;
        field.meta.worldSize = field.meta.hTileSize = 128;
        field.meta.originX = field.meta.originZ = -64;
        field.meta.hRes = 32;
        field.meta.baseY = -5;
        field.meta.range = 10;
        field.tiles.emplace_back(field.meta.HeightBytes(), 128);
        app->m_landscape.ready = true;
        app->SetupDefaultCameras();
        auto& vp = app->m_viewports[0];
        vp.rect = {0, 0, 800, 600};
        for (int index : {0, 1}) {
            vp.camIdx = index;
            auto& cam = app->ActiveCam();
            if (index == 0) {
                cam.target = glm::vec3(0.f);
                cam.dist = 18.f;
                cam.pitch = -.65f;
                cam.yaw = .35f;
            }
            auto matrix = [&] { return EditorCamProj(cam, 4.f / 3.f) * EditorCamView(cam); };
            auto screen = [&] {
                const auto clip = matrix() * glm::vec4(cam.pivot(), 1.f);
                return glm::vec2(clip) / clip.w;
            };
            vp.viewProj = matrix();
            require(!app->FocusTerrain(0, 580, 330, .1f) && !cam.terrainFocus,
                    "nearer geometry blocks the terrain pick");
            require(app->FocusTerrain(0, 580, 330, 1000.f), "pick off-center terrain");
            app->ClearSelection();
            require(vp.viewProj == matrix() && cam.terrainFocus && cam.target != cam.pivot(),
                    "terrain click changes only the anchor");
            const auto point = cam.pivot();
            const auto pixel = screen();
            require(glm::distance(pixel, glm::vec2(.45f, .1f)) < .002f, "anchor under cursor");
            const float distance = glm::distance(EditorCamEye(cam), point);
            if (index == 0) {
                OrbitGesture{60, 30, 0, true, false, false}.apply(cam, 500.f);
                require(glm::distance(pixel, screen()) < .0001f && cam.pivot() == point &&
                            std::abs(glm::distance(EditorCamEye(cam), point) - distance) < .001f &&
                            matrix() != vp.viewProj,
                        "orbit around the hit without dragging it to center");
            }
            const float size = cam.orthoHalfH;
            OrbitGesture{0, 0, 1, false, false, false}.apply(cam, 500.f);
            require(glm::distance(pixel, screen()) < .0001f && cam.pivot() == point &&
                        (index ? cam.orthoHalfH < size
                               : glm::distance(EditorCamEye(cam), point) < distance),
                    "wheel zoom keeps the picked point fixed");
            OrbitGesture{0, -30, 0, false, false, true}.apply(cam, 500.f);
            require(glm::distance(pixel, screen()) < .0001f && cam.pivot() == point,
                    "drag zoom keeps the picked point fixed");
            OrbitGesture{24, 10, 0, false, true, false}.apply(cam, 500.f);
            require(glm::distance(pixel, screen()) < .0001f && cam.pivot() != point,
                    "pan translates the pivot along with the camera");
            require(app->FrameSelection() && glm::length(screen()) < .0001f,
                    "explicit frame centers the working point");
        }
    }

    static void terrain(const fs::path& path) {
        auto app = open(path);
        app->m_world->EnsureDynamicPage(nullptr).SetOfflineMode(true);
        EditCmd group;
        group.verb = EditVerb::CreateTerrain;
        group.afterText = "Hill";
        group.beforeParent = 0;
        group.node2 = (1u << 16) | 2;
        group.vec4 = {16, 17, 0, 0.1f};
        app->Do(group);
        const uint32_t id = app->m_history.back().node;
        auto& heights = app->m_terrainGroups.at(id).data.heights.heights;
        require(app->m_world->meshLocations.size() == 2, "two CPU terrain tiles created");
        const auto flat = heights;
        EditCmd stroke;
        stroke.verb = EditVerb::TerrainPaint;
        stroke.node = id;
        stroke.groupStroke.dabs.push_back({tour::TerrainBrushOp::Raise, {7, 8, 4, 0}, .75, {}});
        stroke.groupStroke.dabs.push_back({tour::TerrainBrushOp::Lower, {9, 8, 3, 0}, .25, {}});
        app->Do(stroke);
        const auto sculpted = heights;
        require(flat != sculpted && app->Undo() && heights == flat,
                "whole drag undone across two tiles");
        require(app->Redo() && heights == sculpted && app->SaveTour(),
                "whole drag redone and saved");
        tour::Doc doc;
        std::string err;
        require(tour::LoadTour(path.string(), doc, err), "read terrain rows");
        std::vector<std::string> dabs;
        for (const auto& c : doc.commands)
            if (c.verb == tour::Verb::TerrainPaint)
                dabs.push_back(c.text + (c.flag ? "+" : ""));
        require(dabs == std::vector<std::string>{"raise", "lower+"},
                "preserve dab order and grouping");
        auto cooked = std::make_unique<tour::WorldPage>(nullptr);
        cooked->SetOfflineMode(true);
        populate(cooked->m_hierarchy);
        const bool ok = tour::ApplyTourToCluster(*cooked, doc, nullptr, &err);
        require(ok, "strict terrain replay " + err);
        auto restored = open(path);
        restored->m_world->EnsureDynamicPage(nullptr).SetOfflineMode(true);
        require(restored->LoadTour() &&
                    restored->m_terrainGroups.at(id).data.heights.heights == sculpted,
                "same heights after editor reload");
        const auto paint =
            std::find_if(restored->m_history.begin(),
                         restored->m_history.end(),
                         [](const auto& edit) { return edit.verb == EditVerb::TerrainPaint; });
        require(paint != restored->m_history.end() && paint->groupStroke.dabs.size() == 2,
                "reload groups both dabs into one history step");
    }

    static void structural(const fs::path& path) {
        auto app = open(path);
        EditCmd group;
        group.verb = EditVerb::CreateTransform;
        group.afterText = "Group";
        group.node2 = 0;
        group.svec = glm::vec3(1);
        app->Do(group);
        const auto groupNode = app->m_history.back().node;
        EditCmd move;
        move.verb = EditVerb::Translate;
        move.node = groupNode;
        move.afterVec = {2, 3, 4};
        app->Do(move);
        EditCmd reparent;
        reparent.verb = EditVerb::Parent;
        reparent.node = groupNode;
        reparent.node2 = 2;
        reparent.beforeParent = 0;
        app->Do(reparent);
        require(app->SaveTour(), "live transform and parent can be saved");
        auto reload = open(path);
        require(reload->LoadTour() && reload->m_world->m_hierarchy.hierarchy.size() > groupNode &&
                    reload->m_world->m_hierarchy.hierarchy[groupNode].parent == 2 &&
                    reload->m_world->m_hierarchy.localTransform[groupNode][3].x == 2.f,
                "local child placement carried by create");
        EditCmd remove;
        remove.verb = EditVerb::Delete;
        remove.node = groupNode;
        app->Do(remove);
        require(app->SaveTour(), "deleted local creation can be omitted");
        tour::Doc doc;
        std::string error;
        require(tour::LoadTour(path.string(), doc, error) && doc.commands.empty(),
                "no dangling edit on removed creation");
    }

    static void gesture(const fs::path& path) {
        auto app = open(path);
        EditCmd gesture;
        gesture.verb = EditVerb::TransformGesture;
        gesture.transformVerb = EditVerb::Translate;
        for (auto node : {1u, 2u}) {
            glm::mat4 after(1.f);
            after[3].x = float(node);
            gesture.transforms.push_back({node, glm::mat4(1.f), after});
        }
        app->Do(gesture);
        require(app->SaveTour(), "multi-node gesture saves");
        const auto original = bytes(path);
        tour::Doc doc;
        std::string err;
        require(tour::LoadTour(path.string(), doc, err) && doc.commands.size() == 2 &&
                    doc.commands[0].verb == tour::Verb::SetTranslate && doc.commands[0].node == 1 &&
                    doc.commands[1].verb == tour::Verb::SetTranslate && doc.commands[1].node == 2,
                "gesture expands to ordered component rows");
        app->m_sourceSlots[2] = UINT32_MAX;
        require(!app->SaveTour() && original == bytes(path), "cannot publish half a gesture");
    }

    static void savePoint(const fs::path& path) {
        auto app = open(path);
        const auto rename = [&](const char* from, const char* to) {
            EditCmd c;
            c.verb = EditVerb::Rename;
            c.node = 1;
            c.beforeText = from;
            c.afterText = to;
            app->Do(std::move(c));
        };
        app->EnsureExportSettingsNode();
        require(!app->TourDirty() && app->m_historyCursor != 0, "load seeds a clean history");
        const auto recovery = app->AutosavePath();
        rename("Left", "First");
        require(app->TourDirty() && fs::exists(recovery), "command writes recovery");
        require(app->Undo() && !app->TourDirty() && !fs::exists(recovery),
                "undo to load clears the prompt and this session's recovery");
        require(app->Redo() && app->TourDirty() && fs::exists(recovery),
                "redo writes a fresh recovery");
        require(app->SaveTour() && !app->TourDirty(), "explicit save advances the checkpoint");
        const auto saved = bytes(path);
        require(app->Undo() && app->TourDirty() && fs::exists(recovery),
                "undo past save is a change");
        require(app->Redo() && !app->TourDirty() && !fs::exists(recovery), "redo to save is clean");
        require(app->Undo(), "return to fork");
        rename("Left", "Other");
        require(app->TourDirty() && fs::exists(recovery) && bytes(path) == saved,
                "same cursor on a different branch stays dirty");
        require(app->Undo() && app->Redo() && app->TourDirty() && !app->Redo(),
                "discarded redo tail cannot restore a checkpoint");
        require(app->Undo() && app->SaveTour() && !app->TourDirty(), "save partway through undo");
        require(app->Redo() && app->TourDirty() && app->Undo() && !app->TourDirty(),
                "a save in the middle preserves reachable redo");
        require(app->AutosaveTour() && app->TourDirty(), "out-of-history edit");
        rename("Left", "Again");
        require(app->Undo() && app->TourDirty() && fs::exists(recovery),
                "undo cannot clear unrelated document edits");
        require(app->SaveTour() && !app->TourDirty() && !fs::exists(recovery),
                "explicit save clears direct edits");
    }

    static void run(const fs::path& path) {
        require(DescribeEdit(EditVerb::Count).persistence == EditPersistence::Invalid,
                "reject invalid verb");
        auto app = open(path);
        EditCmd rename;
        rename.verb = EditVerb::Rename;
        rename.node = 1;
        rename.beforeText = "Left";
        rename.afterText = "Intermediate";
        app->Do(rename);
        rename.beforeText = rename.afterText;
        rename.afterText = "Renamed";
        app->Do(rename);
        EditCmd parent;
        parent.verb = EditVerb::Parent;
        parent.node = 1;
        parent.node2 = 2;
        parent.beforeParent = 0;
        app->Do(parent);
        auto& scene = app->m_world->m_hierarchy;
        require(app->Undo() && scene.hierarchy[1].parent == 0, "undo parent");
        require(app->Redo() && scene.hierarchy[1].parent == 2, "redo parent");
        EditCmd camera;
        camera.verb = EditVerb::CreateCamera;
        camera.node2 = 0;
        camera.afterText = "CameraCopy";
        camera.camLens.enabled = true;
        camera.camLens.focalLengthMm = 85.f;
        app->Do(camera);
        app->DuplicateSelection();
        require(app->m_selected == 4 && app->FindNodeCamera(4), "duplicate selected camera");
        require(app->SaveTourTo(path.string()) && !app->TourDirty(), "save clears dirty state");
        const auto original = bytes(path);
        require(!original.empty(), "wrote original file");
        tour::Doc parsed;
        std::string error;
        require(tour::LoadTour(path.string(), parsed, error), "load saved commands");
        auto cooked = std::make_unique<tour::WorldPage>(nullptr);
        cooked->SetOfflineMode(true);
        populate(cooked->m_hierarchy);
        const bool cookedOk = tour::ApplyTourToCluster(*cooked, parsed, nullptr, &error);
        require(cookedOk, "strict cook replay " + error);
        require(tour::getNodeName(cooked->m_hierarchy, 1) == "Renamed" &&
                    cooked->m_hierarchy.hierarchy[1].parent == 2,
                "cooked name and parent");
        auto restored = open(path);
        require(restored->LoadTour(), "editor reload succeeds");
        const auto& live = restored->m_world->m_hierarchy;
        require(tour::getNodeName(live, 1) == "Renamed" && live.hierarchy[1].parent == 2,
                "editor name and parent");
        const auto* copy = restored->FindNodeCamera(4);
        require(copy && copy->lens.enabled && copy->lens.focalLengthMm == 85.f,
                "duplicate lens survives reload");
        const auto recovery = app->AutosavePath();
        const auto recoverable = bytes(recovery);
        require(!recoverable.empty(), "autosave exists");
        // A live edit can lose its source mapping. It is not a deleted creation.
        app->m_sourceSlots[1] = UINT32_MAX;
        require(!app->AutosaveTour() && bytes(recovery) == recoverable,
                "failed conversion keeps recovery file");
        require(!app->SaveTour() && app->TourDirty() && bytes(path) == original,
                "failed conversion keeps original and unsaved state");
        app->m_sourceSlots[1] = 1;
        require(app->SaveTour() && !app->TourDirty() && !fs::exists(recovery),
                "repair and retry save");
    }
};
} // namespace editor

int main() {
    namespace fs = std::filesystem;
    const auto root =
        fs::temp_directory_path() / ("tourmaline-persistence-" + tour::GenerateUuid());
    if (!fs::create_directory(root))
        return 1;
#ifdef _WIN32
    const int result = _putenv_s("TOURMALINE_EDITOR_PREFS_DIR", root.string().c_str());
#else
    const int result = setenv("TOURMALINE_EDITOR_PREFS_DIR", root.string().c_str(), 1);
#endif
    try {
        if (result != 0)
            throw std::runtime_error("could not isolate recovery slot");
        editor::CommandPersistenceFixture::thumbnails(root / "Rock.material");
        editor::CommandPersistenceFixture::play(root / "Play.tour");
        editor::CommandPersistenceFixture::run(root / "RoundTrip.tour");
        editor::CommandPersistenceFixture::importReference(root / "Imported.tour");
        editor::CommandPersistenceFixture::orphan(root / "Orphan.tour");
        editor::CommandPersistenceFixture::structural(root / "Structural.tour");
        editor::CommandPersistenceFixture::terrainPivot(root / "TerrainPivot.tour");
        editor::CommandPersistenceFixture::terrain(root / "Terrain.tour");
        editor::CommandPersistenceFixture::gesture(root / "Gesture.tour");
        editor::CommandPersistenceFixture::savePoint(root / "SavePoint.tour");
        fs::remove_all(root);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << " in " << root << "\n";
        return 1;
    }
}

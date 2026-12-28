// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Exercise the real editor history, file writer and loader without a window or GPU.
#include "editor_app.h"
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
        require(app->SaveTourTo(path.string()) && !app->m_tourDirty, "save clears dirty state");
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
        require(!app->SaveTour() && app->m_tourDirty && bytes(path) == original,
                "failed conversion keeps original and unsaved state");
        app->m_sourceSlots[1] = 1;
        require(app->SaveTour() && !app->m_tourDirty && !fs::exists(recovery),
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
        editor::CommandPersistenceFixture::run(root / "RoundTrip.tour");
        editor::CommandPersistenceFixture::orphan(root / "Orphan.tour");
        editor::CommandPersistenceFixture::structural(root / "Structural.tour");
        editor::CommandPersistenceFixture::terrain(root / "Terrain.tour");
        editor::CommandPersistenceFixture::gesture(root / "Gesture.tour");
        fs::remove_all(root);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << " in " << root << "\n";
        return 1;
    }
}

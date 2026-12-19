// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_procedural_graph.h"
#include "editor_project_sources.h"
#include <Engine/Graph/procedural_frame.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <imgui.h>
#include <imgui_internal.h>

bool TestGraphCanvas(const editor::ProjectSources& sources);

int main() {
    namespace fs = std::filesystem;
    const auto source = fs::path(__FILE__).parent_path().parent_path() /
                        "tools/procedurals/rolling_wake.procedural";
    const auto root = fs::temp_directory_path() /
                      ("graph-test-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "artifacts");
    smvk::cache::AssetDatabase db;
    std::string err;
    if (!db.Open((root / "artifacts").generic_string(), root.generic_string(), err))
        return 1;
    editor::ProjectSources sources{db, root};
    const auto registerGraph = [&](const char* name) {
        fs::copy_file(source.parent_path() / name, root / name);
        return sources.Register(root / name, "procedural");
    };
    const auto guid = registerGraph("rolling_wake.procedural");
    const auto temp = root / "moved.procedural";
    const auto recipe = root / "release.tourrecipe";
    std::ofstream(recipe) << "recipe 1\n";
    const auto profile = sources.Register(recipe, "tourrecipe");
    std::ofstream(root / "test.tourrecipe") << "recipe 1\n";
    const auto other = sources.Register(root / "test.tourrecipe", "tourrecipe");
    if (profile == other)
        return 1;
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1280, 800};
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    editor::ProceduralGraphEditor editor;
    editor.BindProject(sources);
    if (editor.Open(source.string()) || editor.Open(profile) || editor.Open(std::string(32, '0')) ||
        !editor.Open(guid))
        return 1;
    // The graph is still open while its source and sidecar move.
    fs::rename(root / source.filename(), temp);
    fs::rename(root / (source.filename().string() + ".meta"), temp.string() + ".meta");
    smvk::cache::RescanStats stats;
    if (editor.Save() || !db.RescanProject(stats, err) || !editor.Save() ||
        fs::exists(root / source.filename()) || !editor.Open(guid))
        return 1;
    auto frame = [&](float x, float y, bool down) {
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        editor.Draw();
        ImGui::Render();
    };
    // Drag the first parameter node by 30 pixels at the initial 75% zoom.
    frame(0, 0, false);
    ImVec2 title{};
    for (auto* window : ImGui::GetCurrentContext()->Windows)
        if (std::strstr(window->Name, "##procedural") && window->Active)
            title = {window->DC.CursorStartPos.x + 78, window->DC.CursorStartPos.y + 42};
    frame(title.x, title.y, false);
    frame(title.x, title.y, true);
    frame(title.x + 30, title.y + 15, true);
    frame(title.x + 30, title.y + 15, false);
    const bool moved = editor.Dirty();
    const bool saved = editor.Save() && !editor.Dirty();
    const auto g = tour::ProceduralGraph::Load(temp);
    const auto result = tour::ProceduralProgram::Compile(g).Evaluate({});
    const bool preserved = g.attrs.at(1).x == 40 && g.attrs.at(1).y == 20 &&
                           result.outputs[0].field.trailSeconds == .34f;
    const auto preview = [&](size_t cap) {
        return editor.BuildPreview({0, 1, 2}, {0, 0, -1}, {1, 0, 0}, cap, glm::vec2{8, 5});
    };
    auto* wake = preview(1);
    const bool tracer =
        wake && wake->wind.Count() == 1 && wake->spriteCount == 1 && wake->sprites[0].tail.x > 0;
    // Drag the selected Parameter's value in the inspector. The live
    // motion trail should change before either saving or reopening.
    const auto trail = wake ? wake->wind.layers[0].rows[0].tailInvLengthSq.x : 0;
    frame(0, 0, false); // layout the save confirmation before picking the inspector
    ImVec2 value{};
    for (auto* window : ImGui::GetCurrentContext()->Windows) {
        if (!std::strstr(window->Name, "##inspector"))
            continue;
        value = window->DC.CursorStartPos;

        // One label, one button, one text field, then the scalar control.
        value.x += 40;
        value.y += ImGui::GetTextLineHeightWithSpacing() + 2 * ImGui::GetFrameHeightWithSpacing() +
                   ImGui::GetFrameHeight() * .5f;
    }
    frame(value.x, value.y, false);
    frame(value.x, value.y, true);
    frame(value.x + 40, value.y, true);
    frame(value.x + 40, value.y, false);
    wake = preview(1);
    const bool hot = editor.Dirty() && wake &&
                     wake->wind.layers[0].rows[0].tailInvLengthSq.x != trail &&
                     tour::ProceduralGraph::Load(temp).attrs.at(1).values.at("value") == .34f;
    if (!hot)
        std::fprintf(stderr,
                     "unsaved preview at %.2f %.2f: dirty %d, trail %.2f, now %.2f\n",
                     value.x,
                     value.y,
                     editor.Dirty(),
                     trail,
                     wake ? wake->wind.layers[0].rows[0].tailInvLengthSq.x : 0);
    if (editor.Dirty())
        editor.Save();
    editor.Open(registerGraph("alpine.procedural"));
    const bool capped = !preview(1);
    auto* scene = preview(2);
    const bool live = scene && scene->spriteCount == 2 && scene->wind.Empty() &&
                      scene->sprites[0].direction.x == 8 && scene->sprites[1].direction.z == 5 &&
                      scene->sprites[1].position.z == -8;
    editor.Open(registerGraph("island_surface.procedural"));
    auto* surface = preview(0);
    const bool terrain = surface && surface->surfaces.meshCount == 1 &&
                         surface->surfaces.foamCount == 1 &&
                         surface->surfaces.foam[0].shape.x == 18 && surface->spriteCount == 0;
    editor.Open(registerGraph("beach_stones.procedural"));
    auto* stones = preview(0);
    const bool custom = stones && stones->surfaces.meshCount == 1 &&
                        stones->surfaces.foamCount == 0 && stones->surfaces.meshes[0].geometry &&
                        stones->surfaces.meshes[0].layer.tint.w == 24;
    if (!terrain || !custom)
        return 1;
    // Add > Field appends a producer/renderer pair to the open mesh
    // asset. Both routes must survive a save and reload by GUID.
    frame(0, 0, false);
    const auto origin = ImGui::FindWindowByName("Procedural graph")->DC.CursorStartPos;
    const auto click = [&](ImVec2 start) {
        const float x = start.x + 20, y = start.y + ImGui::GetTextLineHeight() / 2;
        frame(x, y, false);
        frame(x, y, true);
        frame(x, y, false);
    };
    click(origin);
    frame(0, 0, false);
    auto* popup = ImGui::FindWindowByName("##Combo_00");
    if (!popup || !popup->Active) {
        std::fprintf(stderr, "Add menu failed to open\n");
        return 1;
    }
    click(popup->DC.CursorStartPos);
    std::string meshGuid;
    if (!editor.Dirty() || !editor.Save() ||
        !db.GuidForPath((root / "beach_stones.procedural").generic_string(), meshGuid) ||
        !editor.Open(meshGuid))
        return 1;
    auto* combined = preview(1);
    if (!combined || combined->surfaces.meshCount != 1 || combined->wind.Empty()) {
        std::fprintf(stderr, "Add > Field did not preserve the mesh graph\n");
        return 1;
    }
    editor.show = false;
    const bool parked = !preview(2);
    // Disconnect the renderer on disk. A bad asset can be opened for
    // repair but saving it over the source must fail without truncation.
    auto bad = g.Write();
    bad["links"] = nlohmann::json::array();
    const auto bytes = bad.dump();
    std::ofstream(temp, std::ios::binary) << bytes;
    editor.Open(guid);
    const bool protectedFile = !editor.Save() && fs::file_size(temp) == bytes.size() && !preview(8);
    if (!TestGraphCanvas(sources))
        return 1;
    ImGui::DestroyContext();
    db.Close();
    const auto relocated = fs::path(root.string() + "-relocated");
    fs::rename(root, relocated);
    if (!db.OpenTransient(relocated.generic_string(), err) || !db.RescanProject(stats, err))
        return 1;
    editor::ProjectSources reopened{db, relocated};
    editor.BindProject(reopened);
    if (!editor.Open(guid) ||
        reopened.Resolve(profile, ".tourrecipe").filename() != recipe.filename() ||
        reopened.Resolve(other, ".tourrecipe").filename() != "test.tourrecipe")
        return 1;
    db.Close();
    fs::remove_all(relocated);
    if (!hot || !tracer || !live || !capped || !parked) {
        std::fprintf(stderr, "tracer %d live %d cap %d park %d\n", tracer, live, capped, parked);
        return 1;
    }
    if (!(moved && saved && preserved && protectedFile)) {
        std::fprintf(stderr,
                     "moved %d saved %d position %.1f %.1f preserved %d protected %d\n",
                     moved,
                     saved,
                     g.attrs.at(1).x,
                     g.attrs.at(1).y,
                     preserved,
                     protectedFile);
        return 1;
    }
    return 0;
}

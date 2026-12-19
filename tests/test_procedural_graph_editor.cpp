// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_procedural_graph.h"
#include <Engine/Graph/procedural_frame.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <imgui.h>
#include <imgui_internal.h>

namespace editor {
// Native dialogs aren't involved when opening an asset from the browser.
bool NativeOpenFile(std::string&, bool, bool) {
    return false;
}
} // namespace editor

int main() {
    namespace fs = std::filesystem;
    const auto source = fs::path(__FILE__).parent_path().parent_path() /
                        "tools/procedurals/rolling_wake.procedural";
    const auto temp = fs::temp_directory_path() /
                      ("graph-test-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                       ".procedural");
    fs::copy_file(source, temp);
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1280, 800};
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    editor::ProceduralGraphEditor editor;
    editor.Open(temp.string());
    auto frame = [&](float x, float y, bool down) {
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        editor.Draw();
        ImGui::Render();
    };
    // Drag the first parameter node by 30 pixels at the initial 75% zoom.
    frame(90, 132, false);
    frame(90, 132, true);
    frame(120, 147, true);
    frame(120, 147, false);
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
    editor.Open((source.parent_path() / "alpine.procedural").string());
    const bool capped = !preview(1);
    auto* scene = preview(2);
    const bool live = scene && scene->spriteCount == 2 && scene->wind.Empty() &&
                      scene->sprites[0].direction.x == 8 && scene->sprites[1].direction.z == 5 &&
                      scene->sprites[1].position.z == -8;
    editor.Open((source.parent_path() / "island_surface.procedural").string());
    auto* surface = preview(0);
    const bool terrain = surface && surface->surfaces.meshCount == 1 &&
                         surface->surfaces.foamCount == 1 &&
                         surface->surfaces.foam[0].shape.x == 18 && surface->spriteCount == 0;
    editor.Open((source.parent_path() / "beach_stones.procedural").string());
    auto* stones = preview(0);
    const bool custom = stones && stones->surfaces.meshCount == 1 &&
                        stones->surfaces.foamCount == 0 && stones->surfaces.meshes[0].geometry &&
                        stones->surfaces.meshes[0].layer.tint.w == 24;
    if (!terrain || !custom)
        return 1;
    editor.show = false;
    const bool parked = !preview(2);
    // Disconnect the renderer on disk. A bad asset can be opened for
    // repair but saving it over the source must fail without truncation.
    auto bad = g.Write();
    bad["links"] = nlohmann::json::array();
    const auto bytes = bad.dump();
    std::ofstream(temp, std::ios::binary) << bytes;
    editor.Open(temp.string());
    const bool protectedFile = !editor.Save() && fs::file_size(temp) == bytes.size() && !preview(8);
    ImGui::DestroyContext();
    fs::remove(temp);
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

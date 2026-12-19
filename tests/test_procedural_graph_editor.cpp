// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_procedural_graph.h"
#include <Engine/Graph/procedural_program.h>
#include <chrono>
#include <cstdio>
#include <imgui.h>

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
    const bool preserved =
        g.attrs.at(1).x == 40 && g.attrs.at(1).y == 20 && result.field.trailSeconds == .34f;
    // Disconnect the renderer on disk. A bad asset can be opened for
    // repair but saving it over the source must fail without truncation.
    auto bad = g.Write();
    bad["links"] = nlohmann::json::array();
    const auto bytes = bad.dump();
    std::ofstream(temp, std::ios::binary) << bytes;
    editor.Open(temp.string());
    const bool protectedFile = !editor.Save() && fs::file_size(temp) == bytes.size();
    ImGui::DestroyContext();
    fs::remove(temp);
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

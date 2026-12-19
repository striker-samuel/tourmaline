// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_audio_graph.h"
#include "editor_scene_graph_layout.h"
#include "editor_state_machine.h"
#include <Engine/Graph/procedural.h>
#include <fstream>
#include <imgui_internal.h>

namespace {
std::string Contents(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), {});
}
} // namespace

bool TestGraphCanvas(const editor::ProjectSources& project) {
    using namespace editor::graphui;
    bool ok = true;
    auto check = [&](bool result, const char* name) {
        if (!result)
            std::fprintf(stderr, "Graph canvas failed: %s\n", name);
        ok &= result;
    };
    tour::StateMachineAsset machine;
    std::string error;
    const auto path = project.root / "flight.statemachine";
    const std::string source =
        "statemachine 1\nentry fly\nstate fly\nstate cut\nstate follow\nstate rest\nparam speed "
        "float 0\ntransition fly cut speed > 1\ntransition cut fly speed < 1\ntransition cut "
        "follow speed > 2\ntransition rest follow speed > 3\ntransition * fly speed > 5\n";
    check(tour::ParseStateMachineText(source, machine, error), "state source");
    const auto doc = tour::StateMachineTopology(machine);
    CanvasState s;
    s.Select(1);
    s.Filter(doc, View::Both);
    check(s.hidden == std::set<uint32_t>{4}, "both through cycle excludes co-parent");
    s.Filter(doc, View::Inputs);
    check(s.hidden == std::set<uint32_t>{3, 4}, "upstream includes wildcard");
    s.Filter(doc, View::Outputs);
    check(s.hidden == std::set<uint32_t>{4, 5}, "downstream");
    s.extra.insert(2);
    s.Filter(doc, View::Isolate);
    check(s.hidden == std::set<uint32_t>{3, 4, 5}, "isolate selection");
    s.SetPlugs(Plugs::Connected);
    check(s.Mode(2) == Plugs::Connected && s.Mode(4) == Plugs::All, "plugs only on selected nodes");
    s.Filter(doc, View::Hide);
    check(s.hidden.size() == 5 && s.selectedNode == -1, "hide selection");
    s.Filter(doc, View::All);
    s.SetPlugs(Plugs::Simple);
    check(s.hidden.empty() && s.Mode(2) == Plugs::Simple, "show all and simplify");
    check(PlugColor("particles") != PlugColor("float") &&
              PlugColor("roots") != PlugColor("contours"),
          "typed plugs");

    // Exercise actual ImGui mouse routing at half zoom. Move the box across
    // a third node without collecting it, then wire two ports by dragging.
    s = {};
    s.zoom = .5f;
    s.positions = {
        {1, {100, 100}}, {2, {380, 100}}, {3, {700, 100}}, {4, {100, 300}}, {5, {380, 300}}};
    s.annotations.push_back({60, 50, 550, 150, "Camera"});
    s.annotations.push_back({75, 95, 120, 70, "one\ntwo", true, 1});
    int undo = 0;
    auto frame = [&](ImVec2 mouse, bool down) {
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(mouse.x, mouse.y);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({1100, 650});
        ImGui::Begin("Canvas fixture");
        auto event = DrawCanvas(doc, s, "##test-canvas", {-1, -1}, [&] { ++undo; });
        ImGui::End();
        ImGui::Render();
        return event;
    };
    frame({0, 0}, false);
    ImVec2 origin{};
    for (auto* w : ImGui::GetCurrentContext()->Windows)
        if (w->Active && std::strstr(w->Name, "##test-canvas"))
            origin = w->DC.CursorStartPos;
    auto at = [&](float x, float y) {
        return ImVec2{origin.x + s.panX + x * s.zoom, origin.y + s.panY + y * s.zoom};
    };
    frame(at(85, 62), false);
    frame(at(85, 62), true);
    frame(at(405, 62), true);
    frame(at(465, 62), true);
    frame(at(465, 62), false);
    check(undo == 1 && s.positions.at(1).x == 480 && s.positions.at(2).x == 760 &&
              s.positions.at(3).x == 700 && s.annotations[1].x == 455,
          "frozen box membership, one undo step");
    frame(at(558, 345), false);
    frame(at(558, 345), true);
    frame(at(333, 300), true);
    auto link = frame(at(100, 345), false);
    check(link.connect && link.from == 5 && link.to == 4 && link.output == "out" &&
              link.input == "in",
          "wildcard drag to state");
    frame(at(278, 345), false);
    frame(at(278, 345), true);
    frame(at(278, 345), false);
    auto self = frame(at(100, 345), true);
    check(self.connect && self.from == 4 && self.to == 4, "click to connect self transition");
    frame(at(100, 345), false);
    frame(at(60, 260), true);
    frame(at(610, 420), true);
    frame(at(610, 420), false);
    check(s.Selected(4) && s.Selected(5) && !s.Selected(3), "marquee");
    const auto bar = ImGui::FindWindowByName("Canvas fixture")->DC.CursorStartPos;
    ImVec2 add{bar.x + ImGui::CalcTextSize("Fit").x + ImGui::GetStyle().FramePadding.x * 2 +
                   ImGui::GetStyle().ItemSpacing.x + 12,
               bar.y + 7};
    frame(add, false);
    frame(add, true);
    frame(add, false);
    check(s.annotations.size() == 3 && undo == 2, "box toolbar action");
    tour::Doc scene;
    SaveLayout(scene, "fixture", s);
    CanvasState loaded;
    LoadLayout(scene, "fixture", loaded);
    check(loaded.annotations.size() == s.annotations.size() &&
              loaded.annotations.at(1).text == "one\ntwo" && loaded.positions.at(2).x == 760,
          "scene metadata");
    tour::ProceduralGraph g;
    g.annotations = s.annotations;
    auto json = g.Write();
    check(tour::ProceduralGraph::Read(json).annotations.at(1).note, "procedural metadata");
    json["annotations"][0]["rect"][2] = -1;
    bool rejected = false;
    try {
        (void)tour::ProceduralGraph::Read(json);
    } catch (const std::exception&) {
        rejected = true;
    }
    check(rejected, "invalid rectangle rejected");
    std::ofstream(path) << source << "# editor-boxes " << nlohmann::json(s.annotations).dump()
                        << "\n";
    editor::StateMachineGraphEditor editor;
    check(editor.Open(path.string()), "open annotated state machine");
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({1100, 680});
    editor.Draw();
    ImGui::Render();
    check(editor.Save() && editor.Open(path.string()) &&
              Contents(path).find("one\\ntwo") != std::string::npos,
          "state machine editor round trip");
    check(tour::ParseStateMachineText(Contents(path), machine, error) &&
              machine.transitions.size() == 5,
          "annotated state machine runtime");
    // Drive the real state and audio adapters. Three standard nodes at fit zoom
    // are centered with 255-unit spacing. The third is the wildcard or output.
    auto wire = [&](auto draw, const char* child, int from, int to) {
        auto tick = [&](ImVec2 p, bool down) {
            auto& io = ImGui::GetIO();
            io.AddMousePosEvent(p.x, p.y);
            io.AddMouseButtonEvent(0, down);
            ImGui::NewFrame();
            ImGui::SetNextWindowPos({0, 0});
            ImGui::SetNextWindowSize({1240, 722});
            draw();
            ImGui::Render();
        };
        tick({0, 0}, false);
        ImVec2 center{};
        float z = 1;
        for (auto* w : ImGui::GetCurrentContext()->Windows)
            if (w->Active && std::strstr(w->Name, child)) {
                center = w->WorkRect.GetCenter();
                z = std::min(1.f, (w->WorkRect.GetWidth() - 32) / 688);
            }
        ImVec2 out{center.x + (-344 + 255 * from + 178) * z, center.y + 13 * z};
        ImVec2 in{center.x + (-344 + 255 * to) * z, center.y + 13 * z};
        tick(out, false);
        tick(out, true);
        tick(in, true);
        tick(in, false);
    };
    std::ofstream(path) << "statemachine 1\nentry a\nstate a\nstate b\nparam speed float 0\n";
    check(editor.Open(path.string()), "open state fixture");
    wire([&] { editor.Draw(); }, "##state_canvas", 2, 1);
    check(editor.Dirty() && editor.Save() &&
              tour::ParseStateMachineText(Contents(path), machine, error) &&
              machine.transitions.size() == 1 && machine.transitions.front().from == UINT32_MAX &&
              machine.transitions.front().to == 1,
          "author wildcard transition via state canvas");
    const auto audio = project.root / "fixture.audiograph";
    std::ofstream(audio)
        << "version 1\nnode -name \"water\" -type source -sound \"water.wav\"\nnode -name \"bus\" "
           "-type gain -gain 0.8\nconnect -from \"water\" -to \"bus\"\nconnect -from \"bus\" -to "
           "\"output\"\ncue -name \"start\"\nstart -node \"water\" -t 0\n";
    editor::AudioGraphEditor player;
    check(player.Open(project, audio), "open audio");
    wire([&] { player.Draw(project); }, "##audio-canvas", 0, 2);
    check(player.Dirty(), "author audio output route via canvas");
    tour::AudioGraphDoc mix;
    check(player.Save(project) && tour::ParseAudioGraphText(Contents(audio), mix, error) &&
              mix.cues.size() == 1 && mix.edges.size() == 3 && mix.cues[0].events.size() == 1,
          "preserve audio cues");
    check(player.Open(project, audio), "reload annotated audio graph");
    std::ofstream(audio) << "external edit";
    check(!player.Save(project) && Contents(audio) == "external edit",
          "protect externally changed audio");
    return ok;
}

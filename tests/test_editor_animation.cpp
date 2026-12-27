// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_animation.h"
#include "editor_state_machine.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

// Click the pin centers where the node body overlaps the input hit box.
void graphCanvas() {
    namespace ui = editor::graphui;
    tour::StateMachineAsset doc;
    doc.states = {"idle", "run"};
    auto topology = tour::StateMachineTopology(doc);
    ui::CanvasState canvas;
    const auto frame = [&](float x, float y, bool down) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("graph", nullptr, ImGuiWindowFlags_NoDecoration);
        auto event = ui::DrawCanvas(topology, canvas, "test", {0, 0});
        ImGui::End();
        ImGui::Render();
        return event;
    };
    ImGui::GetStyle().WindowPadding = {0, 0};
    ImGui::GetStyle().WindowBorderSize = 0;
    ImGui::GetStyle().ChildBorderSize = 0;
    for (int i = 0; i < 3; i++)
        frame(0, 0, false);
    const auto click = [&](float x) {
        const float y = canvas.panY + 43;
        frame(x, y, false);
        const auto result = frame(x, y, true);
        frame(x, y, false);
        return result;
    };
    click(canvas.panX + 178);
    require(canvas.pendingFrom == 1, "arm output");
    auto wire = click(canvas.panX + 255);
    require(wire.connect && wire.from == 1 && wire.to == 2 && canvas.pendingFrom == -1,
            "connect pins");
    frame(70, 50, false);
    frame(70, 50, true);
    auto start = frame(90, 60, true);
    auto drag = frame(110, 70, true);
    require(start.beginMove && start.moveNode == 1 && drag.moveNode == 1 && !drag.beginMove,
            "one drag");
    frame(110, 70, false);
}

void cueTrack() {
    tour::Clip clip;
    clip.duration = 2.01;
    clip.fps = 30;
    clip.cues = {{0., tour::CueKind::Sound, "start"},
                 {.501, tour::CueKind::Sound, "left"},
                 {.501, tour::CueKind::Sound, "right"},
                 {.501, tour::CueKind::Effect, "dust"},
                 {clip.duration, tour::CueKind::Effect, "end"}};
    editor::ClipTimeline clock;
    clock.play(clip);
    int selected = -1;
    ImVec2 origin;
    float lane = 0, span = 0;
    const auto frame = [&](float x, float y, bool down) {
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("timeline", nullptr, ImGuiWindowFlags_NoDecoration);
        const auto input = clock.cueTrack(clip, selected);
        origin = ImGui::GetItemRectMin();
        lane = ImGui::GetItemRectSize().y / 2;
        origin.x += lane * .4f;
        span = ImGui::GetItemRectSize().x - .8f * lane;
        if (input.pickedCue >= 0)
            selected = input.pickedCue;
        ImGui::End();
        ImGui::Render();
        return input;
    };
    for (int i = 0; i < 3; ++i)
        frame(0, 0, false);
    const auto xAt = [&](double t) { return origin.x + span * float(t / clip.duration); };
    const float top = origin.y + .5f * lane, bottom = top + lane;
    const auto click = [&](double time, float y) {
        frame(xAt(time), y, false);
        const auto input = frame(xAt(time), y, true);
        frame(xAt(time), y, false);
        return input.changed && !clock.playing && clock.time == time;
    };
    require(click(0, top) && selected == 0, "first marker");
    require(click(.501, top) && selected == 1, "preserve subframe timing on click");
    require(click(.501, top) && selected == 2, "cycle tied sounds");
    require(click(.501, bottom) && selected == 3, "independent effect lane");
    require(click(clip.duration, bottom) && selected == 4, "last marker");
    frame(xAt(.501), top, false);
    frame(xAt(.501), top, true);
    frame(xAt(.505), bottom, true);
    frame(xAt(.535), bottom, true);
    require(selected == 1 && clock.time == 16. / 30., "scrub without switching lanes");
    // ImGui processes modifier changes before subsequent pointer movement.
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
    frame(xAt(.535), bottom, true);
    frame(xAt(.581), top, true);
    require(std::abs(clock.time - .581) < .003, "free scrub");
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
    frame(xAt(.581), top, true);
    frame(xAt(3), top, true);
    require(clock.time == clip.duration, "reach fractional end");
    frame(-50, top, true);
    frame(-50, top, false);
    require(clock.time == 0 && clip.cues[1].time == .501, "scrub only changes the draft");
}

void previewReload() {
    tour::AnimDoc source;
    source.clips.resize(2);
    source.clips[0].name = "Stand";
    source.clips[1].name = "Walk";
    auto next = source;
    std::swap(next.clips[0], next.clips[1]);
    require(editor::MatchPreviewTake(source, 1, next) == 0, "follow a reordered take");
    require(editor::MatchPreviewTake(source, -1, next) < 0, "no original selection");
    next.clips[0].name = "Jog";
    require(editor::MatchPreviewTake(source, 1, next) < 0, "old take removed");
    next.clips[0].name = "Stand";
    require(editor::MatchPreviewTake(source, 0, next) < 0 &&
                editor::MatchPreviewTake(next, 0, source) < 0,
            "duplicate take names");
    source.clips[1].name.clear();
    require(editor::MatchPreviewTake(source, 1, source) < 0, "no stable take name");
}

void namedTakes() {
    namespace fs = std::filesystem;
    const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = fs::temp_directory_path() / ("tourmaline_takes_" + std::to_string(id));
    require(fs::create_directory(root), "private animation test project");
    const auto file = root / "content" / "hero.anim";
    fs::create_directory(file.parent_path());
    const std::string guid(32, 'a');
    const std::string stand = "clip -name \"Stand\" -duration 1 -fps 24;\n";
    const std::string run =
        "clip -name \"Run fast\" -duration 2 -fps 30;\ncue 0.5 sound \"step\";\n";
    std::ofstream(file) << stand << run;
    std::string error;
    smvk::cache::AssetDatabase registry;
    const auto db = root / "registry";
    fs::create_directory(db);
    require(registry.Open(db.generic_string(), root.generic_string(), error) &&
                registry.AdoptFile(file.generic_string(), guid, "anim", error),
            "register animation");
    editor::StateMachineGraphEditor graph;
    graph.New();
    std::vector<editor::StateMachineGraphEditor::Take> takes;
    require(graph.ReadTakes(registry, guid, takes, error) && takes.size() == 2 &&
                takes[1].name == "Run fast" && takes[1].cues == 1 && takes[1].fps == 30,
            "list registered takes");
    tour::StateMotion motion{guid, 1, false, 1.25};
    std::ofstream(file) << run << stand;
    require(!graph.BindMotion(registry, "idle", &motion, &takes[1]) &&
                !graph.Document().Motion("idle"),
            "reject stale picker after DCC export");
    require(graph.ReadTakes(registry, guid, takes, error) && takes[0].name == "Run fast",
            "reopen take picker");
    motion.clip = 0;
    require(graph.BindMotion(registry, "idle", &motion, &takes[0]) &&
                graph.Preview(registry, true, false) && graph.PreviewClip() &&
                graph.PreviewClip()->name == "Run fast" && graph.Timeline().speed == 1.25 &&
                !graph.Timeline().loop,
            "preview selected take and playback settings");
    graph.Undo();
    require(!graph.Document().Motion("idle") && !graph.Player(), "undo take binding");
    graph.Redo();
    require(graph.Document().Motion("idle") && *graph.Document().Motion("idle") == motion,
            "redo take binding");
    registry.Close();
    fs::remove_all(root);
}

void graphDocument() {
    editor::StateMachineGraphEditor graph;
    graph.New();
    require(graph.HasDocument() && graph.Dirty(), "new graph");
    require(graph.AddState("run") && !graph.AddState("run"), "unique states");
    require(graph.AddParameter("speed", "float") && graph.AddParameter("halt", "trigger"),
            "add parameters");
    require(!graph.Connect("idle", "missing", "speed") &&
                !graph.Connect("*", "idle", "halt", "==", 1),
            "invalid conditions");
    require(graph.Connect("idle", "run", "speed", ">", .1) && graph.Connect("*", "idle", "halt"),
            "add transitions");
    require(graph.Move("run", {20, 40}) && graph.Move("run", {30, 50}, false), "move");
    graph.Undo();
    require(graph.Document().transitions.size() == 2, "drag undo must keep wires");
    graph.Undo();
    require(graph.Document().transitions.size() == 1, "undo wire");
    graph.Redo();
    smvk::cache::AssetDatabase registry;
    require(graph.Preview(registry, true, false), "preview without clip, world or registry");
    const auto tick = [&](const char* param, double value, const char* state) {
        return graph.SetInput(param, value) && graph.Preview(registry, false, true) &&
               graph.Player() && graph.Player()->CurrentName() == state;
    };
    require(tick("speed", .1, "idle") && tick("speed", .11, "run"), "threshold");
    require(tick("halt", 1, "idle") && tick("speed", .5, "run"), "trigger consumed once");
    graph.Undo();
    require(!graph.Player(), "undo stops preview");
}
} // namespace

int main() {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {900, 600};
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    try {
        previewReload();
        graphCanvas();
        cueTrack();
        namedTakes();
        graphDocument();
    } catch (const std::exception& e) {
        ImGui::DestroyContext();
        std::cerr << "Animation graph test failed: " << e.what() << '\n';
        return 1;
    }
    ImGui::DestroyContext();
    return 0;
}

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_procedural_graph.h"
#include "editor_graph_canvas.h"
#include <Engine/Graph/procedural_program.h>
#include <chrono>
#include <cstdio>
#include <optional>

namespace editor {
bool NativeOpenFile(std::string& path, bool images, bool allFiles);

struct ProceduralGraphEditor::State {
    using Graph = tour::ProceduralGraph;
    using Program = tour::ProceduralProgram;
    Graph graph;
    graphui::CanvasState canvas;
    std::optional<Program> program;
    Program::Inputs sample{0, 1, {5, -2}, 20, 2200};
    std::string status, diagnostic, opened;
    char path[1024]{};
    bool dirty = false, focus = false, animate = true;

    void Compile() {
        try {
            program = Program::Compile(graph);
            diagnostic.clear();
        } catch (const std::exception& e) {
            program.reset();
            diagnostic = e.what();
        }
    }
    void Change() {
        dirty = true;
        status.clear();
        Compile();
    }
    void Reset(Graph g, const std::string& filename) {
        graph = std::move(g);
        canvas = {};
        canvas.zoom = .75f;
        for (const auto& [id, a] : graph.attrs)
            canvas.positions[id] = {a.x, a.y};
        opened = filename;
        std::snprintf(path, sizeof(path), "%s", filename.c_str());
        dirty = filename.empty();
        status.clear();
        Compile();
    }
    void New(bool field) {
        Graph g;
        g.Add(1, field ? "BodyMotion" : "CameraBox");
        g.Add(2, field ? "LocalWind" : "GpuSprites");
        g.attrs.at(2).x = 285;
        g.topology.links.emplace(1, tour::Link{1, 1, 2, "out", "source"});
        Reset(std::move(g), "");
    }
    template <class Map> static uint32_t NextId(const Map& rows) {
        for (uint32_t id = 1; id <= Graph::MaxId; ++id)
            if (!rows.contains(id))
                return id;
        throw std::runtime_error("graph ID budget exceeded");
    }
    void Connect(const graphui::CanvasEvent& event) {
        auto& doc = graph.topology;
        auto old = doc.links;
        std::erase_if(doc.links, [&](const auto& pair) {
            const auto& l = pair.second;
            return l.to == event.to && l.input == event.input;
        });
        auto id = NextId(doc.links);
        doc.links.emplace(id, tour::Link{id, event.from, event.to, event.output, event.input});
        if (auto check = tour::Validate(doc); !check.ok) {
            doc.links = std::move(old);
            status = check.error;
            return;
        }
        canvas.selectedLink = -1;
        Change();
    }
    void Selection() {
        auto& doc = graph.topology;
        uint32_t id = uint32_t(canvas.selectedNode);
        if (doc.links.contains(uint32_t(canvas.selectedLink))) {
            if (ImGui::Button("Disconnect")) {
                doc.links.erase(uint32_t(canvas.selectedLink));
                canvas.selectedLink = -1;
                Change();
            }
        } else if (doc.nodes.contains(id)) {
            const auto& spec = Graph::Lookup(doc.nodes.at(id).type);
            ImGui::Text("%s  #%u", spec.type, id);
            if (ImGui::Button("Remove node")) {
                std::erase_if(doc.links, [&](const auto& pair) {
                    return pair.second.from == id || pair.second.to == id;
                });
                doc.nodes.erase(id);
                graph.attrs.erase(id);
                canvas.positions.erase(id);
                canvas.selectedNode = canvas.pendingFrom = -1;
                Change();
                return;
            }
            auto& attr = graph.attrs.at(id);
            ImGui::PushID(int(id));
            if (spec.op == Graph::Op::Parameter) {
                char name[64]{};
                std::snprintf(name, sizeof(name), "%s", attr.name.c_str());
                if (ImGui::InputText("Name", name, sizeof(name))) {
                    attr.name = name;
                    Change();
                }
            }
            for (const auto& p : spec.inputs) {
                const auto link =
                    std::find_if(doc.links.begin(), doc.links.end(), [&](const auto& pair) {
                        return pair.second.to == id && pair.second.input == p.name;
                    });
                if (link != doc.links.end()) {
                    ImGui::Text("%s  <-  #%u", p.name, link->second.from);
                    ImGui::SameLine();
                    ImGui::PushID(p.name);
                    if (ImGui::SmallButton("Unlink")) {
                        doc.links.erase(link);
                        Change();
                    }
                    ImGui::PopID();
                    continue;
                }
                float& v = attr.values.at(p.name);
                if (ImGui::DragFloat(p.name,
                                     &v,
                                     std::max(.001f, std::abs(v) * .005f),
                                     p.low,
                                     p.high,
                                     "%.4g",
                                     ImGuiSliderFlags_AlwaysClamp))
                    Change();
            }
            ImGui::PopID();
        } else {
            ImGui::TextWrapped("Click an output then an input to connect. Select a node or wire to "
                               "edit it. Middle drag pans. Scroll to zoom.");
        }
    }
    void Preview() {
        ImGui::Separator();
        if (!program) {
            ImGui::TextWrapped("%s", diagnostic.c_str());
            return;
        }
        ImGui::Text("Compiled  %zu scalar instructions", program->InstructionCount());
        if (!ImGui::CollapsingHeader("Test inputs", ImGuiTreeNodeFlags_DefaultOpen))
            return;
        ImGui::Checkbox("Play", &animate);
        if (animate)
            sample.seconds += ImGui::GetIO().DeltaTime;
        ImGui::DragFloat("Seconds", &sample.seconds, .02f);
        ImGui::SliderFloat("Weight", &sample.weight, 0, 1);
        ImGui::DragFloat2("Wind XZ", &sample.wind.x, .05f, -32, 32);
        ImGui::DragFloat("Speed", &sample.speed, .1f, 0, 200);
        ImGui::DragFloat("Ground Y", &sample.height, 1);
        const auto out = program->Evaluate(sample);
        if (program->Producer() == Graph::Op::BodyMotion) {
            ImGui::Text("Trail %.2f m   Bend %.3f",
                        std::min(18.f, sample.speed * out.field.trailSeconds),
                        out.field.grassBend);
        } else {
            const auto v = out.box.velocity;
            ImGui::Text(
                "%.1f sprites/s   Aspect %.1f", out.box.rate * sample.weight, out.sprites.aspect);
            ImGui::Text("Velocity %.1f  %.1f  %.1f", v.x, v.y, v.z);
            ImGui::ColorButton("Tint",
                               {out.sprites.tint.r, out.sprites.tint.g, out.sprites.tint.b, 1});
        }
    }
};

bool ProceduralGraphEditor::Dirty() const {
    return state_ && state_->dirty;
}
bool ProceduralGraphEditor::Focused() const {
    return show && state_ && state_->focus;
}

void ProceduralGraphEditor::Open(const std::string& path) {
    show = true;
    if (!state_)
        state_ = std::make_shared<State>();
    auto& s = *state_;
    if (s.dirty) {
        s.status = "Save or discard this graph before opening another.";
        return;
    }
    try {
        if (path.size() >= sizeof(s.path))
            throw std::runtime_error("Asset path too long");
        s.Reset(tour::ProceduralGraph::Load(path), path);
    } catch (const std::exception& e) {
        s.status = e.what();
    }
}

bool ProceduralGraphEditor::Save() {
    if (!state_)
        return true;
    auto& s = *state_;
    namespace fs = std::filesystem;
    try {
        const fs::path file(s.path);
        if (file.extension() != ".procedural")
            throw std::runtime_error("Enter a .procedural filename.");
        if (file != fs::path(s.opened) && fs::exists(file))
            throw std::runtime_error("Open this asset first or choose a new filename.");
        for (auto& [id, a] : s.graph.attrs) {
            const auto& pos = s.canvas.positions.at(id);
            a.x = pos.x;
            a.y = pos.y;
        }
        s.Compile();
        if (!s.program)
            throw std::runtime_error(s.diagnostic);
        const auto bytes = s.graph.Write().dump(2) + "\n";
        auto temp = file;
        temp +=
            ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        try {
            std::ofstream out(temp, std::ios::binary);
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out << bytes;
            out.close();
            fs::rename(temp, file);
        } catch (...) {
            std::error_code ec;
            fs::remove(temp, ec);
            throw;
        }
        s.opened = s.path;
        s.dirty = false;
        s.status = "Saved. Reload the map to apply the graph.";
        return true;
    } catch (const std::exception& e) {
        s.status = e.what();
        show = true;
        return false;
    }
}

void ProceduralGraphEditor::Draw() {
    if (!state_)
        state_ = std::make_shared<State>();
    auto& s = *state_;
    ImGui::SetNextWindowSize({1020, 680}, ImGuiCond_FirstUseEver);
    const bool visible =
        ImGui::Begin("Procedural graph", &show, s.dirty ? ImGuiWindowFlags_UnsavedDocument : 0);
    s.focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (!visible) {
        ImGui::End();
        return;
    }
    ImGui::BeginDisabled(s.dirty);
    if (ImGui::Button("New sprites"))
        s.New(false);
    ImGui::SameLine();
    if (ImGui::Button("New field"))
        s.New(true);
    ImGui::SameLine();
    if (ImGui::Button("Open...")) {
        std::string path;
        if (NativeOpenFile(path, false, true))
            Open(path);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Save"))
        Save();
    if (s.dirty) {
        ImGui::SameLine();
        if (ImGui::Button("Discard edits"))
            ImGui::OpenPopup("Discard graph edits?");
        if (ImGui::BeginPopupModal(
                "Discard graph edits?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (ImGui::Button("Discard")) {
                if (s.opened.empty())
                    s = State{};
                else {
                    const auto path = s.opened;
                    s.dirty = false;
                    Open(path);
                    if (!s.status.empty())
                        s.dirty = true;
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }
    ImGui::SameLine();
    if (ImGui::BeginCombo("##add", "Add node")) {
        for (const auto& schema : State::Graph::Schemas()) {
            if (ImGui::Selectable(schema.type)) {
                try {
                    const auto id = State::NextId(s.graph.topology.nodes);
                    s.graph.Add(id, schema.type);
                    s.canvas.positions[id] = {(80 - s.canvas.panX) / s.canvas.zoom,
                                              (90 - s.canvas.panY) / s.canvas.zoom};
                    s.canvas.selectedNode = int(id);
                    s.canvas.selectedLink = -1;
                    s.Change();
                } catch (const std::exception& e) {
                    s.status = e.what();
                }
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##path", "Path to a .procedural asset", s.path, sizeof(s.path));
    if (!s.status.empty())
        ImGui::TextWrapped("%s", s.status.c_str());
    const auto event =
        graphui::DrawCanvas(s.graph.topology, s.canvas, "##procedural", ImVec2(-305, -1));
    if (event.moved)
        s.dirty = true;
    if (event.connect)
        s.Connect(event);
    ImGui::SameLine();
    if (ImGui::BeginChild("##inspector", {0, 0}, true)) {
        s.Selection();
        s.Preview();
    }
    ImGui::EndChild();
    ImGui::End();
}
} // namespace editor

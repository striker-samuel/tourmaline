// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_procedural_graph.h"
#include "editor_graph_canvas.h"
#include <Engine/Graph/procedural_frame.h>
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

    bool live = true, useWorld = true, tracers = true;
    int previewSlot = 4;
    std::optional<Program::Inputs> liveInputs;
    float distance = 10.f, bodyRadius = 1.f;
    unsigned generation = 1;
    tour::ProceduralFrame frame;
    std::string feedback;
    void Restart() {
        generation = generation % 0xffffffu + 1;
    }
    void Compile() {
        canvas.captions.clear();
        for (const auto& [id, a] : graph.attrs)
            if (!a.name.empty())
                canvas.captions[id] = a.name;
        try {
            program = Program::Compile(graph);
            diagnostic.clear();
        } catch (const std::exception& e) {
            program.reset();
            diagnostic = e.what();
        }
    }
    void Change(bool structural = true) {
        if (structural)
            Restart();
        dirty = true;
        status.clear();
        Compile();
    }
    void Reset(Graph g, const std::string& filename) {
        Restart();
        graph = std::move(g);
        canvas = {};
        canvas.zoom = .75f;
        canvas.fit = graph.topology.nodes.size() > 3;
        for (const auto& [id, a] : graph.attrs)
            canvas.positions[id] = {a.x, a.y};
        opened = filename;
        std::snprintf(path, sizeof(path), "%s", filename.c_str());
        dirty = filename.empty();
        status.clear();
        Compile();
    }
    void New(const char* from, const char* to) {
        Graph g;
        g.Add(1, from);
        g.Add(2, to);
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
        const auto* pin = doc.FindPort(event.to, event.input, tour::PortDirection::Input);
        if (!pin)
            return;
        if (pin->multiple) {
            for (const auto& [id, l] : doc.links)
                if (l.from == event.from && l.to == event.to && l.input == event.input)
                    return;
        } else {
            std::erase_if(doc.links, [&](const auto& pair) {
                const auto& l = pair.second;
                return l.to == event.to && l.input == event.input;
            });
        }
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
            if (spec.inputType) {
                uint32_t removed = 0;
                for (const auto& [lid, l] : doc.links) {
                    if (l.to != id || l.input != "source")
                        continue;
                    ImGui::Text("Source #%u", l.from);
                    ImGui::SameLine();
                    ImGui::PushID(int(lid));
                    if (ImGui::SmallButton("Unlink"))
                        removed = lid;
                    ImGui::PopID();
                }
                if (removed) {
                    doc.links.erase(removed);
                    Change();
                }
            }
            auto& attr = graph.attrs.at(id);
            ImGui::PushID(int(id));
            if (spec.op == Graph::Op::GpuMeshInstances) {
                if (!attr.mesh) {
                    ImGui::TextUnformatted("Wind-responsive tuft");
                    if (ImGui::Button("Use detail mesh")) {
                        attr.mesh = Graph::MeshData{{{-.32f, -.04f, -.22f},
                                                     {.32f, -.04f, -.22f},
                                                     {0, -.04f, .36f},
                                                     {0, .28f, 0}},
                                                    {0, 1, 2, 0, 3, 1, 1, 3, 2, 2, 3, 0}};
                        Change();
                    }
                } else if (ImGui::Button("Use grass tuft")) {
                    attr.mesh.reset();
                    Change();
                } else if (ImGui::TreeNode("Mesh vertices")) {
                    int j = 0;
                    for (auto& xyz : attr.mesh->positions) {
                        ImGui::PushID(j++);
                        ImGui::SetNextItemWidth(-1);
                        if (ImGui::DragFloat3("##vertex",
                                              xyz.data(),
                                              .002f,
                                              -1,
                                              1,
                                              "%.3f",
                                              ImGuiSliderFlags_AlwaysClamp))
                            Change(false);
                        ImGui::PopID();
                    }
                    ImGui::TreePop();
                }
            }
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
                    Change(false);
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
        ImGui::TextWrapped("%zu instructions, %zu emitters, %zu fields",
                           program->InstructionCount(),
                           program->SpriteCount(),
                           program->FieldCount());
        if (program->HasSurfaces())
            ImGui::Text(
                "%zu mesh streams, %zu foam streams", program->MeshCount(), program->FoamCount());
        if (ImGui::Checkbox("Live GPU preview", &live))
            Restart();
        if (live) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Restart"))
                Restart();
            ImGui::TextWrapped("%s",
                               feedback.empty() ? "Open a perspective Lit viewport to preview."
                                                : feedback.c_str());
            ImGui::Checkbox("Use world wind and height", &useWorld);
            if (program->HasSurfaces())
                ImGui::Combo(
                    "Binding", &previewSlot, "Meadow\0Heath\0Wetland\0Alpine\0Whole map\0");
            if (program->FieldCount() && !program->SpriteCount() &&
                ImGui::Checkbox("Show tracer sprites", &tracers))
                Restart();
            if (program->FieldCount() || program->SpriteCount()) {
                ImGui::DragFloat(
                    "Distance", &distance, .1f, 1.f, 100.f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
                ImGui::DragFloat("Body radius",
                                 &bodyRadius,
                                 .05f,
                                 .1f,
                                 20.f,
                                 "%.1f m",
                                 ImGuiSliderFlags_AlwaysClamp);
            }
        }
        if (!ImGui::CollapsingHeader("Test inputs", ImGuiTreeNodeFlags_DefaultOpen))
            return;
        if (ImGui::TreeNodeEx("Shared parameters", ImGuiTreeNodeFlags_DefaultOpen)) {
            for (auto& [id, a] : graph.attrs) {
                if (a.name.empty())
                    continue;
                ImGui::PushID(int(id));
                auto& v = a.values.at("value");
                const float room = ImGui::GetContentRegionAvail().x -
                                   ImGui::CalcTextSize(a.name.c_str()).x -
                                   ImGui::GetStyle().ItemInnerSpacing.x;
                const bool stack = room < 6.f * ImGui::GetFontSize();
                if (stack)
                    ImGui::TextWrapped("%s", a.name.c_str());
                ImGui::SetNextItemWidth(stack ? -1.f : std::min(room, ImGui::CalcItemWidth()));
                if (ImGui::DragFloat(stack ? "##value" : a.name.c_str(),
                                     &v,
                                     std::max(.001f, std::abs(v) * .005f),
                                     -1e6f,
                                     1e6f,
                                     "%.4g",
                                     ImGuiSliderFlags_AlwaysClamp)) {
                    program->SetParameter(a.name, v);
                    dirty = true;
                    status.clear();
                }
                ImGui::PopID();
            }
            ImGui::TreePop();
        }
        ImGui::Checkbox("Animate time", &animate);
        ImGui::DragFloat("Seconds", &sample.seconds, .02f);
        ImGui::SliderFloat("Weight", &sample.weight, 0, 1);
        ImGui::DragFloat2("Wind XZ", &sample.wind.x, .05f, -32, 32);
        ImGui::DragFloat("Speed", &sample.speed, .1f, 0, 200);
        ImGui::DragFloat("Ground Y", &sample.height, 1);
        // Keep the diagnostics in sync with what was submitted to the viewport.
        auto inputs = live && liveInputs ? *liveInputs : sample;
        const auto out = program->Evaluate(inputs);
        size_t i = 0;
        for (const auto& route : program->Routes()) {
            const auto& result = out.outputs[i++];
            ImGui::Separator();
            ImGui::Text("Producer #%u to #%u", route.producerId, route.rendererId);
            if (route.Surface()) {
                ImGui::TextWrapped("%s, %.2f %s",
                                   route.producer == Graph::Op::Shoreline ? "Foam ribbon"
                                   : route.mesh                           ? "Detail mesh"
                                                                          : "Grass tuft",
                                   result.surface.shape.x,
                                   route.producer == Graph::Op::Shoreline ? "m wide" : "scale");
            } else if (route.producer == Graph::Op::BodyMotion) {
                ImGui::Text("Trail %.2f m   Bend %.3f",
                            std::min(18.f, sample.speed * result.field.trailSeconds),
                            result.field.grassBend);
            } else {
                const auto v = result.box.velocity;
                ImGui::Text("%.1f sprites/s   Aspect %.1f",
                            result.box.rate * sample.weight,
                            result.sprites.aspect);
                ImGui::Text("Velocity %.1f  %.1f  %.1f", v.x, v.y, v.z);
                ImGui::PushID(int(i));
                ImGui::ColorButton(
                    "Tint",
                    {result.sprites.tint.r, result.sprites.tint.g, result.sprites.tint.b, 1});
                ImGui::PopID();
            }
        }
    }
};

void ProceduralGraphEditor::ParkPreview() {
    if (state_) {
        state_->feedback.clear();
        state_->liveInputs.reset();
    }
}

const tour::ProceduralFrame* ProceduralGraphEditor::BuildPreview(glm::vec3 eye,
                                                                 glm::vec3 forward,
                                                                 glm::vec3 right,
                                                                 size_t available,
                                                                 std::optional<glm::vec2> worldWind,
                                                                 std::optional<float> ground) {
    if (!show || !state_ || !state_->live || !state_->program)
        return nullptr;
    auto& s = *state_;
    auto& frame = s.frame;
    frame.Clear();
    const auto& program = *s.program;
    const bool trace = program.FieldCount() && !program.SpriteCount() && s.tracers;
    if (program.SpriteCount() + size_t(trace) > available) {
        s.feedback = "Too few free sprite slots. Reduce the brush or graph emitters.";
        return nullptr;
    }
    auto inputs = s.sample;
    if (s.useWorld) {
        if (worldWind)
            inputs.wind = *worldWind;
        if (ground)
            inputs.height = *ground;
    }
    s.liveInputs = inputs;
    const auto center = eye + forward * s.distance;
    const tour::ProceduralFrame::Body body{center, right * inputs.speed, s.bodyRadius};
    if (!frame.Append(
            program, {eye, inputs}, {center, inputs}, {&body, 1}, unsigned(s.previewSlot)))
        return nullptr;
    if (trace) {
        // A field alone is invisible without a receiver. Seed a small
        // preview-only cloud around the test body, never part of the asset.
        auto& row = frame.sprites[frame.spriteCount++];
        row = {};
        row.position = {center, s.bodyRadius * 1.6f};
        row.color = {.72f, .87f, 1.f, 5500.f};
        row.velocity = {.15f, .4f, .1f, 0.f};
        row.life = {.5f, 1.3f, 500.f, float(smvk::kParticleShape_Box)};
        row.size = {.04f, .012f, 0, 9811};
        row.tail = {0, 0, 1, 1};
    }
    for (size_t i = 0; i < frame.spriteCount; ++i)
        frame.sprites[i].tail.x = float(s.generation);
    s.feedback = s.useWorld && worldWind ? "Lit viewport using world wind."
                                         : "Lit viewport using test wind.";
    if (program.HasSurfaces())
        s.feedback = ground ? "Terrain preview uses painted ecotopes."
                            : "Open terrain with --terrain-preview to view surface streams.";
    return &frame;
}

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
        s.status = "Saved.";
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
    const auto* screen = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(
        {std::min(1080.f, screen->WorkSize.x), std::min(740.f, screen->WorkSize.y)},
        ImGuiCond_FirstUseEver);
    if (screen->WorkSize.x >= 1450)
        ImGui::SetNextWindowPos(
            {screen->WorkPos.x + screen->WorkSize.x - 16, screen->WorkPos.y + 70},
            ImGuiCond_FirstUseEver,
            {1, 0});
    const bool visible =
        ImGui::Begin("Procedural graph", &show, s.dirty ? ImGuiWindowFlags_UnsavedDocument : 0);
    s.focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (!visible) {
        ImGui::End();
        return;
    }
    if (s.animate)
        s.sample.seconds += ImGui::GetIO().DeltaTime;
    ImGui::BeginDisabled(s.dirty);
    if (ImGui::Button("New sprites"))
        s.New("CameraBox", "GpuSprites");
    ImGui::SameLine();
    if (ImGui::Button("New field"))
        s.New("BodyMotion", "LocalWind");
    ImGui::SameLine();
    if (ImGui::Button("New mesh"))
        s.New("TerrainScatter", "GpuMeshInstances");
    ImGui::SameLine();
    if (ImGui::Button("New foam"))
        s.New("Shoreline", "FoamRibbon");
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
    if (ImGui::Button("Fit"))
        s.canvas.fit = true;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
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
        ImGui::PushItemWidth(125.f);
        s.Selection();
        s.Preview();
        ImGui::PopItemWidth();
    }
    ImGui::EndChild();
    ImGui::End();
}
} // namespace editor

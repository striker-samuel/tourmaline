// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_procedural_graph.h"
#include "editor_controls.h"
#include "editor_graph_canvas.h"
#include "editor_project_sources.h"
#include <Engine/Graph/procedural_frame.h>
#include <chrono>
#include <cstdio>
#include <optional>

namespace editor {

struct ProceduralGraphEditor::State {
    using Graph = tour::ProceduralGraph;
    using Program = tour::ProceduralProgram;
    Graph graph;
    graphui::CanvasState canvas;
    std::optional<Program> program;
    Program::Inputs sample{0, 1, {5, -2}, 20, 2200};
    std::string status, diagnostic, opened;
    std::string label;
    char assetName[128]{};
    std::vector<smvk::cache::AssetRecord> choices;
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
        canvas.roles.clear();
        for (const auto& [id, n] : graph.topology.nodes) {
            const auto& spec = Graph::Lookup(n.type);
            if (spec.outputType && std::string_view(spec.outputType) != "float")
                canvas.roles[id] = graphui::Role::Producer;
        }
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
    void Reset(Graph g, const std::string& guid, std::string name = {}) {
        Restart();
        graph = std::move(g);
        canvas = {};
        canvas.annotations = graph.annotations;
        canvas.zoom = .75f;
        canvas.fit = graph.topology.nodes.size() > 3 || !canvas.annotations.empty();
        for (const auto& [id, a] : graph.attrs)
            canvas.positions[id] = {a.x, a.y};
        opened = guid;
        label = std::move(name);
        assetName[0] = 0;
        dirty = guid.empty();
        status.clear();
        Compile();
    }
    void AddPair(const char* producer, const char* renderer) {
        try {
            // Assemble off to the side. Exhausting either budget must leave
            // the existing graph, selection and live program untouched.
            Graph next = graph;
            const auto from = NextId(next.topology.nodes);
            next.Add(from, producer);
            const auto to = NextId(next.topology.nodes);
            next.Add(to, renderer);
            const auto link = NextId(next.topology.links);
            next.topology.links.emplace(link, tour::Link{link, from, to, "out", "source"});
            if (program)
                (void)Program::Compile(next);
            float y = 0.f;
            for (const auto& [id, node] : graph.topology.nodes)
                y = std::max(y, canvas.positions.at(id).y + 90.f + 20.f * node.ports.size());
            graph = std::move(next);
            canvas.positions[from] = {0, y};
            canvas.positions[to] = {285, y};
            canvas.Select(int(from));
            canvas.fit = true;
            Change();
        } catch (const std::exception& e) {
            status = e.what();
        }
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
            if (controls::Button("Disconnect")) {
                doc.links.erase(uint32_t(canvas.selectedLink));
                canvas.selectedLink = -1;
                Change();
            }
        } else if (doc.nodes.contains(id)) {
            const auto& spec = Graph::Lookup(doc.nodes.at(id).type);
            controls::Note("%s  #%u", spec.type, id);
            if (controls::Button("Remove node")) {
                std::erase_if(doc.links, [&](const auto& pair) {
                    return pair.second.from == id || pair.second.to == id;
                });
                doc.nodes.erase(id);
                graph.attrs.erase(id);
                canvas.positions.erase(id);
                canvas.Select();
                Change();
                return;
            }
            if (spec.inputType) {
                uint32_t removed = 0;
                for (const auto& [lid, l] : doc.links) {
                    if (l.to != id || l.input != "source")
                        continue;
                    controls::Note("Source #%u", l.from);
#ifndef EDITOR_NATIVE_TOOLS
                    ImGui::SameLine();
#endif
                    controls::Push(int(lid));
                    if (controls::Button("Unlink"))
                        removed = lid;
                    controls::Pop();
                }
                if (removed) {
                    doc.links.erase(removed);
                    Change();
                }
            }
            auto& attr = graph.attrs.at(id);
            controls::Push(int(id));
            if (spec.op == Graph::Op::GpuMeshInstances) {
                if (!attr.mesh) {
                    controls::Note("%s", "Wind-responsive tuft");
                    if (controls::Button("Use detail mesh")) {
                        attr.mesh = Graph::MeshData{{{-.32f, -.04f, -.22f},
                                                     {.32f, -.04f, -.22f},
                                                     {0, -.04f, .36f},
                                                     {0, .28f, 0}},
                                                    {0, 1, 2, 0, 3, 1, 1, 3, 2, 2, 3, 0}};
                        Change();
                    }
                } else if (controls::Button("Use grass tuft")) {
                    attr.mesh.reset();
                    Change();
                } else if (controls::Fold("Mesh vertices")) {
                    int j = 0;
                    for (auto& xyz : attr.mesh->positions) {
                        controls::Push(j++);
#ifndef EDITOR_NATIVE_TOOLS
                        ImGui::SetNextItemWidth(-1);
#endif
                        if (controls::Vector("##vertex", xyz.data(), 3, .002f, -1, 1))
                            Change(false);
                        controls::Pop();
                    }
                }
            }
            if (spec.op == Graph::Op::Parameter) {
                char name[64]{};
                std::snprintf(name, sizeof(name), "%s", attr.name.c_str());
                if (controls::Edit("Name", name, sizeof(name))) {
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
                    controls::Note("%s  <-  #%u", p.name, link->second.from);
#ifndef EDITOR_NATIVE_TOOLS
                    ImGui::SameLine();
#endif
                    controls::Push(p.name);
                    if (controls::Button("Unlink")) {
                        doc.links.erase(link);
                        Change();
                    }
                    controls::Pop();
                    continue;
                }
                float& v = attr.values.at(p.name);
                if (controls::Float(
                        p.name, &v, std::max(.001f, std::abs(v) * .005f), p.low, p.high))
                    Change(false);
            }
            controls::Pop();
        } else {
            controls::Note("Click an output then an input to connect. Select a node or wire to "
                           "edit it. Middle drag pans. Scroll to zoom.");
        }
    }
    void Preview() {
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        if (!program) {
            controls::Note("%s", diagnostic.c_str());
            return;
        }
        controls::Note("Instructions %zu    Emitters %zu    Fields %zu",
                       program->InstructionCount(),
                       program->SpriteCount(),
                       program->FieldCount());
        if (program->HasSurfaces())
            controls::Note(
                "%zu mesh streams, %zu foam streams", program->MeshCount(), program->FoamCount());
        if (controls::Check("Live GPU preview", &live))
            Restart();
        if (live) {
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::SameLine();
#endif
            if (controls::Button("Restart"))
                Restart();
            controls::Note("%s",
                           feedback.empty() ? "Open a perspective Lit viewport to preview."
                                            : feedback.c_str());
            controls::Check("Use world wind and height", &useWorld);
            if (program->HasSurfaces())
                controls::Choice(
                    "Binding", &previewSlot, "Meadow\0Heath\0Wetland\0Alpine\0Whole map\0");
            if (program->FieldCount() && !program->SpriteCount() &&
                controls::Check("Show tracer sprites", &tracers))
                Restart();
            if (program->FieldCount() || program->SpriteCount()) {
                controls::Float("Distance", &distance, .1f, 1.f, 100.f);
                controls::Float("Body radius", &bodyRadius, .05f, .1f, 20.f);
            }
        }
        if (!controls::Fold("Test inputs", true))
            return;
        if (controls::Fold("Shared parameters", true)) {
            for (auto& [id, a] : graph.attrs) {
                if (a.name.empty())
                    continue;
                controls::Push(int(id));
                auto& v = a.values.at("value");
#ifdef EDITOR_NATIVE_TOOLS
                const bool stack = false;
#else
                const float room = ImGui::GetContentRegionAvail().x -
                                   ImGui::CalcTextSize(a.name.c_str()).x -
                                   ImGui::GetStyle().ItemInnerSpacing.x;
                const bool stack = room < 6.f * ImGui::GetFontSize();
                if (stack)
                    controls::Note("%s", a.name.c_str());
#ifndef EDITOR_NATIVE_TOOLS
                ImGui::SetNextItemWidth(stack ? -1.f : std::min(room, ImGui::CalcItemWidth()));
#endif
#endif
                if (controls::Float(stack ? "##value" : a.name.c_str(),
                                    &v,
                                    std::max(.001f, std::abs(v) * .005f),
                                    -1e6f,
                                    1e6f)) {
                    program->SetParameter(a.name, v);
                    dirty = true;
                    status.clear();
                }
                controls::Pop();
            }
        }
        controls::Check("Animate time", &animate);
        controls::Float("Seconds", &sample.seconds, .02f);
        controls::Float("Weight", &sample.weight, .01f, 0, 1);
        controls::Float("Wind X", &sample.wind.x, .05f, -32, 32);
        controls::Float("Wind Z", &sample.wind.y, .05f, -32, 32);
        controls::Float("Speed", &sample.speed, .1f, 0, 200);
        controls::Float("Ground Y", &sample.height, 1);
        // Keep the diagnostics in sync with what was submitted to the viewport.
        auto inputs = live && liveInputs ? *liveInputs : sample;
        const auto out = program->Evaluate(inputs);
        size_t i = 0;
        for (const auto& route : program->Routes()) {
            const auto& result = out.outputs[i++];
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::Separator();
#endif
            controls::Note("Producer #%u to #%u", route.producerId, route.rendererId);
            if (route.Surface()) {
                controls::Note("%s, %.2f %s",
                               route.producer == Graph::Op::Shoreline ? "Foam ribbon"
                               : route.mesh                           ? "Detail mesh"
                                                                      : "Grass tuft",
                               result.surface.shape.x,
                               route.producer == Graph::Op::Shoreline ? "m wide" : "scale");
            } else if (route.producer == Graph::Op::BodyMotion) {
                controls::Note("Trail %.2f m   Bend %.3f",
                               std::min(18.f, sample.speed * result.field.trailSeconds),
                               result.field.grassBend);
            } else {
                const auto v = result.box.velocity;
                controls::Note("%.1f sprites/s   Aspect %.1f",
                               result.box.rate * sample.weight,
                               result.sprites.aspect);
                controls::Note("Velocity %.1f  %.1f  %.1f", v.x, v.y, v.z);
                controls::Push(int(i));
#ifdef EDITOR_NATIVE_TOOLS
                controls::Note("Tint    %.2f   %.2f   %.2f",
                               result.sprites.tint.r,
                               result.sprites.tint.g,
                               result.sprites.tint.b);
#else
                ImGui::ColorButton(
                    "Tint",
                    {result.sprites.tint.r, result.sprites.tint.g, result.sprites.tint.b, 1});
#endif
                controls::Pop();
            }
        }
    }
};

void ProceduralGraphEditor::Advance(float dt) {
    if (state_ && state_->animate && (show || previewInLab))
        state_->sample.seconds += dt;
}
void ProceduralGraphEditor::Restart() {
    if (state_) {
        state_->sample.seconds = 0;
        state_->Restart();
    }
}
float ProceduralGraphEditor::PreviewDistance() const {
    return state_ ? state_->distance : 10.f;
}
const tour::ProceduralFrame* ProceduralGraphEditor::LiveFrame() const {
    return state_ && state_->liveInputs && state_->program && state_->live ? &state_->frame
                                                                           : nullptr;
}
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
    if ((!show && !previewInLab) || !state_ || !state_->live || !state_->program)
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
    s.liveInputs = inputs;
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

void ProceduralGraphEditor::BindProject(ProjectSources sources) {
    project_ = std::make_shared<ProjectSources>(std::move(sources));
    state_.reset();
}

void ProceduralGraphEditor::OpenSource(const std::string& file) {
    if (!project_ || std::filesystem::path(file).extension() != ".procedural")
        return;
    try {
        Open(project_->Register(file, "procedural"));
    } catch (const std::exception& e) {
        show = true;
        if (!state_)
            state_ = std::make_shared<State>();
        state_->status = e.what();
    }
}

bool ProceduralGraphEditor::Open(const std::string& guid) {
    show = true;
    if (!state_)
        state_ = std::make_shared<State>();
    auto& s = *state_;
    if (s.dirty) {
        s.status = "Save or discard this graph before opening another.";
        return false;
    }
    try {
        if (!project_ || !smvk::cache::IsValidAssetGuid(guid))
            throw std::runtime_error("Select a procedural asset from the project registry.");
        const auto file = project_->Resolve(guid, ".procedural");
        s.Reset(tour::ProceduralGraph::Load(file), guid, file.stem().string());
        return true;
    } catch (const std::exception& e) {
        s.status = e.what();
        return false;
    }
}

bool ProceduralGraphEditor::Save() {
    if (!state_)
        return true;
    auto& s = *state_;
    namespace fs = std::filesystem;
    try {
        if (!project_ || !project_->db.IsOpen())
            throw std::runtime_error("Open a project with an asset registry first.");
        fs::path file;
        if (s.opened.empty()) {
            const std::string name = s.assetName;
            if (name.empty() ||
                name.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
                    std::string::npos)
                throw std::runtime_error(
                    "Use an asset name with letters, digits, underscores or hyphens.");
            file = project_->root / "content" / "procedurals" / (name + ".procedural");
            if (!project_->Contains(file) || fs::exists(file) ||
                fs::exists(smvk::cache::MetaPathFor(file.generic_string())))
                throw std::runtime_error("Choose a new project asset name.");
            fs::create_directories(file.parent_path());
        } else {
            file = project_->Resolve(s.opened, ".procedural");
        }
        s.graph.annotations = s.canvas.annotations;
        for (auto& [id, a] : s.graph.attrs) {
            const auto& pos = s.canvas.positions.at(id);
            a.x = pos.x;
            a.y = pos.y;
        }
        s.Compile();
        if (!s.program)
            throw std::runtime_error(s.diagnostic);
        const auto bytes = s.graph.Write().dump(2) + "\n";
        if (bytes.size() > 1048576)
            throw std::runtime_error("Procedural graph including layout exceeds 1 MiB.");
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
        if (s.opened.empty())
            s.opened = project_->Register(file, "procedural");
        s.label = file.stem().string();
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
#ifdef EDITOR_NATIVE_TOOLS
    if (!controls::Start("Procedural graph", &show, 1250, 805, 356)) {
        s.focus = false;
        return;
    }
    s.focus = controls::Focused();
    if (s.dirty)
        controls::Note("Unsaved changes");
#else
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
    s.focus = controls::Focused();
    if (!visible) {
        controls::End();
        return;
    }
#endif
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SetNextItemWidth(110.f);
#endif
    if (controls::Menu("##add", "Add")) {
        if (controls::MenuItem("Field"))
            s.AddPair("BodyMotion", "LocalWind");
        if (controls::MenuItem("Sprites"))
            s.AddPair("CameraBox", "GpuSprites");
        if (controls::MenuItem("Mesh"))
            s.AddPair("TerrainScatter", "GpuMeshInstances");
        if (controls::MenuItem("Foam"))
            s.AddPair("Shoreline", "FoamRibbon");
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        if (controls::MenuCategory("Node")) {
            for (const auto& schema : State::Graph::Schemas()) {
                if (controls::MenuItem(schema.type)) {
                    try {
                        const auto id = State::NextId(s.graph.topology.nodes);
                        s.graph.Add(id, schema.type);
                        s.canvas.positions[id] = {(80 - s.canvas.panX) / s.canvas.zoom,
                                                  (90 - s.canvas.panY) / s.canvas.zoom};
                        s.canvas.Select(int(id));
                        s.Change();
                    } catch (const std::exception& e) {
                        s.status = e.what();
                    }
                }
            }
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::EndMenu();
#endif
        }
        controls::EndMenu();
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    controls::Disable(s.dirty);
    if (controls::Button("New graph")) {
        s.Reset({}, "");
        s.dirty = false;
        s.diagnostic.clear();
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Project assets...")) {
        s.choices.clear();
        if (project_ && project_->db.All(s.choices, s.status)) {
            std::erase_if(s.choices, [&](const auto& row) {
                return std::filesystem::path(row.path).extension() != ".procedural" ||
                       !project_->Contains(project_->db.ResolvePath(row.path));
            });
            controls::Context("Choose procedural");
        }
    }
    if (controls::OpenContext("Choose procedural")) {
        if (s.choices.empty())
            controls::Category("No registered graphs. Create one or open it in Assets.");
        for (const auto& row : s.choices) {
            controls::Push(row.guid.c_str());
            if (controls::MenuItem(row.path.c_str(), row.guid == s.opened))
                Open(row.guid);
            controls::Pop();
        }
        controls::CloseContext();
    }
    controls::Enable();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Save", 'S'))
        Save();
    if (s.dirty) {
#ifdef EDITOR_NATIVE_TOOLS
        if (controls::Button("Discard edits") && native::Confirm("Discard unsaved graph edits?")) {
            if (s.opened.empty())
                s = State{};
            else {
                const auto guid = s.opened;
                s.dirty = false;
                Open(guid);
                if (!s.status.empty())
                    s.dirty = true;
            }
        }
#else
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Discard edits"))
            ImGui::OpenPopup("Discard graph edits?");
        if (ImGui::BeginPopupModal(
                "Discard graph edits?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (controls::Button("Discard")) {
                if (s.opened.empty())
                    s = State{};
                else {
                    const auto guid = s.opened;
                    s.dirty = false;
                    Open(guid);
                    if (!s.status.empty())
                        s.dirty = true;
                }
                ImGui::CloseCurrentPopup();
            }
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::SameLine();
#endif
            if (controls::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
#endif
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SetNextItemWidth(-1);
#endif
#ifdef EDITOR_NATIVE_TOOLS
    if (s.opened.empty())
        controls::Edit("New asset name", s.assetName, sizeof s.assetName);
    else {
        controls::Note("%s", s.label.c_str());
        controls::Hint("Project GUID %s", s.opened.c_str());
        if (controls::Button("Copy GUID"))
            controls::Copy(s.opened.c_str());
    }
#else
    if (s.opened.empty())
        ImGui::InputTextWithHint(
            "##name", "New project asset name", s.assetName, sizeof(s.assetName));
    else {
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SetNextItemWidth(-110.f);
#endif
        ImGui::LabelText("##asset", "%s", s.label.c_str());
        controls::Hint("Project GUID %s", s.opened.c_str());
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Copy GUID"))
            controls::Copy(s.opened.c_str());
    }
#endif
    if (!s.status.empty())
        controls::Note("%s", s.status.c_str());
    const auto event = graphui::DrawCanvas(s.graph.topology, s.canvas, "##procedural", {-305, -1});
    if (event.moved)
        s.dirty = true;
    if (event.connect)
        s.Connect(event);
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
#ifndef EDITOR_NATIVE_TOOLS
    if (ImGui::BeginChild("##inspector", {0, 0}, true))
#endif
    {
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::PushItemWidth(125.f);
#endif
        s.Selection();
        s.Preview();
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::PopItemWidth();
#endif
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::EndChild();
#endif
    controls::End();
}
} // namespace editor

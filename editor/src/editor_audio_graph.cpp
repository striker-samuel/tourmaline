// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_audio_graph.h"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <sstream>

namespace editor {
namespace {
constexpr std::string_view layoutMarker = "# editor-audio-layout ";
std::string ReadAudioSource(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in || std::filesystem::file_size(path) > 4 * 1024 * 1024)
        throw std::runtime_error("Unreadable audio graph or source exceeds 4 MiB.");
    std::string bytes((std::istreambuf_iterator<char>(in)), {});
    if (in.bad() || bytes.find('\0') != std::string::npos)
        throw std::runtime_error("Invalid audio graph source.");
    return bytes;
}
tour::Document AudioTopology(const tour::AudioGraphDoc& graph) {
    tour::Document result;
    uint32_t id = 0;
    for (const auto& n : graph.nodes) {
        ++id;
        tour::Node node{id, n.name, {}};
        if (n.type != tour::AudioNodeType::Source)
            node.ports.push_back({"in", "audio", tour::PortDirection::Input, true});
        node.ports.push_back({"out", "audio", tour::PortDirection::Output});
        result.nodes[id] = std::move(node);
    }
    const auto output = id + 1;
    result.nodes[output] = {
        output, tour::kAudioGraphOutput, {{"in", "audio", tour::PortDirection::Input, true}}};
    id = 0;
    for (const auto& edge : graph.edges) {
        ++id;
        result.links[id] = {id,
                            uint32_t(tour::AudioGraphFindNode(graph, edge.from) + 1),
                            edge.to == tour::kAudioGraphOutput
                                ? output
                                : uint32_t(tour::AudioGraphFindNode(graph, edge.to) + 1),
                            "out",
                            "in"};
    }
    return result;
}
} // namespace

bool AudioGraphEditor::Parse(std::string text, bool loadLayout) {
    tour::AudioGraphDoc next;
    if (!tour::ParseAudioGraphText(text, next, error))
        return false;
    auto layout = loadLayout ? graphui::CanvasState{} : canvas;
    std::istringstream lines(text);
    std::string body, line;
    try {
        while (std::getline(lines, line)) {
            if (line.starts_with(layoutMarker)) {
                if (loadLayout) {
                    auto data = nlohmann::json::parse(line.substr(layoutMarker.size()));
                    layout.annotations = tour::ReadAnnotations(data.at("annotations"));
                    for (auto& [key, n] : AudioTopology(next).nodes) {
                        auto& positions = data.at("positions");
                        if (!positions.contains(n.type))
                            continue;
                        const auto& xy = positions.at(n.type);
                        auto x = xy.at(0).get<float>(), y = xy.at(1).get<float>();
                        if (std::abs(x) <= 1e6f && std::abs(y) <= 1e6f)
                            layout.positions[key] = {x, y};
                    }
                }
            } else
                body += line + "\n";
        }
    } catch (const std::exception&) {
        error = "Invalid audio graph layout.";
        return false;
    }
    if (!loadLayout) {
        // Source edits can reorder node declarations. Keep positions by name.
        std::map<std::string, graphui::CanvasPosition> named;
        for (auto& [id, n] : AudioTopology(graph).nodes)
            if (layout.positions.contains(id))
                named[n.type] = layout.positions.at(id);
        layout.positions.clear();
        for (auto& [id, n] : AudioTopology(next).nodes)
            if (named.contains(n.type))
                layout.positions[id] = named.at(n.type);
    }
    layout.ResetIds();
    layout.fit = true;
    canvas = std::move(layout);
    graph = std::move(next);
    source.assign(body.begin(), body.end());
    source.resize(source.size() + 8192, 0);
    dirty = !loadLayout;
    sourceEdited = false;
    error.clear();
    return true;
}

bool AudioGraphEditor::Open(const ProjectSources& project, const std::filesystem::path& path) {
    show = true;
    if (dirty) {
        error = "Save or discard this audio graph before opening another.";
        return false;
    }
    try {
        auto id = project.Register(path, "audiograph");
        auto text = ReadAudioSource(project.Resolve(id, ".audiograph"));
        if (!Parse(text, true))
            return false;
        original = std::move(text);
        guid = id;
        label = path.filename().string();
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
std::string AudioGraphEditor::Write() const {
    auto positions = nlohmann::json::object();
    for (const auto& [id, n] : AudioTopology(graph).nodes) {
        if (!canvas.positions.contains(id))
            continue;
        auto p = canvas.positions.at(id);
        positions[n.type] = {p.x, p.y};
    }
    return std::string(source.data()) + std::string(layoutMarker) +
           nlohmann::json{{"positions", positions}, {"annotations", canvas.annotations}}.dump() +
           "\n";
}
bool AudioGraphEditor::Save(const ProjectSources& project) {
    if (guid.empty() || (sourceEdited && !Parse(source.data(), false)))
        return false;
    try {
        const auto path = project.Resolve(guid, ".audiograph");
        if (ReadAudioSource(path) != original)
            throw std::runtime_error("Source changed on disk. Save refused.");
        auto bytes = Write();
        tour::AudioGraphDoc check;
        if (!tour::ParseAudioGraphText(bytes, check, error))
            return false;
        if (bytes.size() > 4 * 1024 * 1024)
            throw std::runtime_error("Audio graph exceeds 4 MiB.");
        auto tmp = path;
        tmp +=
            ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        try {
            std::ofstream out(tmp, std::ios::binary);
            out.write(bytes.data(), bytes.size());
            out.close();
            if (!out)
                throw std::runtime_error("Failed to write temporary audio graph.");
            std::filesystem::rename(tmp, path);
        } catch (...) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            throw;
        }
        original = std::move(bytes);
        dirty = false;
        error.clear();
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
bool AudioGraphEditor::Draw(const ProjectSources& project) {
    ImGui::SetNextWindowSize({1100, 700}, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Audio graph", &show)) {
        ImGui::End();
        return false;
    }
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (!error.empty())
        ImGui::TextWrapped("%s", error.c_str());
    if (guid.empty()) {
        ImGui::TextWrapped("Choose an .audiograph in Assets and click Edit audio graph.");
        ImGui::End();
        return focused;
    }
    if (ImGui::Button("Save"))
        Save(project);
    ImGui::SameLine();
    if (ImGui::Button("Discard & reload")) {
        try {
            auto text = ReadAudioSource(project.Resolve(guid, ".audiograph"));
            if (Parse(text, true))
                original = std::move(text);
        } catch (const std::exception& e) {
            error = e.what();
        }
    }
    ImGui::SameLine();
    ImGui::Text("%s%s", label.c_str(), dirty ? " *" : "");
    auto doc = AudioTopology(graph);
    ImGui::BeginDisabled(sourceEdited);
    const auto event = graphui::DrawCanvas(
        doc, canvas, "##audio-canvas", {-1, ImGui::GetContentRegionAvail().y * .53f});
    if (event.moved)
        dirty = true;
    const bool remove = canvas.selectedLink > 0 && ImGui::Button("Disconnect");
    if (event.connect || remove) {
        // Only rewrite the affected edge. Keep cues, automation and node fields as authored.
        auto next = doc;
        if (remove)
            next.links.erase(canvas.selectedLink);
        if (event.connect) {
            auto id = uint32_t(next.links.size() + 1);
            next.links[id] = {id, event.from, event.to, event.output, event.input};
        }
        const bool duplicate =
            event.connect && std::any_of(doc.links.begin(), doc.links.end(), [&](const auto& pair) {
                return pair.second.from == event.from && pair.second.to == event.to;
            });
        if (duplicate)
            error = "This route is already connected.";
        else if (auto check = tour::Validate(next); !check.ok)
            error = check.error;
        else {
            std::istringstream lines(source.data());
            std::string body, line;
            int edge = 0;
            while (std::getline(lines, line)) {
                std::istringstream row(line);
                std::string verb;
                row >> verb;
                if (verb == "connect" && ++edge == canvas.selectedLink && remove)
                    continue;
                body += line + "\n";
            }
            if (event.connect)
                body += "connect -from \"" + doc.nodes.at(event.from).type + "\" -to \"" +
                        doc.nodes.at(event.to).type + "\"\n";
            Parse(body, false);
        }
    }
    ImGui::EndDisabled();
    ImGui::SeparatorText("Nodes, routing, parameters and cues");
    if (ImGui::Button("Apply source"))
        Parse(source.data(), false);
    ImGui::SameLine();
    ImGui::TextDisabled("Apply valid source edits to resume wiring.");
    if (ImGui::InputTextMultiline(
            "##source", source.data(), source.size(), {-1, -1}, ImGuiInputTextFlags_AllowTabInput))
        dirty = sourceEdited = true;
    ImGui::End();
    return focused;
}
} // namespace editor

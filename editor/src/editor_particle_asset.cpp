// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_particle_asset.h"
#include <Engine/Utils/staged_output.h>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>

namespace editor::particles {
namespace {
namespace fs = std::filesystem;
bool readFile(const fs::path& file, std::string& bytes) {
    std::error_code ec;
    if (file.extension() != ".tourfx" || !fs::is_regular_file(fs::symlink_status(file, ec)))
        return false;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    auto n = in.tellg();
    if (n <= 0 || n > 1024 * 1024)
        return false;
    bytes.resize(size_t(n));
    return in.seekg(0).read(bytes.data(), n) && in.peek() == std::char_traits<char>::eof();
}

bool decode(std::string_view bytes, tour::Graph& graph, Lab::Positions& positions) {
    std::istringstream input{std::string(bytes)};
    std::string line, extra;
    if (!std::getline(input, line) || (line != "tourfx 1" && line != "tourfx 1\r"))
        return false;
    bool emitter = false;
    while (std::getline(input, line)) {
        if (line.empty() || line == "\r")
            continue;
        if (line.size() > 4096 || line.find('\0') != std::string::npos)
            return false;
        std::istringstream row(line);
        row.imbue(std::locale::classic());
        std::string op;
        int id = 0;
        if (!(row >> op >> id) || id < 1)
            return false;
        if (op == "node") {
            Lab::Position p;
            if (graph.attrs.contains(id) || graph.attrs.size() >= 128 || !(row >> p.x >> p.y) ||
                !(std::abs(p.x) <= 1e6f && std::abs(p.y) <= 1e6f))
                return false;
            std::string payload, type;
            tour::Attributes attr;
            if (!std::getline(row, payload) || !tour::ParseAttributes(payload, type, attr) ||
                kindOf(type) == Kind::Custom || !validAttributes(kindOf(type), attr))
                return false;
            graph.topology.nodes.emplace(id, tour::Graph::MakeNode(id, type));
            graph.attrs.emplace(id, attr);
            positions.emplace(id, p);
            emitter |= type == tour::kEmitter;
        } else if (op == "wire") {
            int from = 0, to = 0;
            tour::Link link{};
            if (graph.topology.links.contains(id) || graph.topology.links.size() >= 512 ||
                !(row >> from >> link.output >> to >> link.input) || from <= 0 || to <= 0 ||
                (row >> extra))
                return false;
            link.id = uint32_t(id);
            link.from = uint32_t(from);
            link.to = uint32_t(to);
            graph.topology.links.emplace(id, std::move(link));
        } else
            return false;
    }
    return emitter && tour::Validate(graph.topology).ok;
}
} // namespace

Effect::Effect() {
    blank();
}
void Effect::blank() {
    auto g = tour::Graph::Default();
    g.topology.nodes.at(1) = tour::Graph::MakeNode(1, anchor);
    lab.load(std::move(g));
    lab.select(2);
    path.clear();
    guid.clear();
    source.clear();
    saved = text();
    dirty = external = false;
    error.clear();
}

std::string Effect::text() const {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "tourfx 1\n" << std::setprecision(9);
    for (auto& [id, node] : lab.graph.topology.nodes) {
        const auto p = lab.canvas.positions.at(id);
        out << "node " << id << ' ' << p.x << ' ' << p.y << ' '
            << tour::SerializeAttributes(node.type, lab.graph.attrs.at(id)) << '\n';
    }
    for (auto& [id, link] : lab.graph.topology.links)
        out << "wire " << id << ' ' << link.from << ' ' << link.output << ' ' << link.to << ' '
            << link.input << '\n';
    return out.str();
}
void Effect::edited() {
    dirty = text() != saved;
}

bool Effect::open(const fs::path& file, bool discard) {
    if (dirty && !discard) {
        error = "Save your particle effect or discard the draft first.";
        return false;
    }
    std::string bytes;
    tour::Graph graph;
    Lab::Positions positions;
    if (!readFile(file, bytes) || !decode(bytes, graph, positions)) {
        error = "Cannot open the particle effect. Check the source version, nodes and wires.";
        return false;
    }
    lab.load(std::move(graph), std::move(positions));
    for (auto& [id, node] : lab.graph.topology.nodes)
        if (node.type == tour::kEmitter) {
            lab.select(id);
            break;
        }
    if (path != file)
        guid.clear();
    path = file;
    source = std::move(bytes);
    saved = text();
    dirty = external = false;
    error.clear();
    return true;
}

bool Effect::write(const fs::path& file, bool create) {
    if (file.empty() || file.extension() != ".tourfx" || (!create && file != path)) {
        error = "Choose a particle effect in the project.";
        return false;
    }
    auto bytes = text();
    tour::io::StagedOutput out(file);
    if (!out.Write(bytes.data(), bytes.size()) || !out.Close()) {
        error = "Could not stage the particle effect.";
        return false;
    }
    std::string previous;
    if (!create && (!readFile(file, previous) || previous != source)) {
        external = true;
        error = "The source changed on disk. Reload it or save your work as a copy.";
        return false;
    }
    if (!out.Publish(!create)) {
        error = "Could not publish the particle effect. Check permissions and filename.";
        return false;
    }
    if (create)
        guid.clear();
    path = file;
    saved = source = std::move(bytes);
    dirty = external = false;
    error.clear();
    return true;
}
} // namespace editor::particles

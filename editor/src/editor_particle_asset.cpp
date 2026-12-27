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
    tour::motion::EffectDocument doc;
    doc.graph = lab.graph;
    for (auto& [id, node] : doc.graph.topology.nodes) {
        const auto p = lab.canvas.positions.at(id);
        doc.layout[id] = {p.x, p.y};
    }
    return tour::motion::serialize(doc);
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
    tour::motion::EffectDocument doc;
    if (!readFile(file, bytes)) {
        error = "Cannot read the particle effect.";
        return false;
    }
    if (!tour::motion::parseEffect(file.filename().string(), bytes, doc, error))
        return false;
    Lab::Positions positions;
    for (auto& [id, p] : doc.layout)
        positions[id] = {p.x, p.y};
    lab.load(std::move(doc.graph), std::move(positions));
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

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Particles/effect_document.h>
#include <iomanip>
#include <locale>

namespace tour::motion {
namespace {
bool valid(const std::string& type, const Attributes& a) {
    if (type == kPainted || type == kHeightfield)
        return a.selector >= -1 && a.selector <= 16777215;
    if (type == kHeightFilter)
        return a.minY >= -1e6f && a.maxY <= 1e6f && a.minY <= a.maxY;
    if (type == origin || type == kPlacement)
        return true;
    return type == kEmitter && a.rate >= 0 && a.rate <= 500 && a.lifetime >= .1f &&
           a.lifetime <= 20 && a.speed >= 0 && a.speed <= 10 && a.radius >= 0 && a.radius <= 100 &&
           a.sizeStart >= .001f && a.sizeStart <= 5 && a.sizeEnd >= .001f && a.sizeEnd <= 8 &&
           glm::all(glm::greaterThanEqual(a.color, glm::vec3(0))) &&
           glm::all(glm::lessThanEqual(a.color, glm::vec3(1)));
}
bool wire(std::istringstream& row, Document& doc, uint32_t id) {
    int from = 0, to = 0;
    Link link{};
    if (doc.links.size() >= 512 || !(row >> from >> link.output >> to >> link.input) || from <= 0 ||
        to <= 0)
        return false;
    link.id = id;
    link.from = uint32_t(from);
    link.to = uint32_t(to);
    return doc.links.emplace(id, std::move(link)).second;
}
} // namespace
bool parseEffect(std::string_view key,
                 std::string_view bytes,
                 EffectDocument& output,
                 std::string& error) {
    EffectDocument next;
    size_t number = 1;
    auto bad = [&](std::string_view why) {
        error = std::string(key) + " line " + std::to_string(number) + " " + std::string(why);
        return false;
    };
    if (bytes.empty() || bytes.size() > 1024 * 1024 || bytes.find('\0') != bytes.npos)
        return bad("invalid effect data");
    std::istringstream input{std::string(bytes)};
    std::string line, extra;
    std::getline(input, line);
    if (line.ends_with('\r'))
        line.pop_back();
    if (line != "tourfx 2")
        return bad("unsupported effect version");
    bool emitter = false;
    while (std::getline(input, line)) {
        ++number;
        if (line.empty() || line == "\r")
            continue;
        if (line.size() > 4096)
            return bad("row exceeds 4096 bytes");
        std::istringstream row(line);
        row.imbue(std::locale::classic());
        std::string op;
        int id = 0;
        if (!(row >> op >> id) || id < 1)
            return bad("expected positive ID");
        if (op == "node") {
            glm::vec2 pos{};
            auto& g = next.graph;
            if (g.attrs.contains(id) || g.attrs.size() >= 128 || !(row >> pos.x >> pos.y) ||
                !(std::abs(pos.x) <= 1e6f && std::abs(pos.y) <= 1e6f))
                return bad("invalid node ID or position");
            std::string payload, type;
            Attributes attr;
            if (!std::getline(row, payload) || !ParseAttributes(payload, type, attr) ||
                !valid(type, attr))
                return bad("invalid source type or attributes");
            g.topology.nodes.emplace(id, Graph::MakeNode(id, type));
            g.attrs.emplace(id, attr);
            next.layout.emplace(id, pos);
            emitter |= type == kEmitter;
        } else if (op == "wire") {
            if (!wire(row, next.graph.topology, id))
                return bad("invalid source wire");
        } else if (op == "program") {
            Program p;
            if (next.graph.programs.size() >= 128 ||
                !(row >> p.schema >> p.count >> p.seed >> p.lifetime >> p.target >> p.prototype))
                return bad("invalid program header");
            if (p.prototype == "-")
                p.prototype.clear();
            if (!next.graph.programs.emplace(id, std::move(p)).second)
                return bad("duplicate program");
        } else if (op == "op" || op == "edge") {
            int local = 0;
            if (!next.graph.programs.contains(id) || !(row >> local) || local <= 0)
                return bad("missing sink or operator ID");
            auto& p = next.graph.programs.at(id);
            if (op == "op") {
                std::string type;
                float value;
                if (!(row >> type >> value) || !p.add(local, type, value))
                    return bad("sink " + std::to_string(id) + " node " + std::to_string(local) +
                               ".op invalid operator");
            } else if (!wire(row, p.graph, local))
                return bad("invalid operator edge");
        } else
            return bad("unknown effect row");
        if (row >> extra)
            return bad("trailing data");
    }
    auto topo = Validate(next.graph.topology);
    if (!emitter || !topo.ok)
        return bad(emitter ? topo.error : "missing emitter");
    for (auto& [sink, p] : next.graph.programs) {
        auto it = next.graph.topology.nodes.find(sink);
        if (it == next.graph.topology.nodes.end() || it->second.type != kEmitter)
            return bad("program needs an emitter");
        auto plan = compile(key, sink, p);
        if (!plan) {
            error = plan.error;
            return false;
        }
    }
    output = std::move(next);
    error.clear();
    return true;
}
std::string serialize(const EffectDocument& source) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "tourfx 2\n" << std::setprecision(9);
    for (auto& [id, node] : source.graph.topology.nodes) {
        auto pos = source.layout.at(id);
        out << "node " << id << ' ' << pos.x << ' ' << pos.y << ' '
            << SerializeAttributes(node.type, source.graph.attrs.at(id)) << '\n';
    }
    auto wires = [&](const std::string& label, const Document& graph) {
        for (auto& [id, link] : graph.links)
            out << label << ' ' << id << ' ' << link.from << ' ' << link.output << ' ' << link.to
                << ' ' << link.input << '\n';
    };
    wires("wire", source.graph.topology);
    for (auto& [sink, p] : source.graph.programs) {
        out << "program " << sink << ' ' << p.schema << ' ' << p.count << ' ' << p.seed << ' '
            << p.lifetime << ' ' << p.target << ' ' << (p.prototype.empty() ? "-" : p.prototype)
            << '\n';
        for (auto& [id, node] : p.graph.nodes)
            out << "op " << sink << ' ' << id << ' ' << node.type << ' ' << p.values.at(id) << '\n';
        wires("edge " + std::to_string(sink), p.graph);
    }
    return out.str();
}
} // namespace tour::motion

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_particle_lab.h"
#include <Engine/Particles/motion_asset.h>
#include <algorithm>
#include <cmath>

namespace editor::particles {
namespace {
constexpr const char* types[] = {anchor,
                                 tour::kPainted,
                                 tour::kHeightfield,
                                 tour::kPlacement,
                                 tour::kHeightFilter,
                                 tour::kEmitter};

uint32_t slot(const tour::Graph& g) {
    uint32_t id = 1;
    while (g.topology.nodes.contains(id))
        ++id;
    return id;
}
bool wire(tour::Graph& g, uint32_t from, uint32_t to) {
    const auto& nodes = g.topology.nodes;
    if (!nodes.contains(from) || !nodes.contains(to) || from == to)
        return false;
    bool filter = nodes.at(to).type == tour::kHeightFilter;
    for (const auto& [id, link] : g.topology.links)
        if (link.from == from && link.to == to)
            return false;
    if (filter)
        std::erase_if(g.topology.links, [&](const auto& pair) { return pair.second.to == to; });
    return g.Connect(from, to, filter ? "points" : "sources") != 0;
}
using Values = std::array<float, 3>;
bool read(Kind kind, Property field, const tour::Attributes& a, Values& v) {
    if (field == Property::Selector && (kind == Kind::Painted || kind == Kind::Terrain)) {
        v = {float(a.selector)};
        return true;
    }
    if (field == Property::Height && kind == Kind::Height) {
        v = {a.minY, a.maxY};
        return true;
    }
    if (kind != Kind::Emitter)
        return false;
    switch (field) {
    case Property::Rate:
        v = {a.rate};
        break;
    case Property::Lifetime:
        v = {a.lifetime};
        break;
    case Property::Speed:
        v = {a.speed};
        break;
    case Property::Radius:
        v = {a.radius};
        break;
    case Property::Size:
        v = {a.sizeStart, a.sizeEnd};
        break;
    case Property::Color:
        v = {a.color.x, a.color.y, a.color.z};
        break;
    case Property::Mesh:
        v = {a.renderMode == tour::kMeshRender ? float(a.meshId) : -1.f};
        break;
    default:
        return false;
    }
    return true;
}
bool set(tour::Attributes& a, Property field, Values v) {
    if (!std::all_of(v.begin(), v.end(), [](float f) { return std::isfinite(f); }))
        return false;
    auto x = v[0];
    switch (field) {
    case Property::Rate:
        if (x < 0 || x > 500)
            return false;
        a.rate = x;
        break;
    case Property::Lifetime:
        if (x < .1f || x > 20)
            return false;
        a.lifetime = x;
        break;
    case Property::Speed:
        if (x < 0 || x > 10)
            return false;
        a.speed = x;
        break;
    case Property::Radius:
        if (x < 0 || x > 100)
            return false;
        a.radius = x;
        break;
    case Property::Size:
        if (x < .001f || x > 5 || v[1] < .001f || v[1] > 8)
            return false;
        a.sizeStart = x;
        a.sizeEnd = v[1];
        break;
    case Property::Color:
        if (!std::all_of(v.begin(), v.end(), [](float f) { return f >= 0 && f <= 1; }))
            return false;
        a.color = {x, v[1], v[2]};
        break;
    case Property::Height:
        if (x > v[1] || x < -1e6f || v[1] > 1e6f)
            return false;
        a.minY = x;
        a.maxY = v[1];
        break;
    case Property::Selector:
        if (x < -1 || x > 16777215 || x != std::floor(x))
            return false;
        a.selector = int(x);
        break;
    case Property::Mesh:
        if (x < -1 || x >= float(smvk::kMeshParticlesMaxBins) || x != std::floor(x))
            return false;
        a.renderMode = x < 0 ? tour::kBillboardRender : tour::kMeshRender;
        a.meshId = x < 0 ? 0 : uint32_t(x);
        break;
    default:
        return false;
    }
    return true;
}
} // namespace
Kind kindOf(const std::string& type) {
    for (size_t i = 0; i < std::size(types); i++)
        if (type == types[i])
            return Kind(i);
    return Kind::Custom;
}
const char* title(Kind kind) {
    static constexpr const char* labels[] = {"Orbit target",
                                             "Painted points",
                                             "Terrain points",
                                             "Scatter points",
                                             "Height filter",
                                             "Emitter",
                                             "Project source"};
    return labels[size_t(kind)];
}
void Lab::load(tour::Graph model, Positions positions) {
    graph = std::move(model);
    tickFraction = 0;
    canvas = {};
    past.clear();
    future.clear();
    notice.clear();
    diagnostic.clear();
    fit = true;
    pendingSave = false;
    playback = {};
    showStage = false;
    ++revision;
    clearPreview();
    for (const auto& [id, node] : graph.topology.nodes) {
        if (!selected())
            select(id);
        if (positions.contains(id))
            canvas.positions[id] = positions.at(id);
        else
            place(id);
    }
}
void Lab::place(uint32_t id) {
    auto kind = kindOf(graph.topology.nodes.at(id).type);
    Position p{kind == Kind::Emitter ? 470.f : kind == Kind::Height ? 235.f : 0.f, 0.f};
    for (;; p.y += 114.f) {
        bool occupied = false;
        for (auto& [key, at] : canvas.positions)
            if (std::abs(at.x - p.x) < 190 && std::abs(at.y - p.y) < 90) {
                occupied = true;
                break;
            }
        if (!occupied)
            break;
    }
    canvas.positions[id] = p;
}
void Lab::select(uint32_t id) {
    canvas.selectedNode = id ? int(id) : -1;
    canvas.selectedLink = canvas.pendingFrom = -1;
    canvas.dragNode = UINT32_MAX;
}
Lab::Snapshot Lab::snapshot() const {
    return {graph, canvas.positions, canvas.selectedNode, canvas.selectedLink};
}
void Lab::restore(Snapshot&& s) {
    graph = std::move(s.graph);
    canvas.positions = std::move(s.positions);
    canvas.selectedNode = s.node;
    canvas.selectedLink = s.link;
    canvas.pendingFrom = -1;
    canvas.dragNode = UINT32_MAX;
}
void Lab::checkpoint() {
    if (past.size() >= 64)
        past.pop_front();
    past.push_back(snapshot());
    future.clear();
}
const char* Lab::transport(const Command& c) {
    auto& p = playback;
    auto restart = [&] {
        tickFraction = 0;
        p.seconds = 0;
        p.step = false;
        p.tick = 0;
        ++revision;
    };
    switch (c.control) {
    case Transport::Pixels:
    case Transport::Status:
        break;
    case Transport::Off:
        showStage = false;
        p = {};
        restart();
        break;
    case Transport::Solo: {
        auto it = graph.topology.nodes.find(c.id);
        if (it == graph.topology.nodes.end() || it->second.type != tour::kEmitter)
            return "invalid_emitter";
        if (!graph.programs.contains(c.id) &&
            graph.attrs.at(c.id).renderMode != tour::kBillboardRender)
            return "mesh_requires_scene";
        showStage = true;
        if (p.mode != PreviewMode::Solo || p.solo != c.id) {
            p.mode = PreviewMode::Solo;
            p.solo = c.id;
            p.camera = Playback{}.camera;
            if (graph.programs.contains(c.id))
                p.camera = {0, 5, 7};
            restart();
        }
        break;
    }
    case Transport::Graph:
        showStage = true;
        if (p.mode != PreviewMode::Graph) {
            p.mode = PreviewMode::Graph;
            p.solo = 0;
            p.camera = {0, 25, 16};
            restart();
        }
        break;
    default:
        if (p.mode == PreviewMode::Off)
            return "stage_off";
        if (c.control == Transport::Restart)
            restart();
        if (c.control == Transport::Camera) {
            const auto [yaw, pitch, distance] = c.value;
            if (!(std::abs(yaw) <= 360 && std::abs(pitch) <= 89 && distance >= .25f &&
                  distance <= 100000.f))
                return "out_of_range";
            p.camera = c.value;
        }
        if (c.control == Transport::Play || c.control == Transport::Pause ||
            c.control == Transport::Step) {
            p.playing = c.control == Transport::Play;
            p.step = c.control == Transport::Step;
        }
        break;
    }
    return nullptr;
}

float Lab::advance(float delta) {
    if (playback.mode == PreviewMode::Off)
        return 0;
    // All preview sinks share the application clock. Single-step never
    // consumes a fractional presentation tick accumulated before pause.
    uint32_t ticks = playback.step ? 1u : 0u;
    if (playback.playing) {
        tickFraction += std::clamp(delta, 0.f, 1.f / 30.f) * 60;
        ticks = uint32_t(tickFraction);
        tickFraction -= float(ticks);
    }
    playback.step = false;
    playback.tick += ticks;
    playback.seconds = float(playback.tick) / 60;
    return float(ticks) / 60;
}

uint32_t Lab::motionSink() const {
    if (playback.mode == PreviewMode::Solo)
        return graph.programs.contains(playback.solo) ? playback.solo : 0;
    if (playback.mode == PreviewMode::Graph && !graph.programs.empty())
        return graph.programs.contains(selected()) ? selected() : graph.programs.begin()->first;
    return 0;
}
std::vector<smvk::ParticleEmitterGpu> Lab::isolatedRows() const {
    if (motionSink() && playback.mode == PreviewMode::Solo)
        return {};
    if (playback.mode == PreviewMode::Solo) {
        auto single = tour::Graph::Default();
        single.attrs.at(2) = graph.attrs.at(playback.solo);
        auto result = tour::Evaluate(
            single,
            [](auto&, int, std::vector<tour::Point>& points, std::string&) {
                points.emplace_back();
                return true;
            },
            1);
        return std::move(result.emitters);
    }
    if (playback.mode != PreviewMode::Graph || rows.empty())
        return {};
    glm::vec3 lo(rows.front().position), hi(lo);
    for (auto& row : rows) {
        lo = glm::min(lo, glm::vec3(row.position));
        hi = glm::max(hi, glm::vec3(row.position));
    }
    auto local = rows;
    for (auto& row : local)
        row.position -= glm::vec4((lo + hi) * .5f, 0);
    return local;
}
void Lab::clearPreview() {
    origins.clear();
    rows.clear();
    preview = {};
    diagnostic.clear();
    billboards = meshes = 0;
}
void Lab::update(const tour::Result& result) {
    origins.clear();
    if (result.ok)
        origins = result.origins;
    rows.clear();
    if (result.ok && playback.mode == PreviewMode::Graph)
        rows = result.emitters;
    diagnostic = result.ok ? result.warning : result.error;
    billboards = result.ok ? uint32_t(result.emitters.size()) : 0;
    meshes = result.ok ? uint32_t(result.meshEmitters.size() + origins.size()) : 0;
    using P = Info::Preview;
    preview = !result.ok                 ? P::Failed
              : !result.warning.empty()  ? P::Limited
              : billboards + meshes == 0 ? P::Empty
                                         : P::Ready;
}
const char* Lab::apply(const Command& c, Info& out, bool continuation) {
    out = {};
    out.request = c;
    auto& r = out.request;
    const auto& nodes = graph.topology.nodes;
    const auto& links = graph.topology.links;
    auto edit = [&] {
        if (!continuation || past.empty() || !future.empty())
            checkpoint();
        out.changed = true;
    };
    switch (c.op) {
    case Op::MotionProgram: {
        if (!nodes.contains(c.id) || nodes.at(c.id).type != tour::kEmitter)
            return "invalid_emitter";
        const bool bound = graph.programs.contains(c.id);
        if (c.motion == Motion::Continuous || (c.motion == Motion::Inspect && !bound)) {
            if (bound) {
                edit();
                graph.programs.erase(c.id);
            }
            break;
        }
        tour::motion::Program proposed;
        switch (c.motion) {
        case Motion::Wall:
            proposed = tour::motion::Program::preset(tour::motion::Kernel::Wall);
            break;
        case Motion::Surface:
        case Motion::Skinned:
            proposed = tour::motion::Program::preset(tour::motion::Kernel::Surface);
            if (c.motion == Motion::Skinned)
                proposed.target = tour::motion::skinnedPanel;
            break;
        case Motion::Fracture:
            proposed = tour::motion::Program::preset(tour::motion::Kernel::Fracture);
            break;
        default: {
            if (!bound)
                return "no_program";
            proposed = graph.programs.at(c.id);
            float x = c.value[0];
            if (c.motion == Motion::Count || c.motion == Motion::Seed) {
                if (!(x >= 0 && x <= 16777215 && std::floor(x) == x))
                    return "out_of_range";
                (c.motion == Motion::Count ? proposed.count : proposed.seed) = uint32_t(x);
            } else if (c.motion == Motion::Life)
                proposed.lifetime = x;
            else if (c.motion != Motion::Inspect) {
                const char* type = nullptr;
                switch (c.motion) {
                case Motion::Radius:
                    type = "scatter.sphere";
                    break;
                case Motion::Delay:
                    type = "delay.byRow";
                    break;
                case Motion::Settle:
                    type = "motion.criticalSpring";
                    break;
                case Motion::Offset:
                    type = "motion.attach";
                    break;
                case Motion::Release:
                    type = "release.at";
                    break;
                case Motion::Limit:
                    type = "motion.coast";
                    break;
                case Motion::Strength:
                    type = "motion.break";
                    break;
                default:
                    return "invalid_property";
                }
                auto plan = tour::motion::compile("effect", c.id, proposed);
                auto it = std::find_if(plan.order.begin(), plan.order.end(), [&](uint32_t id) {
                    return proposed.graph.nodes.at(id).type == type;
                });
                if (it == plan.order.end())
                    return "invalid_property";
                proposed.values.at(*it) = x;
            }
            break;
        }
        }
        auto plan = tour::motion::compile("effect", c.id, proposed);
        if (!plan)
            return "out_of_range";
        const auto& p = plan.params;
        auto& m = out.motion;
        m.kind = plan.kernel == tour::motion::Kernel::Wall      ? Motion::Wall
                 : plan.kernel == tour::motion::Kernel::Surface ? Motion::Surface
                                                                : Motion::Fracture;
        if (m.kind == Motion::Surface && plan.target == tour::motion::skinnedPanel)
            m.kind = Motion::Skinned;
        m.key = plan.key;
        m.count = p.count;
        m.seed = p.seed;
        m.life = proposed.lifetime;
        m.radius = p.radius;
        m.delay = p.delay;
        m.settle = p.settle;
        m.offset = p.offset;
        m.release = p.releaseSeconds;
        m.limit = p.speedLimit;
        m.strength = p.strength;
        if (c.motion != Motion::Inspect) {
            edit();
            graph.programs[c.id] = std::move(proposed);
        }
        break;
    }
    case Op::Stage:
        if (auto* error = transport(c))
            return error;
        out.playback = playback;
        return nullptr;
    case Op::Status:
        break;
    case Op::Undo:
    case Op::Redo: {
        auto& src = c.op == Op::Undo ? past : future;
        auto& dst = c.op == Op::Undo ? future : past;
        if (src.empty())
            return "empty_history";
        dst.push_back(snapshot());
        restore(std::move(src.back()));
        src.pop_back();
        out.changed = true;
        break;
    }
    case Op::Link: {
        auto it = links.lower_bound(c.id);
        if (it == links.end())
            return "invalid_link";
        r.id = it->first;
        r.to = it->second.to;
        out.from = it->second.from;
        if (++it != links.end())
            out.next = it->first;
        break;
    }
    case Op::Node: {
        auto it = nodes.lower_bound(c.id);
        if (it == nodes.end())
            return "invalid_node";
        r.id = it->first;
        if (++it != nodes.end())
            out.next = it->first;
        break;
    }
    case Op::Select:
        if (!nodes.contains(c.id))
            return "invalid_node";
        select(c.id);
        break;
    case Op::Add:
    case Op::Insert: {
        if (nodes.size() >= 128)
            return "node_limit";
        Kind kind = c.op == Op::Insert ? Kind::Height : c.kind;
        if (size_t(kind) >= std::size(types))
            return "invalid_type";
        auto next = graph;
        uint32_t id = slot(next);
        next.topology.nodes.emplace(id, tour::Graph::MakeNode(id, types[size_t(kind)]));
        next.attrs[id] = {};
        if (c.op == Op::Insert) {
            if (!links.contains(c.id))
                return "invalid_link";
            const auto& link = links.at(c.id);
            next.topology.links.erase(c.id);
            if (!wire(next, link.from, id) || !wire(next, id, link.to))
                return "invalid_link";
        } else if (c.to) {
            // Explicit peer for both the menu and the TCP transport.
            bool sink = kind == Kind::Emitter;
            if (!wire(next, sink ? c.to : id, sink ? id : c.to))
                return "invalid_link";
        }
        if (next.topology.links.size() > 512)
            return "link_limit";
        edit();
        graph = std::move(next);
        place(id);
        select(id);
        fit = true;
        r.id = id;
        break;
    }
    case Op::Remove: {
        if (!nodes.contains(c.id))
            return "invalid_node";
        if (nodes.at(c.id).type == tour::kEmitter &&
            std::count_if(nodes.begin(), nodes.end(), [](auto& p) {
                return p.second.type == tour::kEmitter;
            }) == 1)
            return "last_emitter";
        edit();
        graph.Remove(c.id);
        canvas.positions.erase(c.id);
        select(nodes.empty() ? 0 : nodes.begin()->first);
        break;
    }
    case Op::Connect: {
        auto next = graph;
        if (!wire(next, c.id, c.to))
            return "invalid_link";
        if (next.topology.links.size() > 512)
            return "link_limit";
        edit();
        graph = std::move(next);
        select(c.to);
        break;
    }
    case Op::Disconnect:
        if (!links.contains(c.id))
            return "invalid_link";
        edit();
        graph.topology.links.erase(c.id);
        select(selected());
        break;
    case Op::Move: {
        if (!nodes.contains(c.id))
            return "invalid_node";
        auto& p = canvas.positions.at(c.id);
        if (!(std::abs(c.value[0]) <= 1e6f && std::abs(c.value[1]) <= 1e6f))
            return "out_of_range";
        if (c.value[0] != p.x || c.value[1] != p.y) {
            edit();
            p = {c.value[0], c.value[1]};
        }
        break;
    }
    case Op::Read:
    case Op::Set: {
        if (!nodes.contains(c.id))
            return "invalid_node";
        auto& a = graph.attrs.at(c.id);
        if (!read(kindOf(nodes.at(c.id).type), c.property, a, r.value))
            return "invalid_property";
        if (c.op == Op::Set && c.value != r.value) {
            auto proposed = a;
            if (!set(proposed, c.property, c.value))
                return "out_of_range";
            edit();
            a = proposed;
            r.value = c.value;
        }
        break;
    }
    }
    if (out.changed && c.op != Op::Move) {
        clearPreview();
        // A topology change can assign a row to a different source.
        if (c.op != Op::Set || c.property == Property::Mesh || graph.programs.contains(c.id))
            ++revision;
        if (motionSink() || c.op == Op::MotionProgram) {
            playback.tick = 0;
            playback.seconds = tickFraction = 0;
            playback.step = false;
        }
        if (playback.mode == PreviewMode::Solo &&
            (!nodes.contains(playback.solo) || nodes.at(playback.solo).type != tour::kEmitter ||
             (!graph.programs.contains(playback.solo) &&
              graph.attrs.at(playback.solo).renderMode != tour::kBillboardRender)))
            playback = {};
    }
    if (c.op != Op::Link && nodes.contains(r.id)) {
        r.kind = kindOf(nodes.at(r.id).type);
        auto p = canvas.positions.at(r.id);
        out.x = p.x;
        out.y = p.y;
    }
    out.selected = selected();
    out.nodes = uint32_t(nodes.size());
    out.links = uint32_t(links.size());
    out.undo = uint32_t(past.size());
    out.redo = uint32_t(future.size());
    out.preview = preview;
    out.billboards = billboards;
    out.meshes = meshes;
    return nullptr;
}
} // namespace editor::particles

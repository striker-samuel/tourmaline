// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Particles/motion_program.h>
#include <array>
#include <cmath>
#include <tuple>

namespace tour::motion {
namespace {
struct Schema {
    const char* type;
    const char* input;
    const char* output;
    float Parameters::* member{};
    float minimum{}, maximum{}, initial{};
};
constexpr Schema ops[] = {
    {"target.byOrdinal", "", "rest"},
    {"scatter.sphere", "rest", "offset", &Parameters::radius, 0, 1000, 3},
    {"delay.byRow", "offset", "delayed", &Parameters::delay, 0, 600, 0.5f},
    {"motion.criticalSpring", "delayed", "mesh", &Parameters::settle, 0.001f, 600, 0.5f},
    {"draw.mesh", "mesh", ""},
    {"target.byArea", "", "triangle"},
    {"motion.attach", "triangle", "attached", &Parameters::offset, -100, 100, 0.02f},
    {"release.at", "attached", "released", &Parameters::releaseSeconds, 0, 600, 2},
    {"motion.coast", "released", "mesh", &Parameters::speedLimit, 0, 1000, 5},
    {"target.fracture", "", "shard"},
    {"motion.break", "shard", "uv", &Parameters::strength, 0, 100, 1},
    {"draw.frozen", "uv", ""}};
constexpr unsigned wallOps[]{0, 1, 2, 3, 4}, surfaceOps[]{5, 6, 7, 8, 4}, fractureOps[]{9, 10, 11};
std::span<const unsigned> chain(Kernel kernel) {
    switch (kernel) {
    case Kernel::Wall:
        return wallOps;
    case Kernel::Surface:
        return surfaceOps;
    case Kernel::Fracture:
        return fractureOps;
    default:
        return {};
    }
}
const Schema* schemaOf(std::string_view type) {
    for (auto& row : ops)
        if (type == row.type)
            return &row;
    return nullptr;
}
} // namespace

bool validPlan(const Plan& plan) {
    const auto& p = plan.params;
    if (!plan || !plan.sink || !p.count || p.count > maxSlots || !p.lifeTicks ||
        p.lifeTicks > 600 * hz || plan.target.empty() ||
        (plan.kernel == Kernel::Fracture) != plan.prototype.empty())
        return false;
    auto stages = chain(plan.kernel);
    if (stages.empty())
        return false;
    uint64_t key = version;
    for (auto op : stages) {
        const auto& spec = ops[op];
        if (spec.member) {
            auto x = p.*(spec.member);
            if (!(x >= spec.minimum && x <= spec.maximum))
                return false;
        }
        key = key * 257 + op + 1;
    }
    return plan.key == key * 257 + sizeof(Identity);
}
bool Program::add(uint32_t id, std::string_view type, float value) {
    auto* spec = schemaOf(type);
    if (!spec || !id || graph.nodes.contains(id) || graph.nodes.size() >= 64)
        return false;
    Node node{id, std::string(type), {}};
    if (*spec->input)
        node.ports.push_back({"in", spec->input, PortDirection::Input});
    if (*spec->output)
        node.ports.push_back({"out", spec->output, PortDirection::Output});
    graph.nodes.emplace(id, std::move(node));
    values[id] = value;
    return true;
}
Program Program::preset(Kernel kind) {
    Program p;
    switch (kind) {
    case Kernel::Wall:
        p.target = "wall.rest";
        p.prototype = "brick";
        break;
    case Kernel::Surface:
        p.target = "surface.panel";
        p.prototype = "chip";
        break;
    case Kernel::Fracture:
        p.target = "fracture.screen";
        p.lifetime = 2;
        break;
    default:
        return p;
    }
    uint32_t previous = 0;
    for (unsigned op : chain(kind)) {
        uint32_t id = previous + 1;
        p.add(id, ops[op].type, ops[op].initial);
        if (previous)
            p.graph.links.emplace(previous, Link{previous, previous, id, "out", "in"});
        previous = id;
    }
    return p;
}

Plan compile(std::string_view effect, uint32_t sink, const Program& p) {
    Plan out;
    out.sink = sink;
    auto fail = [&](uint32_t id, std::string_view port, const std::string& why) {
        out.error = std::string(effect) + " sink " + std::to_string(sink) + " node " +
                    std::to_string(id) + "." + std::string(port) + " " + why;
        return out;
    };
    if (!sink || p.schema != version)
        return fail(0, "program", "unknown version or sink");
    if (!p.count || p.count > maxSlots)
        return fail(0, "count", "expected 1..65536");
    if (!(p.lifetime >= 1.f / hz && p.lifetime <= 600))
        return fail(0, "lifetime", "expected 1 tick to 600 s");
    if (p.graph.nodes.size() > 64 || p.values.size() != p.graph.nodes.size() ||
        p.graph.links.size() > 64)
        return fail(0, "program", "invalid node, value or wire count");
    auto& params = out.params;
    params.count = p.count;
    params.seed = p.seed;
    params.lifeTicks = uint32_t(std::round(p.lifetime * hz));
    uint32_t draw = 0;
    Document canonical;
    std::map<uint32_t, uint32_t> previous;
    for (auto& [id, node] : p.graph.nodes) {
        auto* spec = schemaOf(node.type);
        if (!spec || !id || node.id != id)
            return fail(id, "op", "unsupported operator or ID");
        if (!p.values.contains(id) || !std::isfinite(p.values.at(id)) ||
            p.values.at(id) < spec->minimum || p.values.at(id) > spec->maximum)
            return fail(id, "value", "invalid " + node.type + " parameter");
        if (!*spec->output) {
            if (draw)
                return fail(id, "draw", "multiple draw writers");
            draw = id;
        }
        // Recreate ports from the engine schema. A document cannot change
        // a plug's type to bypass the stage and ownership checks.
        Node n{id, node.type, {}};
        if (*spec->input)
            n.ports.push_back({"in", spec->input, PortDirection::Input});
        if (*spec->output)
            n.ports.push_back({"out", spec->output, PortDirection::Output});
        canonical.nodes.emplace(id, std::move(n));
    }
    if (!draw)
        return fail(0, "draw", "missing output");
    for (auto& [id, w] : p.graph.links) {
        const auto* src = canonical.FindPort(w.from, w.output, PortDirection::Output);
        const auto* dst = canonical.FindPort(w.to, w.input, PortDirection::Input);
        if (!id || id != w.id || !src || !dst || src->type != dst->type ||
            !previous.emplace(w.to, w.from).second)
            return fail(w.to, w.input, "incompatible wire or duplicate input");
    }
    canonical.links = p.graph.links;
    auto topo = Validate(canonical);
    if (!topo.ok)
        return fail(draw, "in", topo.error);
    std::set<uint32_t> live;
    for (uint32_t id = draw; id;) {
        live.insert(id);
        auto& spec = *schemaOf(canonical.nodes.at(id).type);
        if (!*spec.input)
            break;
        if (!previous.contains(id))
            return fail(id, "in", "missing " + std::string(spec.input) + " provider");
        id = previous.at(id);
    }
    uint64_t key = version;
    for (auto id : topo.order) {
        if (!live.contains(id))
            continue;
        out.order.push_back(id);
        auto* spec = schemaOf(canonical.nodes.at(id).type);
        if (spec->member)
            params.*(spec->member) = p.values.at(id);
        key = key * 257 + (spec - ops) + 1;
    }
    for (Kernel k : {Kernel::Wall, Kernel::Surface, Kernel::Fracture}) {
        auto expected = chain(k);
        if (std::equal(expected.begin(),
                       expected.end(),
                       out.order.begin(),
                       out.order.end(),
                       [&](unsigned op, uint32_t id) {
                           return canonical.nodes.at(id).type == ops[op].type;
                       })) {
            out.kernel = k;
            break;
        }
    }
    if (chain(out.kernel).empty())
        return fail(draw, "in", "unsupported program");
    if (p.target.empty())
        return fail(out.order.front(), "target", "missing target binding");
    if (out.kernel != Kernel::Fracture && p.prototype.empty())
        return fail(draw, "mesh", "missing mesh binding");
    if (out.kernel == Kernel::Fracture && !p.prototype.empty())
        return fail(draw, "mesh", "unexpected mesh binding");
    out.target = p.target;
    out.prototype = p.prototype;
    out.key = key * 257 + sizeof(Identity);
    return out;
}

std::vector<Target> wall(uint32_t count, uint32_t columns, glm::vec2 pitch) {
    if (!columns || !count || count > maxSlots || columns > maxSlots ||
        !(pitch.x > 0 && pitch.y > 0))
        return {};
    uint32_t rows = (count + columns - 1) / columns;
    std::vector<Target> targets(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t y = i / columns;
        targets[i].positionRow = {(float(i % columns) - 0.5f * (columns - 1)) * pitch.x,
                                  (float(y) - 0.5f * (rows - 1)) * pitch.y,
                                  0.f,
                                  float(y) / std::max(1u, rows - 1)};
    }
    return targets;
}
void spring(Translation& state, glm::vec3 target, float settle, float h) {
    if (h <= 0)
        return;
    const auto x = state.position - target;
    const float w = 6 / settle, e = std::exp(-w * h);
    auto b = state.velocity + w * x;
    state.position = target + (x + b * h) * e;
    state.velocity = (state.velocity - w * b * h) * e;
}
uint32_t mixBits(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return x ^ (x >> 16);
}
static float unit(uint32_t x) {
    return float(mixBits(x) >> 8) * (1.f / 16777216.f);
}
glm::vec3 scatter(uint32_t seed, uint32_t ordinal, float radius) {
    auto key = mixBits(seed ^ ordinal);
    float z = 2 * unit(key) - 1, angle = 6.28318530718f * unit(key + 1);
    float r = std::sqrt(std::max(0.f, 1 - z * z));
    return (radius * std::cbrt(unit(key + 2))) *
           glm::vec3(r * std::cos(angle), r * std::sin(angle), z);
}
Translation wallPose(const Parameters& p, const Target& t, uint32_t ordinal, uint32_t age) {
    glm::vec3 rest(t.positionRow);
    Translation result{rest + scatter(p.seed, ordinal, p.radius), {}};
    spring(result, rest, p.settle, float(age) / hz - p.delay * t.positionRow.w);
    return result;
}
Surface surface(std::span<const glm::vec3> vertices,
                std::span<const uint32_t> indices,
                uint64_t topology) {
    auto fail = [](const char* reason) {
        Surface s;
        s.error = reason;
        return s;
    };
    if (!topology || indices.empty() || indices.size() % 3 || indices.size() / 3 > UINT32_MAX)
        return fail("expected indexed triangles and a topology revision");
    Surface out;
    out.topology = topology;
    std::vector<double> areas;
    double sum = 0;
    for (size_t i = 0; i < indices.size(); i += 3) {
        const auto ia = indices[i], ib = indices[i + 1], ic = indices[i + 2];
        if (std::max({ia, ib, ic}) >= vertices.size())
            return fail("surface index out of bounds");
        auto a = vertices[ia], b = vertices[ib], c = vertices[ic];
        double area =
            glm::length(glm::cross(glm::dvec3(b) - glm::dvec3(a), glm::dvec3(c) - glm::dvec3(a)));
        if (!std::isfinite(area))
            return fail("non-finite triangle area");
        if (area == 0)
            continue;
        sum += area;
        areas.push_back(sum);
        out.triangles.push_back({{a, 0}, {b, 0}, {c, 0}, {ia, ib, ic, uint32_t(i / 3)}});
    }
    if (!sum)
        return fail("surface has no non-degenerate triangles");
    for (size_t i = 0; i < areas.size(); ++i)
        out.triangles[i].aCdf.w = float(areas[i] / sum);
    return out;
}
Attachment attach(const Surface& mesh, uint32_t seed, uint32_t ordinal) {
    if (!mesh)
        return {};
    const auto key = mixBits(seed ^ ordinal);
    auto it = std::upper_bound(mesh.triangles.begin(),
                               mesh.triangles.end(),
                               unit(key),
                               [](float q, const Triangle& t) { return q < t.aCdf.w; });
    if (it == mesh.triangles.end())
        return {};
    float r = std::sqrt(unit(key + 1)), v = unit(key + 2);
    return {mesh.topology, uint32_t(it - mesh.triangles.begin()), {1 - r, r * (1 - v), r * v}};
}
void Tracker::tick(const Surface* mesh,
                   const Attachment& a,
                   const glm::mat4& model,
                   float offset,
                   float limit,
                   bool release,
                   std::span<const glm::vec4> positions) {
    if (released) {
        state.position += state.velocity / float(hz);
        return;
    }
    if (release || !mesh || !*mesh || a.topology != mesh->topology ||
        a.triangle >= mesh->triangles.size()) {
        released = true;
        return;
    }
    const auto& t = mesh->triangles[a.triangle];
    auto point = [&](glm::vec4 v) { return glm::vec3(model * glm::vec4(glm::vec3(v), 1.f)); };
    if ((valid && deformed != !positions.empty()) ||
        (!positions.empty() &&
         std::max({t.indices.x, t.indices.y, t.indices.z}) >= positions.size())) {
        released = true;
        return;
    }
    deformed = !positions.empty();
    auto x = point(deformed ? positions[t.indices.x] : t.aCdf);
    auto y = point(deformed ? positions[t.indices.y] : t.b);
    auto z = point(deformed ? positions[t.indices.z] : t.c);
    auto n = glm::cross(y - x, z - x);
    float len = glm::length(n);
    if (!(len > 1e-12f) || !std::isfinite(len)) {
        released = true;
        return;
    }
    auto p = x * a.weights.x + y * a.weights.y + z * a.weights.z + n * (offset / len);
    auto vel = valid ? (p - state.position) * float(hz) : glm::vec3(0.f);
    float speed = glm::length(vel);
    if (speed > limit)
        vel *= limit / speed;
    state = {p, vel};
    valid = true;
}

std::vector<Grant> reserve(std::span<const Request> pending, uint32_t capacity) {
    capacity = std::min(capacity, maxSlots);
    std::vector<Request> requests(pending.begin(), pending.end());
    auto key = [](const Event& e) {
        return std::tuple(e.tick, e.world, e.instance, e.generation, e.sink, e.sequence);
    };
    std::stable_sort(requests.begin(), requests.end(), [&](const Request& a, const Request& b) {
        return key(a.event) < key(b.event);
    });
    std::vector<Grant> result;
    uint32_t used = 0;
    for (auto& req : requests) {
        if (!result.empty() && key(result.back().event) == key(req.event))
            continue;
        uint32_t count = std::min(req.count, capacity - used);
        result.push_back({req.event, req.count, used, count});
        used += count;
    }
    return result;
}
} // namespace tour::motion

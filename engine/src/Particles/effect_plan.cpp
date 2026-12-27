// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Asset/content_registry.h>
#include <Engine/Particles/effect_document.h>
#include <Engine/Particles/effect_plan.h>
#include <bit>
#include <cstring>
#include <limits>
#include <set>

namespace tour::motion {
namespace {
constexpr uint32_t magic = 0x32505846; // FXP2
constexpr size_t limitBytes = 64u << 20;
static_assert(std::endian::native == std::endian::little && sizeof(Parameters) == 40);
static_assert(sizeof(glm::vec3) == 12 && sizeof(glm::vec4) == 16);

struct Writer {
    std::vector<uint8_t> bytes;
    bool append(const void* src, size_t size) {
        if (size > limitBytes - bytes.size())
            return false;
        if (size) {
            auto* p = static_cast<const uint8_t*>(src);
            bytes.insert(bytes.end(), p, p + size);
        }
        return true;
    }
    template <class T> bool value(const T& x) {
        static_assert(std::is_trivially_copyable_v<T>);
        return append(&x, sizeof(T));
    }
    template <class T> bool array(const T& items, size_t limit) {
        using Element = typename T::value_type;
        static_assert(std::is_trivially_copyable_v<Element>);
        return items.size() <= limit && value(uint32_t(items.size())) &&
               append(items.data(), items.size() * sizeof(Element));
    }
};
struct Reader {
    std::span<const uint8_t> data;
    template <class T> bool value(T& x) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (data.size() < sizeof(T))
            return false;
        std::memcpy(&x, data.data(), sizeof(T));
        data = data.subspan(sizeof(T));
        return true;
    }
    template <class T> bool array(T& items, size_t limit) {
        using Element = typename T::value_type;
        static_assert(std::is_trivially_copyable_v<Element>);
        uint32_t count = 0;
        if (!value(count) || count > limit || count > data.size() / sizeof(Element))
            return false;
        items.resize(count);
        if (count)
            std::memcpy(items.data(), data.data(), count * sizeof(Element));
        data = data.subspan(count * sizeof(Element));
        return true;
    }
};
template <class IO, class Row> bool emitter(IO& io, Row& a) {
    return io.value(a.rate) && io.value(a.sizeStart) && io.value(a.sizeEnd) &&
           io.value(a.lifetime) && io.value(a.speed) && io.value(a.radius) &&
           io.value(a.renderMode) && io.value(a.meshId) && io.value(a.color);
}
template <class IO, class Row> bool input(IO& io, Row& a) {
    return io.array(a.type, 64) && io.value(a.selector) && io.value(a.low) && io.value(a.high);
}
template <class IO, class Row> bool resources(IO& io, Row& b) {
    auto& p = b.plan;
    return io.value(p.kernel) && io.value(p.key) && io.value(p.params) && io.array(p.target, 256) &&
           io.array(p.prototype, 256) && io.value(b.color) && io.value(b.size) &&
           io.array(b.targets, maxSlots) && io.value(b.source.topology) &&
           io.array(b.source.triangles, maxSlots) && io.array(b.shards, maxSlots) &&
           io.array(b.vertices, maxSlots) && io.array(b.indices, maxSlots * 6);
}
bool validInput(const Input& x) {
    return (x.type == origin || x.type == kHeightfield || x.type == kPainted ||
            x.type == kPlacement) &&
           x.selector >= -1 && x.selector <= 16777215 && std::isfinite(x.low) &&
           std::isfinite(x.high) && x.low <= x.high;
}
bool validBinding(const Binding& b) {
    const auto& p = b.plan;
    return p.target.size() <= 256 && p.prototype.size() <= 256 &&
           p.target.find('\0') == p.target.npos && p.prototype.find('\0') == p.prototype.npos &&
           (p.kernel == Kernel::Wall) == !b.targets.empty() &&
           (p.kernel == Kernel::Surface) == !b.source.triangles.empty() &&
           (p.kernel == Kernel::Fracture) == !b.shards.empty() &&
           (p.kernel != Kernel::Fracture || (b.indices.empty() && b.vertices.empty())) &&
           b.validate().empty();
}
uint64_t revision(std::string_view text) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : text)
        hash = (hash ^ c) * 1099511628211ull;
    return hash;
}
} // namespace

bool compileEffect(std::string_view key,
                   std::string_view text,
                   EffectPlan& output,
                   std::string& error,
                   const ResolveBinding& resolver) {
    EffectDocument doc;
    if (!parseEffect(key, text, doc, error))
        return false;
    EffectPlan next;
    next.revision = revision(text);
    auto& g = doc.graph;
    std::map<uint32_t, std::vector<uint32_t>> from;
    for (auto& [id, edge] : g.topology.links)
        from[edge.to].push_back(edge.from);
    uint64_t resourceSize = 0;
    for (auto& [id, node] : g.topology.nodes) {
        if (node.type != kEmitter)
            continue;
        auto fail = [&](std::string why) {
            error = std::string(key) + " sink " + std::to_string(id) + " " + why;
            return false;
        };
        auto& sink = next.sinks.emplace_back();
        sink.id = id;
        sink.attributes = g.attrs.at(id);
        // Each filter has a single incoming edge. Collapse the inclusive
        // height intervals without changing the order of the sink's wires.
        for (auto head : from[id]) {
            constexpr float bound = std::numeric_limits<float>::max();
            Input x{"", -1, -bound, bound};
            while (g.topology.nodes.at(head).type == kHeightFilter) {
                if (from[head].size() != 1)
                    return fail("height filter " + std::to_string(head) + " requires one input");
                auto& a = g.attrs.at(head);
                x.low = std::max(x.low, a.minY);
                x.high = std::min(x.high, a.maxY);
                head = from[head].front();
            }
            x.type = g.topology.nodes.at(head).type;
            x.selector = g.attrs.at(head).selector;
            if (!validInput(x))
                return fail("invalid source or empty height interval at " + std::to_string(head));
            sink.inputs.push_back(std::move(x));
        }
        if (sink.inputs.empty())
            return fail("missing point source");
        if (auto it = g.programs.find(id); it != g.programs.end()) {
            auto plan = compile(key, id, it->second);
            if (!plan) {
                error = plan.error;
                return false;
            }
            auto b = std::make_shared<Binding>();
            if (resolver) {
                std::string why;
                if (!resolver(plan, *b, why))
                    return fail(why);
                b->plan = plan;
            } else
                *b = builtInBinding(plan);
            b->color = glm::vec4(sink.attributes.color, 0);
            if (!validBinding(*b))
                return fail("cannot resolve " + plan.target + " / " + plan.prototype + " " +
                            b->validate());
            resourceSize += b->vertices.size() * sizeof(PieceVertex) + b->indices.size() * 4 +
                            b->source.triangles.size() * sizeof(Triangle) +
                            b->targets.size() * sizeof(Target) + b->shards.size() * sizeof(Shard);
            if (resourceSize > limitBytes)
                return fail("effect exceeds 64 MiB");
            sink.binding = std::move(b);
        }
    }
    output = std::move(next);
    return true;
}
bool cookEffect(std::string_view key,
                std::string_view text,
                std::vector<uint8_t>& output,
                std::string& error,
                const ResolveBinding& resolver) {
    EffectPlan plan;
    if (!compileEffect(key, text, plan, error, resolver))
        return false;
    Writer w;
    w.value(magic);
    w.value(plan.revision);
    w.value(uint32_t(plan.sinks.size()));
    for (auto& sink : plan.sinks) {
        auto bad = [&]() {
            error =
                std::string(key) + " sink " + std::to_string(sink.id) + " exceeds package limits";
            return false;
        };
        if (!w.value(sink.id) || !emitter(w, sink.attributes) ||
            !w.value(uint32_t(sink.inputs.size())))
            return bad();
        for (auto& x : sink.inputs)
            if (!input(w, x))
                return bad();
        if (!w.value(uint32_t(bool(sink.binding))) ||
            (sink.binding && !resources(w, *sink.binding)))
            return bad();
    }
    output = std::move(w.bytes);
    return true;
}
bool decodeEffect(std::span<const uint8_t> bytes, EffectPlan& output, std::string& error) {
    Reader r{bytes};
    EffectPlan next;
    uint32_t tag = 0, count = 0, previous = 0;
    error = "Invalid compiled particle effect. Recook required.";
    if (bytes.size() > limitBytes || !r.value(tag) || tag != magic || !r.value(next.revision) ||
        !r.value(count) || !count || count > 128)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        auto& sink = next.sinks.emplace_back();
        uint32_t points = 0, program = 0;
        auto& a = sink.attributes;
        if (!r.value(sink.id) || sink.id <= previous || !emitter(r, a) ||
            !validAttributes(kEmitter, a) || a.renderMode > kMeshRender ||
            (a.renderMode == kMeshRender && a.meshId >= smvk::kMeshParticlesMaxBins) ||
            !r.value(points) || !points || points > 512)
            return false;
        previous = sink.id;
        sink.inputs.resize(points);
        for (auto& x : sink.inputs)
            if (!input(r, x) || !validInput(x))
                return false;
        if (!r.value(program) || program > 1)
            return false;
        if (program) {
            auto binding = std::make_shared<Binding>();
            binding->plan.sink = sink.id;
            if (!resources(r, *binding) || !validBinding(*binding)) {
                error = "Invalid particle resource or program layout at sink " +
                        std::to_string(sink.id);
                return false;
            }
            sink.binding = std::move(binding);
        }
    }
    if (!r.data.empty())
        return false;
    output = std::move(next);
    error.clear();
    return true;
}
bool loadEffect(ContentRegistry& registry, uint64_t id, EffectPlan& output, std::string& error) {
    const auto* record = registry.Find(id);
    if (!record || record->kind != smvk::kCatalogKindParticleEffect) {
        error = "Missing particle effect ID " + std::to_string(id);
        return false;
    }
    auto bytes = registry.Read(id, error);
    if (!bytes)
        return false;
    if (decodeEffect(*bytes, output, error))
        return true;
    error = record->path + " " + error;
    return false;
}

Activation bindEffect(const EffectPlan& plan,
                      glm::vec3 originPosition,
                      const SourceProvider& provider,
                      std::span<const Override> overrides,
                      uint32_t capacity) {
    Activation out;
    auto bad = [](uint32_t id, std::string why) {
        Activation failed;
        failed.rows.error = "sink " + std::to_string(id) + " " + why;
        return failed;
    };
    if (plan.sinks.empty())
        return bad(0, "no compiled effect");
    std::map<uint32_t, const Override*> changes;
    for (auto& o : overrides)
        if (!changes.emplace(o.sink, &o).second)
            return bad(o.sink, "duplicate overrides");
    std::map<std::pair<std::string, int>, std::vector<Point>> inputs;
    std::vector<Point> points;
    for (auto& sink : plan.sinks) {
        const auto id = sink.id;
        auto a = sink.attributes;
        auto b = sink.binding;
        if (auto it = changes.find(id); it != changes.end()) {
            const auto& o = *it->second;
            if (o.rate) {
                if (b)
                    return bad(id, "burst has no rate");
                a.rate = *o.rate;
            }
            if (o.binding) {
                if (!b || o.binding->plan.sink != id || o.binding->plan.kernel != b->plan.kernel ||
                    !validBinding(*o.binding))
                    return bad(id, "invalid resource override");
                b = o.binding;
            }
            if (o.tint) {
                if (b && b->plan.kernel == Kernel::Fracture)
                    return bad(id, "screen break has no tint");
                a.color = *o.tint;
                if (b) {
                    auto colored = std::make_shared<Binding>(*b);
                    colored->color = glm::vec4(a.color, b->color.w);
                    b = std::move(colored);
                }
            }
            if (!validAttributes(kEmitter, a))
                return bad(id, "invalid instance setting");
            changes.erase(it);
        }
        points.clear();
        for (const auto& x : sink.inputs) {
            auto [it, first] = inputs.try_emplace({x.type, x.selector});
            if (first) {
                if (x.type == origin)
                    it->second.push_back({originPosition});
                else {
                    std::string why;
                    if (!provider || !provider(x.type, x.selector, it->second, why))
                        return bad(id, "missing " + x.type + " " + why);
                }
            }
            for (const auto& point : it->second) {
                if (!std::isfinite(glm::dot(point.position, point.position)) ||
                    !std::isfinite(point.weight))
                    return bad(id, "invalid position or weight");
                if (point.position.y >= x.low && point.position.y <= x.high)
                    points.push_back(point);
                if (points.size() > maxSlots)
                    return bad(id, "point budget exceeded");
            }
        }
        if (!AppendEmitterRows(out.rows, id, a, bool(b), points, capacity))
            return bad(id, out.rows.error);
        if (out.rows.origins.contains(id))
            out.bursts.emplace(id, std::move(b));
    }
    if (!changes.empty())
        return bad(changes.begin()->first, "unknown override");
    out.rows.ok = true;
    return out;
}
} // namespace tour::motion

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Core/Limits.h>
#include <Engine/Graph/procedural.h>
#include <bitset>

namespace tour {

// Compile at asset load. Evaluation needs no topology, heap, string or
// property lookup, and runs once per emitter, never per blade or sprite.
class ProceduralProgram {
  public:
    using Op = ProceduralGraph::Op;
    struct Inputs {
        float seconds = 0, weight = 1;
        glm::vec2 wind{};
        float speed = 0, height = 0, storm = 0, heat = 0, temperatureC = 0, rain = 0;
        float daylight = 1.f;
    };
    static constexpr size_t MaxPorts = 15;
    struct Output {
        glm::vec4 waves{1.f};
        struct Contact {
            float perMeter, minSpeed, burst, minImpact, inherit;
        } contact{};
        struct Box {
            float rate, radius;
            glm::vec3 velocity;
            float spread, drag, gravity, life, lifeRange, response;
        } box{};
        struct Drift {
            float height;
            uint32_t speciesMask, standMin, standMax;
        } drift{};
        struct Sprites {
            float size, endRatio, aspect, intensity;
            glm::vec3 tint;
        } sprites{};
        struct Field {
            float radiusScale, padding, trailSeconds, strength, lift, grassBend;

            WindVolume Sweep(glm::vec3 center, float radius, glm::vec3 velocity) const {
                const float speed = glm::length(velocity);
                const auto dir = velocity / std::max(.001f, speed);
                return {center,
                        radius * radiusScale + padding,
                        -dir * std::min(speed * trailSeconds, 18.f),
                        std::min(speed * lift, 12.f),
                        dir * std::min(speed * strength, 16.f)};
            }
        } field{};
        SurfaceLayer surface{};
        float roadDeposit = 0.f, shoreBoost = 0.f, meadowPockets = 0.f;
        float patchiness = 0.f, floor = 0.f, cardDensity = 1.f;
        uint32_t siteSeed = 0;
    };

    // Leave room for demo emitters, gameplay bursts and live graph previews.
    static constexpr size_t ReservedSprites = 8;
    static_assert(ReservedSprites < limits::MaxParticleEmitters);
    static constexpr size_t MaxSprites = limits::MaxParticleEmitters - ReservedSprites;
    static constexpr size_t MaxFields = WindLayers::Capacity;
    static constexpr size_t MaxMeshes = ProceduralSurfaces::MaxMeshes;
    static constexpr size_t MaxFoam = ProceduralSurfaces::MaxFoam;
    static constexpr size_t MaxRoutes = MaxSprites + MaxFields + MaxMeshes + MaxFoam;
    struct Route {
        uint32_t producerId, rendererId;
        Op producer;
        std::shared_ptr<const SurfaceMesh> mesh;
        std::string surface;
        Op renderer = Op::GpuSprites;
        bool Surface() const {
            return producer == Op::TerrainScatter || producer == Op::Shoreline;
        }
        bool Moving() const {
            return producer == Op::MotionBox || producer == Op::BodyMotion;
        }
    };
    struct Results {
        std::array<Output, MaxRoutes> outputs;
    };
    std::span<const Route> Routes() const {
        return routes_;
    }
    size_t SpriteCount() const {
        return spriteCount_;
    }
    size_t FieldCount() const {
        return fieldCount_;
    }
    size_t MeshCount() const {
        return meshCount_;
    }
    size_t FoamCount() const {
        return foamCount_;
    }
    bool HasSurfaces() const {
        return meshCount_ || foamCount_;
    }
    size_t InstructionCount() const {
        return code_.size();
    }
    bool SetParameter(const std::string& name, float value) {
        const auto it = knobs_.find(name);
        if (it == knobs_.end() || !(std::abs(value) <= 1e6f))
            return false;
        code_[it->second].args[0].literal = value;
        return true;
    }

    static ProceduralProgram Compile(const ProceduralGraph& g) {
        const auto& doc = g.topology;
        const auto check = Validate(doc);
        if (!check.ok)
            throw std::runtime_error(check.error);
        if (doc.nodes.size() > ProceduralGraph::MaxNodes)
            throw std::runtime_error("procedural node budget exceeded");
        ProceduralProgram result;
        std::map<uint32_t, int> regs;
        std::map<std::pair<uint32_t, std::string>, uint32_t> edges;
        std::set<std::pair<uint32_t, uint32_t>> routes;
        std::set<uint32_t> connected;
        for (const auto& [id, l] : doc.links) {
            if (l.input != "source") {
                edges[{l.to, l.input}] = l.from;
                continue;
            }
            if (!routes.emplace(l.to, l.from).second)
                throw std::runtime_error("duplicate producer to renderer link");
            connected.insert(l.from);
            connected.insert(l.to);
        }
        // Each (renderer,producer) pair owns a stable row independent of
        // link creation order. Source pins accept multiple distinct producers.
        for (auto [to, from] : routes) {
            const auto op = ProceduralGraph::Lookup(doc.nodes.at(from).type).op;
            const auto renderer = ProceduralGraph::Lookup(doc.nodes.at(to).type).op;
            result.routes_.push_back({from, to, op, {}, g.attrs.at(from).name, renderer});
            switch (op) {
            case Op::BodyMotion:
                ++result.fieldCount_;
                break;
            case Op::TerrainScatter:
                ++result.meshCount_;
                break;
            case Op::Shoreline:
                ++result.foamCount_;
                break;
            default:
                ++result.spriteCount_;
                break;
            }
            if (result.SpriteCount() > MaxSprites || result.FieldCount() > MaxFields ||
                result.MeshCount() > MaxMeshes || result.FoamCount() > MaxFoam)
                throw std::runtime_error("graph exceeds the sprite, wind, mesh or foam budget");
        }
        if (routes.empty())
            throw std::runtime_error("connect a producer to a compatible renderer");
        for (auto id : check.order) {
            const auto& spec = ProceduralGraph::Lookup(doc.nodes.at(id).type);
            const auto& attr = g.attrs.at(id);
            if (!(std::abs(attr.x) <= 1e6f && std::abs(attr.y) <= 1e6f) ||
                attr.values.size() != spec.inputs.size())
                throw std::runtime_error("invalid procedural attributes at node " +
                                         std::to_string(id));
            if (attr.mesh) {
                if (spec.op != Op::GpuMeshInstances)
                    throw std::runtime_error("only GpuMeshInstances accepts a mesh");
                const auto mesh = attr.mesh->Compile();
                for (auto& route : result.routes_)
                    if (route.rendererId == id)
                        route.mesh = mesh;
            }
            if (spec.op == Op::Parameter) {
                if (attr.name.empty() || attr.name.size() > 63 ||
                    !result.knobs_.emplace(attr.name, result.code_.size()).second)
                    throw std::runtime_error("expected a unique parameter name (1-63 bytes)");
            } else if (spec.op == Op::SurfaceContact) {
                if (attr.name.empty() || attr.name.size() > 63)
                    throw std::runtime_error("expected a contact surface name (1-63 bytes)");
            } else if (!attr.name.empty())
                throw std::runtime_error("only Parameter and SurfaceContact have a name");
            Instruction inst{};
            inst.op = spec.op;
            const bool source = spec.outputType && std::string_view(spec.outputType) != "float";
            if ((source || spec.inputType) && !connected.contains(id))
                throw std::runtime_error("unconnected " + doc.nodes.at(id).type + " #" +
                                         std::to_string(id));
            // Bind once per node. A producer with several renderers still
            // resolves its box/trajectory just once at evaluation time.
            if (source || spec.inputType) {
                regs[id] = int(result.nodes_.size());
                if (spec.inputs.size() > MaxPorts)
                    throw std::runtime_error("procedural port capacity");
                result.nodes_.push_back({spec.inputs.size(), {}});
            }
            for (size_t i = 0; i < spec.inputs.size(); ++i) {
                const auto& p = spec.inputs[i];
                auto& arg =
                    (source || spec.inputType) ? result.nodes_.back().args.at(i) : inst.args.at(i);
                arg.literal = attr.values.at(p.name);
                arg.low = p.low;
                arg.high = p.high;
                if (!(arg.literal >= p.low && arg.literal <= p.high))
                    throw std::runtime_error("out of range at node " + std::to_string(id) +
                                             " input " + p.name);
                if (auto it = edges.find({id, p.name}); it != edges.end())
                    arg.reg = regs.at(it->second);
            }
            if (!source && !spec.inputType) {
                regs[id] = int(result.code_.size());
                result.code_.push_back(inst);
            }
        }
        for (const auto& route : result.routes_) {
            result.indices_.push_back(
                {unsigned(regs.at(route.producerId)), unsigned(regs.at(route.rendererId))});
            result.domains_ |= route.Moving() ? 2u : 1u;
        }
        return result;
    }

    Results Evaluate(const Inputs& inputs) const {
        Results result;
        EvaluateDomain(inputs, 3, result);
        return result;
    }
    Results Evaluate(const Inputs& camera, const Inputs& motion) const {
        Results result;
        if (domains_ & 1u)
            EvaluateDomain(camera, 1, result);
        if (domains_ & 2u)
            EvaluateDomain(motion, 2, result);
        return result;
    }

  private:
    // World inputs are site-dependent. Evaluate the shared register file
    // once per used site, even when many producers consume the same signal.
    void EvaluateDomain(const Inputs& inputs, unsigned domain, Results& result) const {
        std::array<float, ProceduralGraph::MaxNodes> regs;
        auto get = [&](const Argument& a) {
            return a.reg < 0 ? a.literal : std::clamp(regs[a.reg], a.low, a.high);
        };
        size_t dst = 0;
        for (const auto& inst : code_) {
            const float a = get(inst.args[0]), b = get(inst.args[1]), c = get(inst.args[2]);
            float v = 0;
            switch (inst.op) {
            case Op::Parameter:
                v = a;
                break;
            case Op::Seconds:
                v = inputs.seconds;
                break;
            case Op::Weight:
                v = inputs.weight;
                break;
            case Op::WindX:
                v = inputs.wind.x;
                break;
            case Op::WindZ:
                v = inputs.wind.y;
                break;
            case Op::Temperature:
                v = inputs.temperatureC;
                break;
            case Op::Daylight:
                v = std::clamp(inputs.daylight, 0.f, 1.f);
                break;
            case Op::Rain:
                v = inputs.rain;
                break;
            case Op::Storm:
                v = inputs.storm;
                break;
            case Op::Heat:
                v = inputs.heat;
                break;
            case Op::WindSpeed:
                v = glm::length(inputs.wind);
                break;
            case Op::MotionSpeed:
                v = inputs.speed;
                break;
            case Op::Height:
                v = inputs.height;
                break;
            case Op::Add:
                v = a + b;
                break;
            case Op::Subtract:
                v = a - b;
                break;
            case Op::Multiply:
                v = a * b;
                break;
            case Op::Divide:
                v = std::abs(b) > 1e-6f ? a / b : 0.f;
                break;
            case Op::Pow:
                v = std::pow(a, b);
                break;
            case Op::Min:
                v = std::min(a, b);
                break;
            case Op::Max:
                v = std::max(a, b);
                break;
            case Op::Abs:
                v = std::abs(a);
                break;
            case Op::Sin:
                v = std::sin(a);
                break;
            case Op::Clamp:
                v = std::clamp(a, std::min(b, c), std::max(b, c));
                break;
            case Op::Lerp:
                v = a + (b - a) * c;
                break;
            case Op::Smoothstep:
                v = b == c ? float(a >= b) : glm::smoothstep(b, c, a);
                break;
            default:
                break;
            }
            regs[dst++] = std::isfinite(v) ? v : 0.f;
        }
        // Cache resolved ports for each unique endpoint in this domain.
        constexpr auto maxNodes = 2 * MaxRoutes;
        std::array<std::array<float, MaxPorts>, maxNodes> ports;
        std::bitset<maxNodes> resolved;
        auto resolve = [&](unsigned index) -> const auto& {
            if (!resolved.test(index)) {
                resolved.set(index);
                const auto& node = nodes_[index];
                for (size_t j = 0; j < node.count; ++j)
                    ports[index][j] = get(node.args[j]);
            }
            return ports[index];
        };
        for (size_t i = 0; i < routes_.size(); ++i) {
            const auto& route = routes_[i];
            if (!(domain & (route.Moving() ? 2u : 1u)))
                continue;
            const auto& p = resolve(indices_[i].source);
            const auto& r = resolve(indices_[i].sink);
            auto& out = result.outputs[i];
            if (route.Surface()) {
                out.surface.weights = glm::vec4(p[1], p[2], p[3], p[4]) * p[0];
                out.surface.channels = {p[5], p[6], p[7], 4.f};
                // Rigid meshes do not bend. Reuse this word for the
                // optional local deposit response without growing the ABI.
                out.surface.shape = {r[0], r[1], route.mesh ? r[7] : r[2], r[3]};
                // The draw takes its vertex count from geometry. Use the
                // rigid marker to carry variation without growing the layer.
                out.surface.tint = {r[4], r[5], r[6], route.mesh ? 1.f + r[8] : 0.f};
                if (route.renderer == Op::GroundCards) {
                    out.surface.tint.w = -1.f - r[8];
                    out.patchiness = r[7];
                    out.floor = r[9];
                }
                if (route.mesh) {
                    out.roadDeposit = r[9];
                    out.shoreBoost = r[11];
                }
                // The same four packed bits control sheltered sites for
                // gravel meshes and the short undergrowth on grass cards.
                if (route.renderer == Op::GpuMeshInstances) {
                    out.meadowPockets = r[12];
                    if (!route.mesh)
                        out.cardDensity = r[13];
                }
                if (route.producer == Op::TerrainScatter) {
                    // Negative selects a stable stream for this graph edge.
                    // Never derive placement from an artist's scale or tint.
                    out.siteSeed =
                        r[10] < 0.f
                            ? ((route.producerId * 0x9e3779b9u) ^ route.rendererId) & 0xffffffu
                            : uint32_t(r[10]);
                }
            } else if (route.producer == Op::BodyMotion) {
                out.field = {p[0], p[1], p[2], r[0], r[1], r[2]};
            } else {
                if (route.producer == Op::TerrainDrift)
                    out.drift = {p[11], uint32_t(p[12]), uint32_t(p[13]), uint32_t(p[14])};
                if (route.producer == Op::WaveSpray)
                    out.waves = {p[11], p[12], p[13], p[14]};
                if (route.producer == Op::SurfaceContact) {
                    out.contact = {p[0], p[1], p[2], p[3], p[11]};
                    out.box = {0, p[12], {0, p[4], 0}, p[5], p[6], p[7], p[8], p[9], p[10]};
                } else
                    out.box = {p[0], p[1], {p[2], p[3], p[4]}, p[5], p[6], p[7], p[8], p[9], p[10]};
                out.sprites = {r[0], r[1], r[2], r[3], {r[4], r[5], r[6]}};
            }
        }
    }

    struct Argument {
        int reg = -1;
        float literal = 0, low = -1e6f, high = 1e6f;
    };
    struct Instruction {
        Op op;
        std::array<Argument, 3> args;
    };
    struct Endpoint {
        size_t count;
        std::array<Argument, MaxPorts> args;
    };
    struct Indices {
        unsigned source, sink;
    };
    std::vector<Endpoint> nodes_;
    std::vector<Route> routes_;
    std::vector<Indices> indices_;
    size_t spriteCount_ = 0, fieldCount_ = 0, meshCount_ = 0, foamCount_ = 0;
    unsigned domains_ = 0;
    std::vector<Instruction> code_;
    std::map<std::string, size_t> knobs_;
};
} // namespace tour

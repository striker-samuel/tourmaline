// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Graph/procedural.h>

namespace tour {

// Compile at asset load. Evaluation needs no topology, heap, string or
// property lookup, and runs once per emitter, never per blade or sprite.
class ProceduralProgram {
  public:
    using Op = ProceduralGraph::Op;
    struct Inputs {
        float seconds = 0, weight = 1;
        glm::vec2 wind{};
        float speed = 0, height = 0;
    };
    struct Output {
        struct Box {
            float rate, radius;
            glm::vec3 velocity;
            float spread, drag, gravity, life, lifeRange, response;
        } box{};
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
    };

    Op Producer() const {
        return producer_;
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
        for (const auto& [id, l] : doc.links)
            edges[{l.to, l.input}] = l.from;
        uint32_t producer = 0, sink = 0;
        for (auto id : check.order) {
            const auto& spec = ProceduralGraph::Lookup(doc.nodes.at(id).type);
            const auto& attr = g.attrs.at(id);
            if (!(std::abs(attr.x) <= 1e6f && std::abs(attr.y) <= 1e6f) ||
                attr.values.size() != spec.inputs.size())
                throw std::runtime_error("invalid procedural attributes at node " +
                                         std::to_string(id));
            if (spec.op == Op::Parameter) {
                if (attr.name.empty() || attr.name.size() > 63 ||
                    !result.knobs_.emplace(attr.name, result.code_.size()).second)
                    throw std::runtime_error("expected a unique parameter name (1-63 bytes)");
            } else if (!attr.name.empty())
                throw std::runtime_error("only a Parameter has a name");
            Instruction inst{};
            inst.op = spec.op;
            const bool source = spec.outputType && std::string_view(spec.outputType) != "float";
            if (source) {
                if (producer)
                    throw std::runtime_error("expected one producer per graph");
                producer = id;
                result.producer_ = spec.op;
            }
            if (spec.inputType) {
                if (sink || !producer || edges[{id, "source"}] != producer)
                    throw std::runtime_error("connect one producer to one renderer");
                sink = id;
            }
            for (size_t i = 0; i < spec.inputs.size(); ++i) {
                const auto& p = spec.inputs[i];
                auto& arg = source           ? result.source_.at(i)
                            : spec.inputType ? result.renderer_.at(i)
                                             : inst.args.at(i);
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
        if (!sink)
            throw std::runtime_error("missing procedural renderer");
        return result;
    }

    Output Evaluate(const Inputs& inputs) const {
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
        Output out{};
        auto p = [&](unsigned i) { return get(source_[i]); };
        auto r = [&](unsigned i) { return get(renderer_[i]); };
        if (producer_ == Op::BodyMotion) {
            out.field = {p(0), p(1), p(2), r(0), r(1), r(2)};
        } else {
            out.box = {p(0), p(1), {p(2), p(3), p(4)}, p(5), p(6), p(7), p(8), p(9), p(10)};
            out.sprites = {r(0), r(1), r(2), r(3), {r(4), r(5), r(6)}};
        }
        return out;
    }

  private:
    struct Argument {
        int reg = -1;
        float literal = 0, low = -1e6f, high = 1e6f;
    };
    struct Instruction {
        Op op;
        std::array<Argument, 3> args;
    };
    Op producer_ = Op::CameraBox;
    std::vector<Instruction> code_;
    std::map<std::string, size_t> knobs_;
    std::array<Argument, 11> source_;
    std::array<Argument, 7> renderer_;
};
} // namespace tour

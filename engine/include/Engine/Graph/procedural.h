// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Graph/graph.h>
#include <Engine/WorldPartition/WindVolumes.h>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace tour {

// A .procedural shares a scalar DAG across typed producer/renderer links.
// Numeric ports have literal fallbacks. Links replace them, never mutate them.
struct ProceduralGraph {
    enum class Op {
        Parameter,
        Seconds,
        Weight,
        WindX,
        WindZ,
        WindSpeed,
        MotionSpeed,
        Height,
        Add,
        Subtract,
        Multiply,
        Divide,
        Pow,
        Min,
        Max,
        Abs,
        Sin,
        Clamp,
        Lerp,
        Smoothstep,
        CameraBox,
        MotionBox,
        BodyMotion,
        GpuSprites,
        LocalWind
    };
    struct Input {
        const char* name;
        float value = 0, low = -1e6f, high = 1e6f;
    };
    struct Schema {
        const char* type;
        Op op;
        const char* inputType;
        const char* outputType;
        std::vector<Input> inputs;
    };
    static const std::vector<Schema>& Schemas() {
        static const std::vector<Input> box{{"rate", 180, 0, 5000},
                                            {"radius", 20, .05f, 150},
                                            {"vx"},
                                            {"vy"},
                                            {"vz"},
                                            {"spread", .18f, 0, 3.1416f},
                                            {"drag", .04f, 0, 20},
                                            {"gravity", 0, -4, 4},
                                            {"life", 1.6f, .05f, 10},
                                            {"lifeRange", 1.2f, 0, 6},
                                            {"response", 1, 0, 4}};
        static const std::vector<Schema> s{
            {"Parameter", Op::Parameter, nullptr, "float", {{"value"}}},
            {"Time", Op::Seconds, nullptr, "float", {}},
            {"EcotopeWeight", Op::Weight, nullptr, "float", {}},
            {"WindX", Op::WindX, nullptr, "float", {}},
            {"WindZ", Op::WindZ, nullptr, "float", {}},
            {"WindSpeed", Op::WindSpeed, nullptr, "float", {}},
            {"MotionSpeed", Op::MotionSpeed, nullptr, "float", {}},
            {"GroundHeight", Op::Height, nullptr, "float", {}},
            {"Add", Op::Add, nullptr, "float", {{"a"}, {"b"}}},
            {"Subtract", Op::Subtract, nullptr, "float", {{"a"}, {"b"}}},
            {"Multiply", Op::Multiply, nullptr, "float", {{"a"}, {"b", 1}}},
            {"Divide", Op::Divide, nullptr, "float", {{"a"}, {"b", 1}}},
            {"Pow", Op::Pow, nullptr, "float", {{"base"}, {"exponent", 2}}},
            {"Min", Op::Min, nullptr, "float", {{"a"}, {"b"}}},
            {"Max", Op::Max, nullptr, "float", {{"a"}, {"b"}}},
            {"Abs", Op::Abs, nullptr, "float", {{"x"}}},
            {"Sin", Op::Sin, nullptr, "float", {{"radians"}}},
            {"Clamp", Op::Clamp, nullptr, "float", {{"x"}, {"low"}, {"high", 1}}},
            {"Lerp", Op::Lerp, nullptr, "float", {{"a"}, {"b", 1}, {"t", .5f}}},
            {"Smoothstep", Op::Smoothstep, nullptr, "float", {{"x"}, {"low"}, {"high", 1}}},
            {"CameraBox", Op::CameraBox, nullptr, "particles", box},
            {"MotionBox", Op::MotionBox, nullptr, "particles", box},
            {"BodyMotion",
             Op::BodyMotion,
             nullptr,
             "sweeps",
             {{"radiusScale", 1.65f, .1f, 6},
              {"padding", 1.4f, 0, 15},
              {"trailSeconds", .28f, 0, 2}}},
            {"GpuSprites",
             Op::GpuSprites,
             "particles",
             nullptr,
             {{"size", .05f, .001f, 2},
              {"endRatio", .58f, 0, 4},
              {"aspect", 1, 1, 32},
              {"intensity", 1000, 0, 60000},
              {"red", .52f, 0, 1},
              {"green", .62f, 0, 1},
              {"blue", .8f, 0, 1}}},
            {"LocalWind",
             Op::LocalWind,
             "sweeps",
             nullptr,
             {{"strength", .46f, 0, 2}, {"lift", .32f, 0, 2}, {"grassBend", .13f, 0, 1}}}};
        return s;
    }
    static const Schema& Lookup(std::string_view type) {
        for (const auto& s : Schemas())
            if (s.type == type)
                return s;
        throw std::runtime_error("unknown procedural node " + std::string(type));
    }

    struct Attributes {
        std::map<std::string, float> values;
        std::string name; // Parameter name for game overrides
        float x = 0, y = 0;
    };
    Document topology;
    std::map<uint32_t, Attributes> attrs;
    static constexpr unsigned MaxNodes = 128;
    static constexpr unsigned MaxId = 1000000;
    void Add(uint32_t id, const std::string& type) {
        if (!id || id > MaxId || topology.nodes.contains(id) || topology.nodes.size() >= MaxNodes)
            throw std::runtime_error("invalid, duplicate or excessive procedural node");
        const auto& s = Lookup(type);
        Node n{id, type, {}};
        if (s.inputType)
            n.ports.push_back({"source", s.inputType, PortDirection::Input, true});
        auto& a = attrs[id];
        if (s.op == Op::Parameter)
            a.name = "knob" + std::to_string(id);
        for (const auto& p : s.inputs) {
            a.values[p.name] = p.value;
            if (s.op != Op::Parameter)
                n.ports.push_back({p.name, "float", PortDirection::Input});
        }
        if (s.outputType)
            n.ports.push_back({"out", s.outputType, PortDirection::Output});
        topology.nodes.emplace(id, std::move(n));
    }
    static ProceduralGraph Read(const nlohmann::json& j) {
        if (!j.is_object() || j.size() != 3 || !j.at("version").is_number_integer() ||
            j.at("version") != 1 || !j.at("nodes").is_array() || !j.at("links").is_array() ||
            j.at("links").size() > MaxNodes * 12)
            throw std::runtime_error("invalid .procedural format or version");
        auto key = [](const nlohmann::json& v) {
            if (!v.is_number_integer() || v < 1 || v > MaxId)
                throw std::runtime_error("invalid procedural ID");
            return v.get<uint32_t>();
        };
        ProceduralGraph g;
        for (const auto& row : j.at("nodes")) {
            auto id = key(row.at("id"));
            g.Add(id, row.at("type").get<std::string>());
            auto& a = g.attrs.at(id);
            if (row.contains("name"))
                a.name = row.at("name").get<std::string>();
            if (row.contains("xy")) {
                const auto& xy = row.at("xy");
                if (!xy.is_array() || xy.size() != 2)
                    throw std::runtime_error("invalid node position");
                a.x = xy[0].get<float>();
                a.y = xy[1].get<float>();
            }
            if (row.contains("values")) {
                if (!row.at("values").is_object())
                    throw std::runtime_error("invalid procedural values");
                for (const auto& [name, v] : row.at("values").items()) {
                    if (!a.values.contains(name) || !v.is_number())
                        throw std::runtime_error("invalid procedural input " + name);
                    a.values[name] = v.get<float>();
                }
            }
            for (const auto& [name, v] : row.items())
                if (name != "id" && name != "type" && name != "xy" && name != "values" &&
                    name != "name")
                    throw std::runtime_error("unknown procedural attribute " + name);
        }
        for (const auto& row : j.at("links")) {
            // Every node has at most one output, named out.
            if (!row.is_array() || row.size() != 4)
                throw std::runtime_error("expected [link id, from, to, input]");
            auto id = key(row[0]);
            if (!g.topology.links
                     .emplace(id,
                              Link{id, key(row[1]), key(row[2]), "out", row[3].get<std::string>()})
                     .second)
                throw std::runtime_error("duplicate procedural link");
        }
        return g;
    }
    static ProceduralGraph Load(const std::filesystem::path& path) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (path.extension() != ".procedural" || !in || in.tellg() <= 0 || in.tellg() > 1048576)
            throw std::runtime_error("missing or oversized .procedural asset " + path.string());
        in.seekg(0);
        return Read(nlohmann::json::parse(in));
    }
    nlohmann::json Write() const {
        nlohmann::json j = {
            {"version", 1}, {"nodes", nlohmann::json::array()}, {"links", nlohmann::json::array()}};
        for (const auto& [id, n] : topology.nodes) {
            const auto& a = attrs.at(id);
            nlohmann::json row = {
                {"id", id}, {"type", n.type}, {"xy", {a.x, a.y}}, {"values", a.values}};
            if (!a.name.empty())
                row["name"] = a.name;
            j["nodes"].push_back(std::move(row));
        }
        for (const auto& [id, l] : topology.links)
            j["links"].push_back({id, l.from, l.to, l.input});
        return j;
    }
};
} // namespace tour

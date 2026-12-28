// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Graph/graph.h>
#include <Engine/Graph/graph_annotation.h>
#include <Engine/Graph/procedural_surface.h>
#include <Engine/WorldPartition/WindVolumes.h>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>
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
        Temperature,
        Storm,
        Heat,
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
        WaveSpray,
        SurfaceContact,
        GpuLitSprites,
        GpuLeaves,
        BodyMotion,
        GpuSprites,
        LocalWind,
        TerrainScatter,
        Shoreline,
        GpuMeshInstances,
        FoamRibbon,
        Rain,
        RiverSpray,
        TerrainDrift,
        Daylight,
        GroundCards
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
        static const auto drift = [] {
            auto inputs = box;
            // Height above local ground. A species filter anchors the same
            // producer to a resident canopy instead of an open surface.
            inputs.insert(inputs.end(),
                          {{"height", .16f, 0, 100},
                           {"speciesMask", 0, 0, 16777215},
                           {"standMin", 0, 0, 255},
                           {"standMax", 255, 0, 255}});
            return inputs;
        }();
        static const auto waves = [] {
            auto inputs = box;
            inputs.insert(inputs.end(),
                          {{"waveSpeed", 1, 0, 4},
                           {"swell", 1, 0, 4},
                           {"chop", 1, 0, 4},
                           {"whitecaps", 1, 0, 4}});
            return inputs;
        }();
        static const std::vector<Input> surface{{"density", 1, 0, 4},
                                                {"meadow", 1, 0, 1},
                                                {"heath", 1, 0, 1},
                                                {"wetland", 1, 0, 1},
                                                {"alpine", 1, 0, 1},
                                                {"suitability", 0, -1, 1},
                                                {"fertility", 0, -1, 1},
                                                {"wind", 0, -1, 1}};
        static const std::vector<Schema> s{
            {"TerrainScatter", Op::TerrainScatter, nullptr, "roots", surface},
            {"Shoreline", Op::Shoreline, nullptr, "contours", surface},
            {"GpuMeshInstances",
             Op::GpuMeshInstances,
             "roots",
             nullptr,
             {{"scale", 1, .01f, 4},
              {"width", 1, .05f, 4},
              {"bend", 1, 0, 3},
              {"ceiling", 930, -10000, 10000},
              {"red", 1, 0, 4},
              {"green", 1, 0, 4},
              {"blue", 1, 0, 4},
              {"riverBankBoost", 0, 0, 8},
              {"shapeVariation", 0, 0, 1},
              {"roadDeposit", 0, 0, 1},
              {"siteSeed", -1, -1, 16777215},
              {"shoreBoost", 0, 0, 32},
              {"meadowPockets", 0, 0, 1},
              {"cardDensity", 1, 1, 6}}},
            {"GroundCards",
             Op::GroundCards,
             "roots",
             nullptr,
             {{"length", .14f, .01f, .5f},
              {"widthRatio", .86f, .1f, 1.5f},
              {"curl", .15f, 0, .5f},
              {"ceiling", 930, -10000, 10000},
              {"red", 1, 0, 4},
              {"green", 1, 0, 4},
              {"blue", 1, 0, 4},
              {"patchiness", .7f, 0, 1},
              {"tintVariation", .35f, 0, 1},
              {"floor", 0, -10000, 10000},
              {"siteSeed", -1, -1, 16777215}}},
            {"FoamRibbon",
             Op::FoamRibbon,
             "contours",
             nullptr,
             {{"width", 18, .1f, 64},
              {"variation", .74f, 0, 1},
              {"speed", 1, 0, 5},
              {"opacity", 1, 0, 4},
              {"red", 1, 0, 4},
              {"green", 1, 0, 4},
              {"blue", 1, 0, 4}}},
            {"Parameter", Op::Parameter, nullptr, "float", {{"value"}}},
            {"Time", Op::Seconds, nullptr, "float", {}},
            {"EcotopeWeight", Op::Weight, nullptr, "float", {}},
            {"WindX", Op::WindX, nullptr, "float", {}},
            {"WindZ", Op::WindZ, nullptr, "float", {}},
            {"Temperature", Op::Temperature, nullptr, "float", {}},
            {"Storm", Op::Storm, nullptr, "float", {}},
            {"Rain", Op::Rain, nullptr, "float", {}},
            {"Daylight", Op::Daylight, nullptr, "float", {}},
            {"Heat", Op::Heat, nullptr, "float", {}},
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
            {"SurfaceContact",
             Op::SurfaceContact,
             nullptr,
             "particles",
             {{"perMeter", 1, 0, 100},
              {"minSpeed", 0, 0, 300},
              {"burst", 0, 0, 256},
              {"minImpact", 2, 0, 300},
              {"lift", 4, .1f, 60},
              {"spread", .75f, 0, 1.57f},
              {"drag", .6f, 0, 20},
              {"gravity", 1, -4, 4},
              {"life", .42f, .05f, 10},
              {"lifeRange", .3f, 0, 6},
              {"response", .2f, 0, 4},
              {"inherit", .06f, -1, 1},
              {"radius", .25f, .01f, 10}}},
            {"GpuLeaves",
             Op::GpuLeaves,
             "particles",
             nullptr,
             {{"size", .18f, .001f, 2},
              {"endRatio", .62f, 0, 4},
              {"aspect", 4, 1, 16},
              {"intensity", 1, 0, 4},
              {"red", .34f, 0, 1},
              {"green", .66f, 0, 1},
              {"blue", .07f, 0, 1}}},
            {"WaveSpray", Op::WaveSpray, nullptr, "particles", waves},
            {"RiverSpray", Op::RiverSpray, nullptr, "particles", box},
            {"TerrainDrift", Op::TerrainDrift, nullptr, "particles", drift},
            {"CameraBox", Op::CameraBox, nullptr, "particles", box},
            {"MotionBox", Op::MotionBox, nullptr, "particles", box},
            {"BodyMotion",
             Op::BodyMotion,
             nullptr,
             "sweeps",
             {{"radiusScale", 1.65f, .1f, 6},
              {"padding", 1.4f, 0, 15},
              {"trailSeconds", .28f, 0, 2}}},
            {"GpuLitSprites",
             Op::GpuLitSprites,
             "particles",
             nullptr,
             {{"size", .05f, .001f, 2},
              {"endRatio", .58f, 0, 4},
              {"aspect", 1, 1, 32},
              {"intensity", 1, 0, 4},
              {"red", .52f, 0, 1},
              {"green", .62f, 0, 1},
              {"blue", .8f, 0, 1}}},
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

    struct MeshData {
        std::vector<std::array<float, 3>> positions;
        std::vector<unsigned> indices;
        int terrainMaterial = -1;
        std::shared_ptr<const SurfaceMesh> Compile() const {
            if (positions.size() < 3 || positions.size() > SurfaceMesh::MaxVertices ||
                indices.empty() || indices.size() > SurfaceMesh::MaxVertices || indices.size() % 3)
                throw std::runtime_error("expected a detail mesh of 1-32 triangles");
            if (terrainMaterial < -1 || terrainMaterial > 3)
                throw std::runtime_error("detail mesh terrain material outside palette");
            auto mesh = std::make_shared<SurfaceMesh>();
            mesh->terrainMaterial = terrainMaterial;
            const auto point = [&](size_t i) {
                if (indices[i] >= positions.size())
                    throw std::runtime_error("mesh index outside vertex table");
                const auto& p = positions[indices[i]];
                if (!(std::abs(p[0]) <= 1 && std::abs(p[1]) <= 1 && std::abs(p[2]) <= 1))
                    throw std::runtime_error("detail mesh positions must be in [-1,1] metres");
                return glm::vec3(p[0], p[1], p[2]);
            };
            mesh->vertices.reserve(indices.size());
            std::array<glm::vec3, SurfaceMesh::MaxVertices / 3> faceNormals{};
            for (size_t i = 0; i < indices.size(); i += 3) {
                const auto a = point(i), b = point(i + 1), c = point(i + 2);
                const auto n = glm::cross(b - a, c - a);
                if (glm::dot(n, n) < 1.e-14f)
                    throw std::runtime_error("degenerate mesh triangle");
                faceNormals[i / 3] = glm::normalize(n);
                for (auto v : {a, b, c})
                    mesh->vertices.push_back({glm::vec4(v, 1), glm::vec4(faceNormals[i / 3], 0)});
            }
            if (terrainMaterial >= 0) {
                // Fit normals once, before the layer is instanced. Across
                // a shared index, blend shallow bends on the stone while
                // preserving fractures and intentionally split vertices.
                for (size_t i = 0; i < indices.size(); ++i) {
                    const auto face = faceNormals[i / 3];
                    glm::vec3 sum(0.f);
                    for (size_t j = 0; j < indices.size(); ++j) {
                        if (indices[i] != indices[j])
                            continue;
                        const auto other = faceNormals[j / 3];
                        const float weight = glm::dot(face, other) - .5f;
                        if (weight > 0.f)
                            sum += weight * other;
                    }
                    mesh->vertices[i].normal = glm::vec4(glm::normalize(sum), 0.f);
                }
            }
            return mesh;
        }
    };
    struct Attributes {
        std::map<std::string, float> values;
        std::string name;             // Parameter name for game overrides
        std::optional<MeshData> mesh; // absent selects the wind-responsive tuft
        float x = 0, y = 0;
    };
    Document topology;
    std::vector<GraphAnnotation> annotations;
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
        if (!j.is_object() || j.size() != (j.contains("annotations") ? 4u : 3u) ||
            !j.at("version").is_number_integer() || j.at("version") != 1 ||
            !j.at("nodes").is_array() || !j.at("links").is_array() ||
            j.at("links").size() > MaxNodes * 12)
            throw std::runtime_error("invalid .procedural format or version");
        auto key = [](const nlohmann::json& v) {
            if (!v.is_number_integer() || v < 1 || v > MaxId)
                throw std::runtime_error("invalid procedural ID");
            return v.get<uint32_t>();
        };
        ProceduralGraph g;
        if (j.contains("annotations"))
            g.annotations = ReadAnnotations(j.at("annotations"));
        for (const auto& row : j.at("nodes")) {
            auto id = key(row.at("id"));
            g.Add(id, row.at("type").get<std::string>());
            auto& a = g.attrs.at(id);
            if (row.contains("mesh")) {
                const auto& data = row.at("mesh");
                if (!data.is_object() ||
                    data.size() != (data.contains("terrainMaterial") ? 3u : 2u) ||
                    !data.at("indices").is_array() || !data.at("positions").is_array())
                    throw std::runtime_error("expected mesh positions and indices");
                auto& mesh = a.mesh.emplace(MeshData{});
                if (data.contains("terrainMaterial")) {
                    const auto& layer = data.at("terrainMaterial");
                    if (!layer.is_number_integer() || layer < 0 || layer > 3)
                        throw std::runtime_error("expected terrain material index 0..3");
                    mesh.terrainMaterial = layer.get<int>();
                }
                for (const auto& p : data.at("positions")) {
                    if (!p.is_array() || p.size() != 3)
                        throw std::runtime_error("expected mesh xyz");
                    mesh.positions.push_back(p.get<std::array<float, 3>>());
                }
                for (const auto& i : data.at("indices")) {
                    if (!i.is_number_integer() || i < 0 || i >= mesh.positions.size())
                        throw std::runtime_error("invalid mesh index");
                    mesh.indices.push_back(i.get<unsigned>());
                }
            }
            if (row.contains("name"))
                a.name = row.at("name").get<std::string>();
            if (row.contains("xy")) {
                const auto& xy = row.at("xy");
                if (!xy.is_array() || xy.size() != 2)
                    throw std::runtime_error("invalid node position");
                a.x = xy[0].get<float>();
                a.y = xy[1].get<float>();
                if (!(std::abs(a.x) <= 1e6f && std::abs(a.y) <= 1e6f))
                    throw std::runtime_error("invalid node position");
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
                    name != "mesh" && name != "name")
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
        if (!annotations.empty())
            j["annotations"] = annotations;
        for (const auto& [id, n] : topology.nodes) {
            const auto& a = attrs.at(id);
            nlohmann::json row = {
                {"id", id}, {"type", n.type}, {"xy", {a.x, a.y}}, {"values", a.values}};
            if (a.mesh)
                row["mesh"] = {{"positions", a.mesh->positions}, {"indices", a.mesh->indices}};
            if (a.mesh && a.mesh->terrainMaterial >= 0)
                row["mesh"]["terrainMaterial"] = a.mesh->terrainMaterial;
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

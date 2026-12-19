// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Graph/procedural_program.h>
#include <Engine/Placement/placement_ir.h>
#include <Engine/WorldPartition/WorldPalette.h>
#include <array>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>

namespace app::bistro {

// Game code publishes the current motion samples once after simulation.
// The procedural consumer owns all visual policy, including fields and sprites.
struct MotionSamples {
    struct Body {
        glm::vec3 center, velocity;
        float radius;
    };
    std::array<Body, tour::WindVolumes::Capacity> bodies{};
    unsigned count = 0;
};

// Resolve map-local names once. Lowland slots use the existing packed
// terrain weights. The alpine overlay uses the snow material's height band.
struct MapEcotopes {
    using Palette = tour::worldchannels::WorldPalette;
    enum Slot : unsigned { Meadow, Heath, Wetland, Alpine, Count };
    using Program = tour::ProceduralProgram;
    struct Emitter {
        Slot slot;
        Program program;
    };
    static constexpr unsigned MaxEmitters = 8;
    std::vector<Emitter> emitters;
    std::optional<Program> motionField;
    struct Habitat {
        std::string atmosphere;
        float shellDensity = 1.f;
    };
    std::array<Habitat, Count> habitats{};
    std::map<std::string, Slot> names;
    float snowLine = 0;
    Palette materials{};
    uint32_t overrides = 0;

    static MapEcotopes Read(const nlohmann::json& map,
                            const std::filesystem::path& directory = {}) {
        MapEcotopes result;
        if (!map.contains("version") || !map["version"].is_number_integer() || map["version"] != 2)
            throw std::runtime_error("expected a version 2 ecotope map, regenerate the map");
        if (!map.contains("ecotopes") || !map["ecotopes"].is_object() || map["ecotopes"].empty() ||
            !map.contains("assetPalettes") || !map["assetPalettes"].is_object())
            throw std::runtime_error("expected map ecotopes and assetPalettes");
        const auto& palettes = map["assetPalettes"];
        const auto number = [](const nlohmann::json& v, float low, float high) {
            if (v.is_number()) {
                const float f = v.get<float>();
                if (f >= low && f <= high)
                    return f;
            }
            throw std::runtime_error("invalid ecotope parameter");
        };
        auto load = [&](const nlohmann::json& files, Slot slot) {
            if (!files.is_array())
                throw std::runtime_error("expected procedurals array");
            for (const auto& item : files) {
                const auto filename = item.get<std::string>();
                const std::filesystem::path file(filename);
                if (file.has_parent_path() || file.has_root_name() ||
                    file.extension() != ".procedural" ||
                    filename.find_first_of("/\\:") != std::string::npos ||
                    filename.find('\0') != std::string::npos)
                    throw std::runtime_error("expected sibling .procedural filename");
                auto program = Program::Compile(tour::ProceduralGraph::Load(directory / file));
                if (program.Producer() == Program::Op::BodyMotion) {
                    if (slot != Count || result.motionField)
                        throw std::runtime_error("only one world BodyMotion field is supported");
                    result.motionField = std::move(program);
                } else {
                    if (result.emitters.size() >= MaxEmitters)
                        throw std::runtime_error("procedural sprite emitter budget exceeded");
                    result.emitters.push_back({slot, std::move(program)});
                }
            }
        };
        if (map.contains("procedurals"))
            load(map.at("procedurals"), Count);
        std::array<bool, Count> seen{};
        for (const auto& [name, def] : map["ecotopes"].items()) {
            if (name.empty() || !def.is_object() || !def.contains("mask") ||
                !def.contains("assets") || !def["mask"].is_string() || !def["assets"].is_string())
                throw std::runtime_error("expected ecotope mask and asset palette");
            const auto mask = def["mask"].get<std::string>();
            const auto assets = def["assets"].get<std::string>();
            const auto key = std::find(Palette::keys.begin(), Palette::keys.end(), mask);
            if ((key == Palette::keys.end() && mask != "snow") || !palettes.contains(assets) ||
                !palettes[assets].is_object())
                throw std::runtime_error("unknown mask or asset palette for " + name);
            const auto slot = mask == "snow" ? Alpine : Slot(key - Palette::keys.begin());
            if (seen[slot])
                throw std::runtime_error("duplicate ecotope mask " + mask);
            seen[slot] = true;
            result.names.emplace(name, slot);
            auto& h = result.habitats[slot];
            h.atmosphere = def.value("atmosphere", name);
            if (h.atmosphere.empty())
                throw std::runtime_error("empty atmosphere for " + name);
            if (def.contains("placementDensity"))
                h.shellDensity = number(def["placementDensity"], 0, 1);
            for (const auto& [field, value] : def.items())
                if (field != "assets" && field != "mask" && field != "atmosphere" &&
                    field != "placementDensity")
                    throw std::runtime_error("unknown ecotope property " + field);
            for (const auto& [field, value] : palettes[assets].items()) {
                if (field == "snowLine" && slot == Alpine) {
                    result.snowLine = number(value, 1.f, 1e5f);
                } else if (field == "materials" && slot != Alpine && value.is_object()) {
                    for (const auto& [bank, row] : value.items())
                        if (!row.is_string() ||
                            !tour::worldchannels::ParsePaletteRow(result.materials,
                                                                  result.overrides,
                                                                  bank + "." + mask,
                                                                  row.get<std::string>()))
                            throw std::runtime_error("invalid ecotope material " + bank);
                } else if (field == "procedurals") {
                    load(value, slot);
                } else
                    throw std::runtime_error("invalid asset palette entry " + field);
            }
            if (slot == Alpine && !result.snowLine)
                throw std::runtime_error("the alpine material needs a snowLine");
        }
        return result;
    }

    void ApplyMaterials(Palette& target) const {
        for (unsigned bank = 0; bank < Palette::banks.size(); ++bank) {
            for (unsigned k = 0; k < Palette::keys.size(); ++k) {
                const auto b = tour::worldchannels::PaletteBank(bank);
                const auto i = Palette::Index(b, tour::worldchannels::PaletteKey(k));
                if (overrides & (1u << i)) {
                    target.words[i] = materials.words[i];
                    target.Enable(b);
                }
            }
        }
    }

    std::array<float, Count> Weights(glm::vec4 paint, float groundY) const {
        const float alpine =
            snowLine > 0 ? glm::smoothstep(snowLine - 240, snowLine + 380, groundY) : 0;
        const auto w = Palette::Weights(paint.r, paint.b) * (1.f - alpine);
        const float valid = glm::clamp(paint.a, 0.f, 1.f);
        return {valid * w.x, valid * w.y, valid * w.z, valid * alpine};
    }

    // Compile the placement mask once, upstream of spacing and shadow
    // binning. G is still the cooked building suitability channel.
    void ApplyPlacement(tour::PlacementProgram& program) const {
        using Op = tour::FieldOp;
        auto push = [&](tour::FieldInstr op) {
            program.instrs.push_back(op);
            return uint32_t(program.instrs.size() - 1);
        };
        const float meadow = habitats[Meadow].shellDensity;
        const float heath = habitats[Heath].shellDensity;
        const float wet = habitats[Wetland].shellDensity;
        if (meadow == 1 && heath == 1 && wet == 1 && habitats[Alpine].shellDensity == 1)
            return;

        auto density = push(tour::OpConst(meadow));
        if (heath != meadow || wet != meadow) {
            // Same normalization as WorldPalette::Weights for overlapping paint.
            const auto r = push({.op = Op::EcotopeMask, .params = {0.f}});
            const auto b = push({.op = Op::EcotopeMask, .params = {2.f}});
            const auto sum = push(tour::OpAdd(r, b));
            const auto one = push(tour::OpConst(1.f));
            const auto total = push({.op = Op::Max, .a = sum, .b = one});
            const auto inv = push({.op = Op::Power, .a = total, .params = {-1.f}});
            auto mix = [&](uint32_t weight, float delta) {
                if (delta != 0) {
                    const auto scaled = push(tour::OpMul(weight, inv));
                    const auto amount = push(tour::OpConst(delta));
                    const auto change = push(tour::OpMul(scaled, amount));
                    density = push(tour::OpAdd(density, change));
                }
            };
            mix(r, heath - meadow);
            mix(b, wet - meadow);
        }
        if (snowLine > 0) {
            const auto y = push({.op = Op::PosY});
            const auto snow =
                push({.op = Op::Smoothstep, .a = y, .params = {snowLine - 240, snowLine + 380}});
            const auto dry = push({.op = Op::Invert, .a = snow});
            density = push(tour::OpMul(density, dry));
            if (habitats[Alpine].shellDensity > 0) {
                const auto rate = push(tour::OpConst(habitats[Alpine].shellDensity));
                const auto alpine = push(tour::OpMul(snow, rate));
                density = push(tour::OpAdd(density, alpine));
            }
        }
        program.acceptIndex = push(tour::OpMul(program.acceptIndex, density));
    }
};

} // namespace app::bistro

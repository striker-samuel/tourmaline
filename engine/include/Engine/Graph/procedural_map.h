// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "../../../shaders/terrain_snow.hlsli"
#include <Engine/Graph/procedural_program.h>
#include <Engine/WorldPartition/WindChannel.h>
#include <Engine/WorldPartition/WorldPalette.h>
#include <array>
#include <bit>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <stdexcept>

namespace tour {
// Named habitats may share a mask. Slot numbers are packed shader inputs,
// never positions in the world's authored ecotope table.
struct MapEcotopes {
    using Palette = tour::worldchannels::WorldPalette;
    using Slot = unsigned;
    static constexpr Slot Altitude = unsigned(Palette::keys.size());
    static constexpr Slot Count = Altitude + 1;
    using Program = tour::ProceduralProgram;
    struct Binding {
        Slot slot;
        Program program;
        std::string guid;
    };
    std::vector<Binding> procedurals;
    size_t spriteCount = 0, fieldCount = 0, meshCount = 0, foamCount = 0;
    struct Habitat {
        std::string atmosphere;
        float shellDensity = 1.f;
    };
    std::map<std::string, Habitat> habitats;
    std::map<std::string, Slot> names;
    float altitudeLine = 0;
    // Height-derived overlay, separate from the three painted lowland rows.
    std::optional<uint32_t> alpineWater, alpineShallows;
    Palette materials{};
    uint32_t overrides = 0;

    static MapEcotopes Read(const nlohmann::json& map,
                            const std::function<ProceduralGraph(const std::string&)>& resolve = {},
                            bool loadPrograms = true) {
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
                if (!loadPrograms)
                    continue;
                const auto guid = item.get<std::string>();
                if (!resolve || guid.size() != 32 ||
                    guid.find_first_not_of("0123456789abcdef") != std::string::npos)
                    throw std::runtime_error("expected a registered procedural asset GUID");
                auto program = Program::Compile(resolve(guid));
                result.spriteCount += program.SpriteCount();
                result.fieldCount += program.FieldCount();
                result.meshCount += program.MeshCount();
                result.foamCount += program.FoamCount();
                if (result.spriteCount > Program::MaxSprites ||
                    result.fieldCount > Program::MaxFields ||
                    result.meshCount > Program::MaxMeshes || result.foamCount > Program::MaxFoam)
                    throw std::runtime_error(
                        "map exceeds the sprite, wind, mesh or foam budget at " + guid);
                result.procedurals.push_back({slot, std::move(program), guid});
            }
        };
        if (map.contains("procedurals"))
            load(map.at("procedurals"), Count);
        // Shared assets must compile only once per mask, even with several names.
        std::array<std::set<std::string>, Count> compiled;
        for (const auto& [name, def] : map["ecotopes"].items()) {
            if (name.empty() || !def.is_object() || !def.contains("mask") ||
                !def.contains("assets") || !def["mask"].is_string() || !def["assets"].is_string())
                throw std::runtime_error("expected ecotope mask and asset palette");
            const auto mask = def["mask"].get<std::string>();
            const auto assets = def["assets"].get<std::string>();
            const bool altitude = mask == "altitude";
            const Slot slot = altitude ? Altitude : Palette::Channel(mask);
            if ((!altitude && slot == Altitude) || !palettes.contains(assets) ||
                !palettes[assets].is_object())
                throw std::runtime_error("unknown mask or asset palette for " + name);
            result.names.emplace(name, slot);
            auto& h = result.habitats[name];
            h.atmosphere = def.value("atmosphere", name);
            if (h.atmosphere.empty())
                throw std::runtime_error("empty atmosphere for " + name);
            if (def.contains("placementDensity"))
                h.shellDensity = number(def["placementDensity"], 0, 1);
            for (const auto& [field, value] : def.items())
                if (field != "assets" && field != "mask" && field != "atmosphere" &&
                    field != "placementDensity")
                    throw std::runtime_error("unknown ecotope property " + field);
            if (!compiled[slot].insert(assets).second)
                continue;
            for (const auto& [field, value] : palettes[assets].items()) {
                if (field == "altitudeLine" && altitude) {
                    const float line = number(value, 1.f, 1e5f);
                    if (result.altitudeLine && result.altitudeLine != line)
                        throw std::runtime_error("conflicting altitude thresholds");
                    result.altitudeLine = line;
                } else if (field == "materials" && altitude && value.is_object()) {
                    using namespace tour::worldchannels;
                    for (const auto& [bank, row] : value.items()) {
                        const bool deep = bank == "water";
                        const auto b = deep ? PaletteBank::Water : PaletteBank::Shallows;
                        glm::vec4 v;
                        uint32_t packed;
                        if ((!deep && bank != "shallows") || !row.is_string() ||
                            !ParsePaletteValue(b, row.get<std::string>(), v) ||
                            !Palette::Pack(b, v, packed))
                            throw std::runtime_error("invalid alpine water material " + bank);
                        auto& target = deep ? result.alpineWater : result.alpineShallows;
                        if (target && *target != packed)
                            throw std::runtime_error("conflicting altitude material " + bank);
                        target = packed;
                    }
                } else if (field == "materials" && !altitude && value.is_object()) {
                    for (const auto& [bank, row] : value.items()) {
                        auto input = result.materials;
                        uint32_t bit = 0;
                        if (!row.is_string() ||
                            !tour::worldchannels::ParsePaletteRow(
                                input, bit, bank + "." + mask, row.get<std::string>()))
                            throw std::runtime_error("invalid ecotope material " + bank);
                        const auto i = std::countr_zero(bit);
                        if ((result.overrides & bit) && result.materials.words[i] != input.words[i])
                            throw std::runtime_error("conflicting material on shared mask " + mask);
                        result.materials = input;
                        result.overrides |= bit;
                    }
                } else if (field == "procedurals") {
                    load(value, slot);
                } else if (field == "effectPalette" && value.is_string() && value != "") {
                    // The world resolves shared and tile-local effect palettes together.
                    continue;
                } else
                    throw std::runtime_error("invalid asset palette entry " + field);
            }
        }
        if (!compiled[Altitude].empty() && !result.altitudeLine)
            throw std::runtime_error("altitude mask needs an altitudeLine");
        return result;
    }

    void ApplyMaterials(Palette& target) const {
        for (unsigned bank = 0; bank < Palette::banks.size(); ++bank) {
            // An authored world bank overrides the shared effect defaults as a
            // unit. Check before applying keys, which enable the bank themselves.
            const auto b = tour::worldchannels::PaletteBank(bank);
            if (target.Enabled(b))
                continue;
            for (unsigned k = 0; k < Palette::keys.size(); ++k) {
                const auto i = Palette::Index(b, tour::worldchannels::PaletteKey(k));
                if (overrides & (1u << i)) {
                    target.words[i] = materials.words[i];
                    target.Enable(b);
                }
            }
        }
    }

    std::array<float, Count> Weights(glm::vec4 paint, float groundY) const {
        const float alpine = snow::AlpineWeight(altitudeLine, groundY);
        const auto w = Palette::Weights(paint.r, paint.b) * (1.f - alpine);
        const float valid = glm::clamp(paint.a, 0.f, 1.f);
        return {valid * w.x, valid * w.y, valid * w.z, valid * alpine};
    }
};

inline std::optional<worldchannels::WindMap> ReadMapWind(const nlohmann::json& map) {
    std::optional<worldchannels::WindMap> result;
    if (map.contains("wind")) {
        using tour::worldchannels::Resolution;
        const auto& config = map.at("wind");
        auto& wind = result.emplace();
        if (!config.is_object() || !config.contains("grid"))
            throw std::runtime_error("expected wind.grid");
        for (const auto& [key, value] : config.items()) {
            if (key == "grid")
                continue;
            if (key == "gust" && value.is_number()) {
                wind.gust = value.get<float>();
            } else if (key == "resolution" && value.is_string()) {
                if (value == "full")
                    wind.resolution = Resolution::Full;
                else if (value == "half")
                    wind.resolution = Resolution::Half;
                else if (value == "quarter")
                    wind.resolution = Resolution::Quarter;
                else if (value != "inherit")
                    throw std::runtime_error("invalid wind resolution");
            } else {
                throw std::runtime_error("invalid wind setting " + key);
            }
        }
        const auto& grid = config.at("grid");
        if (!grid.is_array() || grid.size() < 2 || grid.size() > 256)
            throw std::runtime_error("expected a wind grid with 2 to 256 rows");
        wind.side = uint32_t(grid.size());
        for (const auto& row : grid) {
            if (!row.is_array() || row.size() != wind.side)
                throw std::runtime_error("wind grid must be square");
            for (const auto& pair : row) {
                if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number() ||
                    !pair[1].is_number() || !wind.Add(pair[0].get<float>(), pair[1].get<float>()))
                    throw std::runtime_error(
                        "expected wind [heading in degrees, speed in 0..32 m/s]");
            }
        }
        if (!wind.Valid())
            throw std::runtime_error("wind gust must be between zero and one");
    }
    return result;
}
} // namespace tour

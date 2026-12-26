// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Graph/procedural_frame.h>
#include <Engine/Graph/procedural_map.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace tour {

// A palette references camera-local sprite programs by asset identity. Field,
// surface, contact and motion routes remain resident in the world graph.
// Names and GUIDs are resolved only when reading the world.
struct EffectPalettes {
    using Habitat = MapEcotopes::Slot;
    using Program = ProceduralProgram;
    using Weights = std::array<float, MapEcotopes::Count>;
    using Tile = std::pair<int32_t, int32_t>;
    struct Asset {
        std::string guid;
        Program program;
    };
    struct Entry {
        uint32_t asset;
        int priority;
    };
    struct Site {
        uint32_t palette;
        Habitat habitat;
    };
    std::vector<Asset> assets;
    std::vector<std::vector<Entry>> lists;
    std::vector<Site> global;
    std::map<Tile, Site> tiles;
    float tileSize = float(tour::limits::WorldRootCellSizeMeters);
    float blend = 16.f;

    static EffectPalettes Read(const nlohmann::json& map,
                               const MapEcotopes& ecotopes,
                               const std::function<ProceduralGraph(const std::string&)>& resolve) {
        EffectPalettes result;
        const auto definitions = map.find("effectPalettes");
        if (definitions != map.end() && !definitions->is_object())
            throw std::runtime_error("expected named effectPalettes");
        std::map<std::string, uint32_t> programs, lists;
        const auto readPalette = [&](const nlohmann::json& name) -> uint32_t {
            if (!name.is_string() || name == "" || definitions == map.end() ||
                !definitions->contains(name.get_ref<const std::string&>()))
                throw std::runtime_error("unknown effect palette " + name.dump());
            const auto key = name.get<std::string>();
            const auto [it, fresh] = lists.emplace(key, uint32_t(result.lists.size()));
            if (!fresh)
                return it->second;
            auto& list = result.lists.emplace_back();
            const auto& members = definitions->at(key);
            if (!members.is_array())
                throw std::runtime_error("expected effect array in " + key);
            for (const auto& member : members) {
                int priority = 0;
                if (member.is_object()) {
                    if (!member.contains("guid") || !member.contains("priority") ||
                        member.size() != 2 || !member["priority"].is_number_integer() ||
                        member["priority"] < -32768 || member["priority"] > 32767)
                        throw std::runtime_error("expected effect guid and signed priority in " +
                                                 key);
                    priority = member.at("priority").get<int>();
                }
                const auto guid =
                    (member.is_object() ? member.at("guid") : member).get<std::string>();
                if (!resolve || guid.size() != 32 ||
                    guid.find_first_not_of("0123456789abcdef") != std::string::npos)
                    throw std::runtime_error("expected a registered effect GUID in " + key);
                const auto [id, first] = programs.emplace(guid, uint32_t(result.assets.size()));
                if (first) {
                    auto program = Program::Compile(resolve(guid));
                    for (const auto& route : program.Routes()) {
                        if (route.Surface() || route.Moving() ||
                            route.producer == Program::Op::SurfaceContact ||
                            route.producer == Program::Op::WaveSpray ||
                            route.producer == Program::Op::RiverSpray)
                            throw std::runtime_error("effect palette requires ambient sprites at " +
                                                     guid);
                    }
                    if (program.SpriteCount() + ecotopes.spriteCount > Program::MaxSprites)
                        throw std::runtime_error("no room for effect after resident graphs at " +
                                                 guid);
                    result.assets.push_back({guid, std::move(program)});
                }
                list.push_back({id->second, priority});
            }
            std::sort(list.begin(), list.end(), [](auto a, auto b) { return a.asset < b.asset; });
            for (size_t i = 1; i < list.size(); ++i)
                if (list[i - 1].asset == list[i].asset)
                    throw std::runtime_error("duplicate effect in " + key);
            return it->second;
        };

        if (map.contains("effectPalette"))
            result.global.push_back({readPalette(map.at("effectPalette")), MapEcotopes::Count});
        std::array<std::optional<uint32_t>, MapEcotopes::Count> byMask{};
        for (const auto& [name, slot] : ecotopes.names) {
            const auto& key = map.at("ecotopes").at(name).at("assets");
            const auto& palette = map.at("assetPalettes").at(key.get<std::string>());
            if (palette.contains("effectPalette")) {
                const auto id = readPalette(palette.at("effectPalette"));
                if (byMask[slot] && *byMask[slot] != id)
                    throw std::runtime_error("conflicting effect palettes on shared mask");
                if (!byMask[slot])
                    result.global.push_back({id, slot});
                byMask[slot] = id;
            }
        }
        if (!map.contains("effectTiles"))
            return result;
        const auto& config = map.at("effectTiles");
        if (!config.is_object() || !config.contains("tiles") || !config.at("tiles").is_array())
            throw std::runtime_error("expected effectTiles.tiles");
        result.tileSize = config.value("size", result.tileSize);
        result.blend = config.value("blend", std::min(result.blend, .25f * result.tileSize));
        if (!(result.tileSize >= 1 && result.tileSize <= limits::MaxTerrainWorldSizeMeters &&
              result.blend >= 0 && result.blend <= .5f * result.tileSize))
            throw std::runtime_error("invalid effect tile size or blend");
        auto coordinate = [](const nlohmann::json& value) {
            if (!value.is_number_integer() || value < INT32_MIN || value > INT32_MAX)
                throw std::runtime_error("invalid effect tile coordinate");
            return value.get<int32_t>();
        };
        for (const auto& row : config.at("tiles")) {
            Tile tile{coordinate(row.at("x")), coordinate(row.at("z"))};
            Habitat slot = MapEcotopes::Count;
            if (row.contains("ecotope")) {
                auto i = ecotopes.names.find(row.at("ecotope").get<std::string>());
                if (i == ecotopes.names.end())
                    throw std::runtime_error("unknown effect tile ecotope");
                slot = i->second;
            }
            Site site{readPalette(row.at("palette")), slot};
            if (!result.tiles.emplace(tile, site).second)
                throw std::runtime_error("duplicate effect tile coordinate");
        }
        return result;
    }

    // A view consults only the world, participating habitats and up to four
    // touching tiles. Merge their sorted rows by asset so a shared graph
    // never emits twice at a boundary. No full-library scan or allocation.
    template <class Visit> void ForEach(glm::vec2 p, const Weights& weights, Visit&& visit) const {
        struct Cursor {
            std::span<const Entry> entries;
            Habitat habitat;
            float weight;
        };
        std::array<Cursor, 1 + MapEcotopes::Count + 4> cursors;
        unsigned active = 0;
        auto add = [&](Site site, float influence) {
            if (site.habitat != MapEcotopes::Count)
                influence *= weights[site.habitat];
            if (influence > 0 && !lists[site.palette].empty())
                cursors[active++] = {lists[site.palette], site.habitat, influence};
        };
        for (auto site : global)
            add(site, 1.f);
        if (!tiles.empty()) {
            const glm::vec2 cell = glm::floor(p / tileSize);
            if (glm::all(glm::lessThan(glm::abs(cell), glm::vec2(2147483520.f)))) {
                const glm::vec2 delta = p - (cell + .5f) * tileSize;
                const glm::ivec2 step{delta.x < 0 ? -1 : 1, delta.y < 0 ? -1 : 1};
                const glm::vec2 edge = .5f * tileSize - glm::abs(delta);
                const glm::vec2 w =
                    blend > 0 ? 1.f - glm::smoothstep(glm::vec2(-blend), glm::vec2(blend), edge)
                              : glm::vec2(0);
                for (int i = 0; i < 4; ++i) {
                    const float weight = ((i & 1) ? w.x : 1 - w.x) * ((i & 2) ? w.y : 1 - w.y);
                    if (weight <= 0)
                        continue;
                    Tile key{int(cell.x) + ((i & 1) ? step.x : 0),
                             int(cell.y) + ((i & 2) ? step.y : 0)};
                    if (auto t = tiles.find(key); t != tiles.end())
                        add(t->second, weight);
                }
            }
        }
        while (active) {
            uint32_t asset = UINT32_MAX;
            for (unsigned i = 0; i < active; ++i)
                asset = std::min(asset, cursors[i].entries.front().asset);
            float weight = 0;
            int priority = INT32_MIN;
            Habitat slot = MapEcotopes::Count;
            for (unsigned i = active; i-- > 0;) {
                auto& c = cursors[i];
                const auto e = c.entries.front();
                if (e.asset != asset)
                    continue;
                priority = std::max(priority, e.priority);
                slot = weight == 0 || slot == c.habitat ? c.habitat : MapEcotopes::Count;
                weight += c.weight;
                c.entries = c.entries.subspan(1);
                if (c.entries.empty())
                    c = cursors[--active];
            }
            visit(asset, std::min(1.f, weight), priority, slot);
        }
    }
};

// View-local. Active routes retain their row even as their palette
// weights cross. A departing effect stops spawning and keeps its row
// until its last particle expires, subject to pressure from new arrivals.
class EffectEmitters {
    static constexpr size_t Capacity = ProceduralProgram::MaxSprites;
    struct Slot {
        smvk::ParticleEmitterGpu emitter;
        float remaining = 0;
        uint32_t asset = UINT32_MAX;
        uint32_t route = 0;
    };
    std::array<Slot, Capacity> slots_{};
    uint32_t generation_ = 0;

  public:
    void Append(const EffectPalettes& library,
                const EffectPalettes::Weights& weights,
                ProceduralFrame::Site camera,
                float dt,
                ProceduralFrame& frame) {
        const size_t base = frame.spriteCount;
        const size_t budget = Capacity - base;
        if (!budget || library.assets.empty())
            return;
        struct Pick {
            uint32_t asset;
            float weight;
            int priority;
            MapEcotopes::Slot habitat;
        };
        std::array<Pick, Capacity> picks;
        size_t used = 0;
        const auto better = [](Pick a, Pick b) {
            if (a.priority != b.priority)
                return a.priority > b.priority;
            if (a.weight != b.weight)
                return a.weight > b.weight;
            return a.asset < b.asset;
        };
        library.ForEach({camera.center.x, camera.center.z},
                        weights,
                        [&](uint32_t id, float weight, int priority, MapEcotopes::Slot slot) {
                            Pick next{id, weight, priority, slot};
                            if (used == budget && !better(next, picks[used - 1]))
                                return;
                            size_t i = std::min(used, budget - 1);
                            while (i && better(next, picks[i - 1])) {
                                picks[i] = picks[i - 1];
                                --i;
                            }
                            picks[i] = next;
                            used = std::min(used + 1, budget);
                        });

        std::array<uint32_t, Capacity> asset{}, route{};
        for (size_t i = 0; i < used; ++i) {
            const auto& pick = picks[i];
            const auto& program = library.assets[pick.asset].program;
            const size_t start = frame.spriteCount;
            camera.inputs.weight = pick.weight;
            if (!frame.Append(program, camera, {}, {}, pick.habitat))
                continue; // admit whole graphs in priority order
            for (size_t j = start; j < frame.spriteCount; ++j) {
                asset[j] = pick.asset;
                route[j] = uint32_t(j - start);
            }
        }
        const size_t end = frame.spriteCount;
        std::array<size_t, Capacity> physical{};
        std::bitset<Capacity> taken, bound;
        auto bind = [&](size_t i, size_t j, bool fresh) {
            auto& target = slots_[j];
            auto& row = frame.sprites[i];
            if (fresh) {
                target = {};
                target.asset = asset[i];
                target.route = route[i];
                generation_ = generation_ % 0x00ffffffu + 1;
                target.emitter.tail.x = -float(generation_);
            }
            row.tail.x = target.emitter.tail.x;
            physical[i] = j;
            const auto seed = uint32_t(6101 + j);
            row.size.w = row.life.w == smvk::kParticleShape_TerrainDrift
                             ? float(seed * 8 + (uint32_t(row.size.w) & 7u))
                             : float(seed);
            target.emitter = row;
            if (row.life.z > 0)
                target.remaining = std::max(target.remaining, row.life.y);
            taken.set(j);
            bound.set(i);
        };
        for (size_t j = base; j < Capacity; ++j) {
            auto& s = slots_[j];
            s.remaining = std::max(0.f, s.remaining - dt);
            s.emitter.life.z = 0;
            for (size_t i = base; i < end; ++i)
                if (s.asset == asset[i] && s.route == route[i]) {
                    bind(i, j, false);
                    break;
                }
        }
        for (size_t i = base; i < end; ++i) {
            if (bound.test(i))
                continue;
            size_t best = Capacity;
            for (size_t j = base; j < Capacity; ++j)
                if (!taken.test(j) &&
                    (best == Capacity || slots_[j].remaining < slots_[best].remaining))
                    best = j;
            bind(i, best, true);
        }
        // A canopy request names a logical row until slots have been
        // assigned. Remap once so swaps cannot redirect a leaf to dust.
        for (size_t i = 0; i < frame.canopyCount; ++i) {
            auto& anchor = frame.canopy[i];
            if (anchor.emitter < base)
                continue;
            anchor.emitter = physical[anchor.emitter];
            auto& target = slots_[anchor.emitter];
            target.remaining = std::max(target.remaining, target.emitter.life.y);
        }
        // Keep the following gameplay rows at a stable offset, even in a
        // tile with no effects. Unused rows are silent.
        for (size_t j = base; j < Capacity; ++j)
            frame.sprites[j] = slots_[j].emitter;
        frame.spriteCount = Capacity;
    }
};
} // namespace tour

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/world_page.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_pack.h>
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <Engine/WorldPartition/EcotopeTable.h>
#include <iomanip>
#include <map>
#include <sstream>
#include <string_view>
#include <unordered_map>

namespace terraincook {
using tour::worldchannels::EcotopeCollections;
using tour::worldchannels::EcotopeTable;

// Take the union before resolving row identities to the three surface channels.
// Partially painted texels also contribute their uncovered base rows.
inline uint32_t ContributingRows(std::span<const uint8_t> rgba,
                                 const EcotopeTable::Tile& paint,
                                 const EcotopeTable& table) {
    auto bit = [&](unsigned channel) {
        const auto id = table.foundation[channel];
        return id < table.rows.size() ? 1u << id : 0u;
    };
    const auto base = bit(0), red = bit(1), blue = bit(2);
    uint32_t rows = 0;
    for (size_t i = 0; i < rgba.size() / 4; ++i) {
        if (!paint.empty()) {
            const auto& m = paint[i];
            for (unsigned j = 0; j < m.index.size(); ++j)
                if (m.weight[j])
                    rows |= 1u << m.index[j];
            if (m.Total() == 255)
                continue;
        }
        const unsigned h = rgba[4 * i], w = std::min(255u - h, unsigned(rgba[4 * i + 2]));
        rows |= (h + w < 255 ? base : 0u) | (h ? red : 0u) | (w ? blue : 0u);
    }
    return rows;
}

struct EcotopePrototype {
    std::vector<uint32_t> assets, tiles;
};

// Resolve the categorical paint before the runtime drops the editor's
// index table. Average the distributions rather than the numeric row IDs.
struct CanopyMixtures {
    struct Recipe {
        std::array<uint32_t, EcotopeCollections::MaxCanopy> tickets{};
        uint32_t tint = 0;
    };
    struct Edge {
        Recipe mix;
        uint32_t low = 0, high = 0;
    };
    std::array<Recipe, EcotopeTable::Capacity> rows{};
    std::array<Edge, EcotopeTable::Capacity> edges{};
    uint32_t edgeRows = 0;
    uint32_t active = 0;

    void Parse(std::istringstream& in, size_t rowCount, std::span<const uint32_t> allowed) {
        uint32_t row, tint;
        if (!(in >> row >> tint) || row >= rowCount || row >= rows.size() || tint > 255 ||
            (active & (1u << row)) || allowed.empty())
            throw std::runtime_error("Invalid or duplicate canopyMix row or tint");
        auto& dst = rows[row];
        dst.tint = tint;
        ReadWeights(in, row, allowed, dst);
        active |= 1u << row;
    }

    void ParseEdge(std::istringstream& in, std::span<const uint32_t> allowed) {
        uint32_t row;
        if (!(in >> row) || row >= rows.size() || !(active & (1u << row)) ||
            (edgeRows & (1u << row)))
            throw std::runtime_error("Expected a unique edge row following canopyMix");
        auto& edge = edges[row];
        if (!(in >> edge.low >> edge.high) || edge.high > 255 || edge.low >= edge.high)
            throw std::runtime_error("Expected 0 <= low < high <= 255");
        ReadWeights(in, row, allowed, edge.mix);
        edgeRows |= 1u << row;
    }

    static void ReadWeights(std::istringstream& in,
                            uint32_t row,
                            std::span<const uint32_t> allowed,
                            Recipe& dst) {
        if (allowed.size() > dst.tickets.size())
            throw std::runtime_error("Too many canopy species");
        uint32_t total = 0;
        for (size_t i = 0; i < allowed.size(); ++i) {
            auto& w = dst.tickets[i];
            if (!(in >> w) || w > 7 || (w && !(allowed[i] & (1u << row))))
                throw std::runtime_error("Invalid canopyMix weight or species outside rule");
            total += w;
        }
        std::string extra;
        if (!total || (in >> extra))
            throw std::runtime_error("Expected one canopyMix weight per mesh and a nonzero sum");
        // Give painted rows the same influence regardless of how many
        // species each contains. Quantise only after spatial blending.
        for (auto& w : dst.tickets)
            w = (w * 65535u + total / 2) / total;
    }

    // Only the source green plane is needed until rule binding, and only on painted tiles.
    static std::vector<uint8_t> Green(std::span<const uint8_t> rgba) {
        std::vector<uint8_t> result(rgba.size() / 4);
        for (size_t i = 0; i < result.size(); ++i)
            result[i] = rgba[i * 4 + 1];
        return result;
    }

    void Bake(EcotopeCollections::Tile& tile,
              const EcotopeTable::Tile& paint,
              std::span<const uint8_t> green = {}) const {
        using C = EcotopeCollections;
        if (!(tile.rows & active) || paint.empty())
            return;
        constexpr uint32_t side = smvk::terrain::kMaskTileRes;
        static_assert(side == 8 * C::StandSide);
        if (paint.size() != side * side)
            throw std::runtime_error("Canopy paint dimensions do not match the terrain");
        if (edgeRows && green.size() != paint.size())
            throw std::runtime_error("Missing source density for canopyEdgeMix");
        tile.stands.resize(C::StandCount);
        for (unsigned j = 0; j < C::StandSide; ++j)
            for (unsigned i = 0; i < C::StandSide; ++i) {
                std::array<uint64_t, C::MaxCanopy> weights{};
                uint32_t total = 0, tint = 0;
                for (unsigned z = j * 8; z < (j + 1) * 8; ++z)
                    for (unsigned x = i * 8; x < (i + 1) * 8; ++x) {
                        const auto& m = paint[z * side + x];
                        for (unsigned k = 0; k < m.weight.size(); ++k) {
                            const unsigned id = m.index[k], w = m.weight[k];
                            if (!w || id >= rows.size() || !(active & (1u << id)))
                                continue;
                            total += w;
                            tint += w * rows[id].tint;
                            const auto& edge = edges[id];
                            const auto span = edge.high - edge.low;
                            const auto t = span ? std::clamp<uint32_t>(green[z * side + x],
                                                                       edge.low, edge.high) - edge.low
                                                : 0u;
                            for (size_t p = 0; p < weights.size(); ++p) {
                                auto tickets = rows[id].tickets[p];
                                if (span)
                                    tickets = (edge.mix.tickets[p] * (span - t) + tickets * t +
                                               span / 2) / span;
                                weights[p] += w * tickets;
                            }
                        }
                    }
                if (!total)
                    continue;
                const auto largest = *std::max_element(weights.begin(), weights.end());
                uint32_t word = ((tint + total / 2) / total) << 24u;
                for (unsigned k = 0; k < weights.size(); ++k) {
                    const auto w = (uint64_t(weights[k]) * 7u + largest / 2) / largest;
                    word |= uint32_t(w) << (3 * k);
                }
                tile.stands[j * C::StandSide + i] = word;
            }
    }
};

// Source preview keeps rule membership for future strokes, including rules
// that currently have no matching pixels. No extra data goes into the pak.
struct PlacementPlan {
    struct Member {
        uint32_t rule;
        std::vector<uint32_t> assets;
    };
    CanopyMixtures mixtures;
    std::vector<Member> members;
    std::vector<std::vector<uint32_t>> byTile;

    void Rebuild(EcotopeCollections& c, uint32_t id, uint32_t rows) const {
        auto& t = c.tiles.at(id);
        t.rows = rows;
        t.rules.clear();
        t.assets.clear();
        for (auto index : byTile.at(id)) {
            const auto& member = members[index];
            if (c.rules[member.rule].rows & rows) {
                t.rules.push_back(member.rule);
                t.assets.insert(t.assets.end(), member.assets.begin(), member.assets.end());
            }
        }
        Normalize(t);
    }

    static void Normalize(EcotopeCollections::Tile& t) {
        for (auto* list : {&t.rules, &t.assets}) {
            std::sort(list->begin(), list->end());
            list->erase(std::unique(list->begin(), list->end()), list->end());
        }
    }
};

inline void ApplyEcotopeRules(EcotopeCollections& c,
                              const std::string& source,
                              size_t rowCount,
                              const std::map<std::string, EcotopePrototype>& prototypes,
                              std::span<const EcotopeTable::Tile> paint = {},
                              std::string_view contentPrefix = {},
                              PlacementPlan* plan = nullptr,
                              std::span<const std::vector<uint8_t>> green = {}) {
    CanopyMixtures mixes;
    if (plan) {
        *plan = {};
        plan->byTile.resize(c.tiles.size());
    }
    std::vector<uint32_t> allowed;
    std::istringstream input(source);
    std::string line;
    if (!(input >> line) || line != "ecotopes1")
        throw std::runtime_error("expected ecotopes1 header");
    bool hasMember = true;
    unsigned lineNumber = 0;
    while (std::getline(input, line)) {
        ++lineNumber;
        std::istringstream in(line);
        std::string op, key;
        if (!(in >> op) || op[0] == '#')
            continue;
        if (op == "canopyEdgeMix") {
            try {
                mixes.ParseEdge(in, allowed);
            } catch (const std::runtime_error& e) {
                throw std::runtime_error("Line " + std::to_string(lineNumber) + " (" + line +
                                         "): " + e.what());
            }
            continue;
        }
        if (op == "canopyMix") {
            mixes.Parse(in, rowCount, allowed);
            continue;
        }
        if (!(in >> std::quoted(key)) || key.empty())
            throw std::runtime_error("missing name or URI in " + line);
        if (op == "rule") {
            if (!hasMember)
                throw std::runtime_error("empty rule before " + key);
            uint32_t rows = 0;
            while (in >> std::ws && !in.eof()) {
                unsigned row;
                if (!(in >> row) || row >= rowCount)
                    throw std::runtime_error("invalid palette index in " + line);
                rows |= 1u << row;
            }
            if (!rows)
                throw std::runtime_error("missing palette indices in " + line);
            c.rules.push_back({key, rows});
            hasMember = false;
            continue;
        }
        std::string trailing, reduced, octahedral;
        if (op == "canopy" && (in >> std::ws) && !in.eof()) {
            if (!(in >> std::quoted(reduced) >> std::quoted(octahedral)) || reduced.empty() ||
                octahedral.empty())
                throw std::runtime_error("expected reduced and octahedral URIs in " + line);
        }
        if (c.rules.empty() || (op != "placed" && op != "scatter" && op != "canopy") ||
            (in >> trailing))
            throw std::runtime_error("invalid placement member " + line);
        // Source references can be project-relative while the same rule set
        // is content-relative. Prefer exact identities. Never guess by basename.
        auto resolve = [&](std::string& uri) {
            if (uri.empty() || contentPrefix.empty() || prototypes.contains(uri))
                return;
            std::string candidate(contentPrefix);
            candidate += uri;
            if (prototypes.contains(candidate))
                uri = std::move(candidate);
        };
        resolve(key);
        resolve(reduced);
        resolve(octahedral);
        const auto it = prototypes.find(key);
        if (it == prototypes.end())
            throw std::runtime_error("unknown mesh prototype " + key);
        hasMember = true;
        const auto& p = it->second;
        if (op == "canopy") {
            auto id = std::find_if(p.assets.begin(), p.assets.end(), [&](uint32_t i) {
                return c.assets[i].kind == EcotopeCollections::Kind::Mesh && c.assets[i].uri == key;
            });
            if (id == p.assets.end() || c.canopy.size() == EcotopeCollections::MaxCanopy ||
                std::find(c.canopy.begin(), c.canopy.end(), *id) != c.canopy.end())
                throw std::runtime_error("invalid, duplicate or excess canopy mesh " + key);
            if (mixes.active)
                throw std::runtime_error("Declare all canopy meshes before canopyMix");
            allowed.push_back(c.rules.back().rows);
            c.canopy.push_back(*id);
        }
        if (plan)
            plan->members.push_back({uint32_t(c.rules.size() - 1), p.assets});
        auto include = [&](uint32_t tile) {
            if (plan)
                plan->byTile[tile].push_back(uint32_t(plan->members.size() - 1));
            auto& t = c.tiles[tile];
            if (t.rows & c.rules.back().rows) {
                t.rules.push_back(uint32_t(c.rules.size() - 1));
                t.assets.insert(t.assets.end(), p.assets.begin(), p.assets.end());
            }
        };
        if (op == "placed") {
            for (auto tile : p.tiles)
                include(tile);
        } else {
            for (uint32_t i = 0; i < c.tiles.size(); ++i)
                include(i);
        }
        if (!octahedral.empty()) {
            auto addTier = [&](const std::string& uri, auto& palette) {
                const auto tier = prototypes.find(uri);
                if (tier == prototypes.end())
                    throw std::runtime_error("unknown canopy LOD " + uri);
                const auto& ids = tier->second.assets;
                const auto id = std::find_if(ids.begin(), ids.end(), [&](uint32_t i) {
                    return c.assets[i].kind == EcotopeCollections::Kind::Mesh &&
                           c.assets[i].uri == uri;
                });
                if (id == ids.end())
                    throw std::runtime_error("invalid canopy LOD " + uri);
                palette.push_back(*id);
                if (plan) {
                    auto& assets = plan->members.back().assets;
                    assets.insert(assets.end(), ids.begin(), ids.end());
                }
                for (auto& tile : c.tiles)
                    if (tile.rows & c.rules.back().rows)
                        tile.assets.insert(tile.assets.end(), ids.begin(), ids.end());
            };
            addTier(reduced, c.canopyReduced);
            addTier(octahedral, c.canopyOctahedral);
        }
    }
    if (!c.canopyReduced.empty() && c.canopyReduced.size() != c.canopy.size())
        throw std::runtime_error("provide both LODs for every canopy species");
    if (mixes.active) {
        if (paint.size() != c.tiles.size())
            throw std::runtime_error("Missing ecotope paint for canopyMix");
        if (mixes.edgeRows && green.size() != paint.size())
            throw std::runtime_error("Missing terrain masks for canopyEdgeMix");
        for (size_t i = 0; i < paint.size(); ++i) {
            std::span<const uint8_t> density;
            if (mixes.edgeRows)
                density = green[i];
            mixes.Bake(c.tiles[i], paint[i], density);
        }
    }
    if (!hasMember || c.rules.empty())
        throw std::runtime_error("missing rule or prototype");
    if (plan)
        plan->mixtures = mixes;
    for (auto& t : c.tiles)
        PlacementPlan::Normalize(t);
}

inline void CompactEcotopeAssets(EcotopeCollections& c, PlacementPlan* plan = nullptr) {
    // Drop unrelated scene assets. Remap in ascending order to retain sorted tile IDs.
    std::vector<uint32_t> remap(c.assets.size(), UINT32_MAX);
    for (const auto& t : c.tiles)
        for (auto id : t.assets)
            remap[id] = 0;
    if (plan)
        for (const auto& member : plan->members)
            for (auto id : member.assets)
                remap[id] = 0;
    std::vector<EcotopeCollections::Asset> used;
    for (size_t i = 0; i < c.assets.size(); ++i)
        if (!remap[i]) {
            remap[i] = uint32_t(used.size());
            used.push_back(std::move(c.assets[i]));
        }
    c.assets.swap(used);
    if (plan)
        for (auto& member : plan->members)
            for (auto& id : member.assets)
                id = remap[id];
    for (auto* tier : {&c.canopy, &c.canopyReduced, &c.canopyOctahedral})
        for (auto& id : *tier) {
            if (remap[id] == UINT32_MAX)
                throw std::runtime_error("canopy has no matching ecotope tile");
            id = remap[id];
        }
    for (auto& t : c.tiles)
        for (auto& id : t.assets)
            id = remap[id];
}

inline void BuildEcotopeCollections(EcotopeCollections& c,
                                    const std::string& source,
                                    const smvk::terrain::TerrainMeta& meta,
                                    size_t rowCount,
                                    const std::vector<const tour::WorldPage*>& pages,
                                    std::span<const EcotopeTable::Tile> paint = {},
                                    std::string_view contentPrefix = {},
                                    PlacementPlan* plan = nullptr,
                                    std::span<const std::vector<uint8_t>> green = {}) {
    using Kind = EcotopeCollections::Kind;
    std::map<std::pair<Kind, std::string>, uint32_t> ids;
    std::map<std::string, EcotopePrototype> prototypes;
    auto asset = [&](Kind kind, const std::string& uri) {
        auto [it, fresh] = ids.emplace(std::make_pair(kind, uri), uint32_t(c.assets.size()));
        if (fresh)
            c.assets.push_back({kind, uri});
        return it->second;
    };
    const int side = int(smvk::terrain::BlocksPerAxis(meta));
    for (const auto* page : pages) {
        if (!page)
            continue;
        const auto& scene = page->m_hierarchy;
        std::unordered_map<uint32_t, std::string> textures;
        for (const auto& [uri, handle] : page->ListTextureUris())
            textures.emplace(handle.index(), uri.Str());
        std::unordered_map<tour::NodeId, uint32_t> materials;
        for (const auto& r : scene.tables.materials)
            materials.emplace(r.node, r.material);
        for (const auto& r : scene.tables.meshes) {
            const auto h = page->staticMeshes.getHandle(r.mesh);
            const auto* mesh = page->staticMeshes.get(h);
            if (!mesh || r.node >= scene.globalTransform.size())
                continue;
            const auto uri = page->GetMeshUri(h).Str();
            if (uri.empty())
                continue;
            auto& p = prototypes[uri];
            if (p.assets.empty()) {
                p.assets.push_back(asset(Kind::Mesh, uri));
                for (unsigned lod = 1; lod < 16; ++lod) {
                    const auto sibling = uri + "/lod" + std::to_string(lod);
                    if (!page->FindMeshByUri(sibling))
                        break;
                    p.assets.push_back(asset(Kind::Lod, sibling));
                }
            }
            if (auto m = materials.find(r.node); m != materials.end()) {
                auto mh = page->materials.getHandle(m->second);
                auto name = page->GetMaterialUri(mh).Str();
                if (!name.empty())
                    p.assets.push_back(asset(Kind::Material, name));
                if (const auto* mat = page->materials.get(mh)) {
                    const auto& v = mat->values;
                    for (int slot : {v.textures.x,
                                     v.textures.y,
                                     v.textures.z,
                                     v.textures.w,
                                     v.textures2.x,
                                     v.textures2.y})
                        if (auto it = textures.find(uint32_t(slot));
                            slot >= 0 && it != textures.end())
                            p.assets.push_back(asset(Kind::Texture, it->second));
                }
            }
            const auto& g = mesh->geometry;
            const auto& model = scene.globalTransform[r.node];
            const auto centre = glm::vec3(model * glm::vec4((g.aabbMin + g.aabbMax) * 0.5f, 1));
            const auto half = (g.aabbMax - g.aabbMin) * 0.5f;
            const auto radius = glm::abs(glm::vec3(model[0])) * half.x +
                                glm::abs(glm::vec3(model[1])) * half.y +
                                glm::abs(glm::vec3(model[2])) * half.z;
            auto cell = [&](float pos, float origin) {
                const auto v = std::floor((pos - origin) / meta.gBlock);
                if (!std::isfinite(v))
                    throw std::runtime_error("invalid placed bounds for " + uri);
                return int(std::clamp(v, -1.f, float(side)));
            };
            const int xmax = cell(centre.x + radius.x, meta.originX);
            const int zmax = cell(centre.z + radius.z, meta.originZ);
            for (int z = std::max(0, cell(centre.z - radius.z, meta.originZ));
                 z <= zmax && z < side;
                 ++z)
                for (int x = std::max(0, cell(centre.x - radius.x, meta.originX));
                     x <= xmax && x < side;
                     ++x)
                    p.tiles.push_back(uint32_t(z * side + x));
        }
    }
    for (auto& [uri, p] : prototypes)
        for (auto* list : {&p.assets, &p.tiles}) {
            std::sort(list->begin(), list->end());
            list->erase(std::unique(list->begin(), list->end()), list->end());
        }
    ApplyEcotopeRules(c, source, rowCount, prototypes, paint, contentPrefix, plan, green);
    CompactEcotopeAssets(c, plan);
}
} // namespace terraincook

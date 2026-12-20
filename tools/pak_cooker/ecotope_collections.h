// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/world_page.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <Engine/WorldPartition/EcotopeTable.h>
#include <iomanip>
#include <map>
#include <sstream>
#include <unordered_map>

namespace terraincook {
using tour::worldchannels::EcotopeCollections;
using tour::worldchannels::EcotopeTable;

// Take the union before resolving row identities to the three surface channels.
// Partially painted texels also contribute their uncovered base rows.
inline uint32_t ContributingRows(std::span<const uint8_t> rgba, const EcotopeTable::Tile& paint) {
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
        rows |= (h + w < 255 ? 1u : 0u) | (h ? 2u : 0u) | (w ? 4u : 0u);
    }
    return rows;
}

struct EcotopePrototype {
    std::vector<uint32_t> assets, tiles;
};

inline void ApplyEcotopeRules(EcotopeCollections& c,
                              const std::string& source,
                              size_t rowCount,
                              const std::map<std::string, EcotopePrototype>& prototypes) {
    std::istringstream input(source);
    std::string line;
    if (!(input >> line) || line != "ecotopes1")
        throw std::runtime_error("expected ecotopes1 header");
    bool hasMember = true;
    while (std::getline(input, line)) {
        std::istringstream in(line);
        std::string op, key;
        if (!(in >> op) || op[0] == '#')
            continue;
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
        std::string trailing;
        if (c.rules.empty() || (op != "placed" && op != "scatter" && op != "canopy") ||
            (in >> trailing))
            throw std::runtime_error("invalid placement member " + line);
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
            c.canopy.push_back(*id);
        }
        auto include = [&](uint32_t tile) {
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
    }
    if (!hasMember || c.rules.empty())
        throw std::runtime_error("missing rule or prototype");
    for (auto& t : c.tiles)
        for (auto* list : {&t.rules, &t.assets}) {
            std::sort(list->begin(), list->end());
            list->erase(std::unique(list->begin(), list->end()), list->end());
        }
}

inline void BuildEcotopeCollections(EcotopeCollections& c,
                                    const std::string& source,
                                    const smvk::terrain::TerrainMeta& meta,
                                    size_t rowCount,
                                    const std::vector<const tour::WorldPage*>& pages) {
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
    ApplyEcotopeRules(c, source, rowCount, prototypes);
    // Drop unrelated scene assets. Remap in ascending order to retain sorted tile IDs.
    std::vector<uint32_t> remap(c.assets.size(), UINT32_MAX);
    for (const auto& t : c.tiles)
        for (auto id : t.assets)
            remap[id] = 0;
    std::vector<EcotopeCollections::Asset> used;
    for (size_t i = 0; i < c.assets.size(); ++i)
        if (!remap[i]) {
            remap[i] = uint32_t(used.size());
            used.push_back(std::move(c.assets[i]));
        }
    c.assets.swap(used);
    for (auto& id : c.canopy) {
        if (remap[id] == UINT32_MAX)
            throw std::runtime_error("canopy has no matching ecotope tile");
        id = remap[id];
    }
    for (auto& t : c.tiles)
        for (auto& id : t.assets)
            id = remap[id];
}
} // namespace terraincook

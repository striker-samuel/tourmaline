// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/world.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <cmath>
#include <cstdio>
#include <imgui.h>

namespace app {
inline void DrawCanopyInspector(const tour::World& world, uint64_t revision) {
    const auto& src = world.terrainSource;
    const auto& field = src.hfield;
    const auto& meta = field.meta;
    const auto size = tour::CanopyConfig::TileSize(meta);
    if (!src.ecotopeCollections || src.ecotopeCollections->canopy.empty() ||
        !field.valid() || !(size > 0) || !ImGui::CollapsingHeader("Canopy candidate"))
        return;

    static float point[2]{};
    static const tour::World* owner = nullptr;
    static uint64_t stamp = 0;
    static tour::CanopyDecision result;
    static tour::TileID tile;
    static uint32_t index = 0;
    static bool attempted = false, available = false;
    if (owner != &world || stamp != revision) {
        owner = &world;
        stamp = revision;
        attempted = false;
    }
    const auto count = uint32_t(src.ecotopeCollections->canopy.size());
    ImGui::TextWrapped("Inspect the cell containing this point. Its jittered candidate may be "
                       "off camera or outside the resident set.");
    if (ImGui::InputFloat2("World XZ", point))
        attempted = false;
    bool inspect = ImGui::Button("Inspect");
    constexpr auto side = tour::CanopyConfig::Side;
    if (attempted && available) {
        ImGui::SameLine();
        const bool previous = ImGui::Button("West");
        ImGui::SameLine();
        const bool next = ImGui::Button("East");
        if (previous || next) {
            point[0] = (float(tile.x) + (float(index % side) + (previous ? -.5f : 1.5f)) /
                                           float(side)) * size;
            inspect = true;
        }
    }
    if (inspect) {
        attempted = true;
        available = false;
        const glm::vec2 p(point[0], point[1]);
        const glm::vec2 origin(meta.originX, meta.originZ);
        if (glm::all(glm::greaterThanEqual(p, origin)) &&
            glm::all(glm::lessThan(p, origin + float(meta.worldSize)))) {
            const auto t = glm::ivec2(glm::floor(p / size));
            tile = {t.x, 0, t.y};
            const tour::WorldMaskGrid masks{&src.masks, smvk::terrain::BlocksPerAxis(meta),
                                             256, src.maskPages, meta.resolution,
                                             src.ecotopeCollections};
            tour::WorldTileData data;
            const auto halo = tour::WorldTileHaloMeters(0, meta.hTileSize / float(meta.hRes));
            if (tour::BuildWorldTileDomain(field, masks, size, t.x, t.y, halo, data,
                                           tour::CanopyConfig::Stride(meta))) {
                const auto uv = (p - data.domain.extentMin) / size;
                const auto cell = glm::uvec2(glm::clamp(uv * float(side), 0.f, float(side - 1)));
                index = cell.y * side + cell.x;
                available = tour::InspectCanopyCell(data, tile, count, index, result);
            }
        }
    }
    if (!attempted)
        return;
    if (!available) {
        ImGui::TextUnformatted("Source unavailable or coordinates outside terrain");
        return;
    }

    const auto& r = result;
    const auto& id = r.id.w;
    ImGui::Text("Tile (%d, %d), cell %u, plane %u", tile.x, tile.z, index, r.channel);
    ImGui::Text("Candidate XZ %.4f, %.4f", r.xz.x, r.xz.y);
    ImGui::Text("ID %08x %08x %08x %08x", id[0], id[1], id[2], id[3]);
    ImGui::Text("Density %.8g, threshold %.8g, draw %.8g", r.density, r.threshold, r.draw);
    ImGui::TextUnformatted(r.accepted ? "Accepted by placement" : "Rejected by density");
    if (r.accepted) {
        ImGui::Text("Stand %u (%08x), species %u, scale %.5f",
                    r.standIndex, r.stand, r.species, r.scale);
        if ((r.stand & 0x00ffffffu) == 0)
            ImGui::TextUnformatted("Uniform species fallback");
        else
            for (uint32_t i = 0; i < count; ++i)
                ImGui::Text("Species %u tickets %u", i, (r.stand >> (3 * i)) & 7u);
    }
    if (ImGui::Button("Copy JSON")) {
        char json[1024];
        std::snprintf(json, sizeof(json),
                      R"({"revision":%llu,"input":[%.9g,%.9g],"tile":[%d,%d],"cell":%u,)"
                      R"("id":[%u,%u,%u,%u],"xz":[%.9g,%.9g],"channel":%u,)"
                      R"("density":%.9g,"threshold":%.9g,"draw":%.9g,"accepted":%s,)"
                      R"("standIndex":%u,"stand":%u,"species":%u,"scale":%.9g})",
                      static_cast<unsigned long long>(revision), point[0], point[1],
                      tile.x, tile.z, index, id[0], id[1], id[2], id[3], r.xz.x, r.xz.y,
                      r.channel, r.density, r.threshold, r.draw, r.accepted ? "true" : "false",
                      r.standIndex, r.stand, r.species, r.scale);
        ImGui::SetClipboardText(json);
    }
}
} // namespace app

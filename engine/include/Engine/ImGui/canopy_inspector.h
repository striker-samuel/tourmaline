// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/world.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <cstdio>
#include <imgui.h>

namespace tour::ui {

// The result is a CPU snapshot. Expire it on edits, but never harvest a
// placement tile just because the panel is open or the camera moved.
struct CanopyInspector {
    glm::vec2 point{};
    const TerrainSource* owner{};
    uint64_t stamp{};
    CanopyInspection hit{};
    bool attempted{}, available{};

    template <class Prepare>
    void draw(const TerrainSource& source,
              uint64_t revision,
              glm::vec2 shortcut,
              const char* shortcutName,
              Prepare prepare) {
        if (!source.ecotopeCollections || source.ecotopeCollections->canopy.empty() ||
            !source.hfield.valid() || !ImGui::CollapsingHeader("Canopy candidate"))
            return;
        if (owner != &source || stamp != revision) {
            if (owner != &source)
                point = shortcut;
            owner = &source;
            stamp = revision;
            attempted = false;
        }
        ImGui::TextDisabled("Source placement before culling");
        ImGui::SetNextItemWidth(-ImGui::CalcTextSize("World XZ").x -
                                ImGui::GetStyle().ItemInnerSpacing.x);
        if (ImGui::InputFloat2("World XZ", &point.x, "%.2f"))
            attempted = false;
        bool inspect = ImGui::Button("Inspect");
        ImGui::SameLine();
        if (ImGui::Button(shortcutName)) {
            point = shortcut;
            inspect = true;
        }
        if (attempted && available) {
            constexpr auto side = CanopyConfig::Side;
            const float size = CanopyConfig::TileSize(source.hfield.meta);
            for (int i = 0; i < 4; ++i) {
                if (i)
                    ImGui::SameLine();
                constexpr const char* names[] = {"West", "East", "North", "South"};
                if (ImGui::Button(names[i])) {
                    const auto cell = i < 2 ? hit.cell % side : hit.cell / side;
                    const float tile = float(i < 2 ? hit.tile.x : hit.tile.z);
                    point[i / 2] = (tile + (float(cell) + (i % 2 ? 1.5f : -.5f)) / side) * size;
                    inspect = true;
                }
            }
        }
        if (inspect) {
            prepare();
            attempted = true;
            available = InspectCanopyPoint(source, point, hit);
        }
        if (!attempted)
            return;
        if (!available) {
            ImGui::TextWrapped("No canopy source at this point.");
            return;
        }
        const auto& r = hit.candidate;
        const auto& id = r.id.w;
        ImGui::Text("Tile %d, %d    Cell %u", hit.tile.x, hit.tile.z, hit.cell);
        ImGui::Text("Candidate XZ %.2f, %.2f", r.xz.x, r.xz.y);
        ImGui::Text("Density %.4f    Channel %u", r.density, r.channel);
        ImGui::Text("Threshold %.4f    Draw %.4f", r.threshold, r.draw);
        ImGui::TextUnformatted(r.accepted ? "Accepted by placement" : "Rejected by density");
        if (r.accepted) {
            ImGui::Text("Species %u    Scale %.3f", r.species, r.scale);
            ImGui::Text("Stand %u    Tint %u", r.standIndex, r.stand >> 24);
            const auto& c = *source.ecotopeCollections;
            const auto asset = c.canopy[r.species];
            if (asset < c.assets.size())
                ImGui::TextWrapped("%s", c.assets[asset].uri.c_str());
            if ((r.stand & 0x00ffffffu) == 0)
                ImGui::TextDisabled("Uniform species fallback");
            else if (ImGui::TreeNode("Species tickets")) {
                for (uint32_t i = 0; i < hit.speciesCount; ++i)
                    ImGui::Text("Species %u    %u", i, (r.stand >> (3 * i)) & 7u);
                ImGui::TreePop();
            }
        }
        ImGui::Text("ID  %08x %08x", id[0], id[1]);
        ImGui::Text("    %08x %08x", id[2], id[3]);
        if (ImGui::Button("Copy JSON")) {
            char json[1024];
            std::snprintf(json,
                          sizeof(json),
                          R"({"revision":%llu,"input":[%.9g,%.9g],"tile":[%d,%d],"cell":%u,)"
                          R"("id":[%u,%u,%u,%u],"xz":[%.9g,%.9g],"channel":%u,)"
                          R"("density":%.9g,"threshold":%.9g,"draw":%.9g,"accepted":%s,)"
                          R"("standIndex":%u,"stand":%u,"species":%u,"scale":%.9g})",
                          static_cast<unsigned long long>(revision),
                          point.x,
                          point.y,
                          hit.tile.x,
                          hit.tile.z,
                          hit.cell,
                          id[0],
                          id[1],
                          id[2],
                          id[3],
                          r.xz.x,
                          r.xz.y,
                          r.channel,
                          r.density,
                          r.threshold,
                          r.draw,
                          r.accepted ? "true" : "false",
                          r.standIndex,
                          r.stand,
                          r.species,
                          r.scale);
            ImGui::SetClipboardText(json);
        }
    }
};
} // namespace tour::ui

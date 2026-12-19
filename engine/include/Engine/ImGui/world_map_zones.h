// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <Engine/App/world_map_zones.h>
#include <Engine/ImGui/world_map_canvas.h>
#include <string>

namespace tour::worldmap {

template <class Visible>
void zoneLocations(State& state, const TransformHierarchy& scene, Visible visible) {
    if (scene.tables.envs.empty() || !ImGui::BeginMenu("Environment zones"))
        return;
    for (const auto& row : scene.tables.envs) {
        if (row.node >= scene.globalTransform.size() || !visible(row.node))
            continue;
        ImGui::PushID(int(row.node));
        if (ImGui::MenuItem(nodeName(scene, row.node).c_str())) {
            const auto& g = scene.globalTransform[row.node];
            const auto c = xz(g[3]);
            const auto half = glm::max(glm::abs(xz(g[0])) + glm::abs(xz(g[2])), glm::vec2(2));
            state.frame = Bounds{c - half * 1.35f, c + half * 1.35f};
        }
        ImGui::PopID();
    }
    ImGui::EndMenu();
}

} // namespace tour::worldmap

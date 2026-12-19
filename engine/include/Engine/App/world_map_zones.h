// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <Engine/App/world_map_drawing.h>
#include <Engine/Scene/scene.h>
#include <string>

namespace tour::worldmap {

inline std::string nodeName(const TransformHierarchy& scene, NodeId node) {
    auto name = getNodeName(scene, int(node));
    return name.empty() ? "#" + std::to_string(node) : name;
}

struct Zones {
    unsigned count = 0, disabled = 0;
    NodeId pointed = UINT32_MAX;
};

// Project the authored X/Z axes. An arrow marks each unbounded face.
// Only the center dot is a pick target, so large zones do not swallow
// every viewport navigation click inside the footprint.
template <class Canvas, class Visible>
Zones zones(const Canvas& map, const TransformHierarchy& scene, Visible visible) {
    Zones result;
    if (!map.state.zones)
        return result;
    for (const auto& row : scene.tables.envs) {
        const NodeId node = row.node;
        if (node >= scene.globalTransform.size() || !visible(node))
            continue;
        ++result.count;
        const auto& g = scene.globalTransform[node];
        const auto c = xz(g[3]), ax = xz(g[0]), az = xz(g[2]);
        const auto* volume = FindEnvVolume(scene, node);
        const uint32_t mask = volume ? volume->volume.infMask : 0;
        const bool disabled = volume && !volume->volume.enabled;
        result.disabled += disabled;
        const auto center = map.screen(c);
        const bool hit = map.hovered && glm::distance(center, map.mouse) <= 8.f;
        const float priority = ZonePriority(scene, node, row.environment);
        const bool active = node == scene.activeEnvironment;
        const uint32_t color = disabled        ? mapColor(155, 164, 168, 160)
                               : hit || active ? paper
                               : priority < 1  ? mapColor(139, 230, 141, 235)
                               : priority < 10 ? gold
                                               : mapColor(255, 154, 82, 245);
        auto* dl = map.dl;
        dl->AddQuad(map.project(c - ax - az),
                    map.project(c + ax - az),
                    map.project(c + ax + az),
                    map.project(c - ax + az),
                    color,
                    hit || active ? 2.5f : 1.5f);
        const uint32_t bits[] = {kEnvInfNegX, kEnvInfPosX, kEnvInfNegZ, kEnvInfPosZ};
        const glm::vec2 axes[] = {-ax, ax, -az, az};
        for (int i = 0; i < 4; ++i) {
            if (!(bits[i] & mask) || glm::length(axes[i]) < 1.e-6f)
                continue;
            const auto d = glm::normalize(axes[i]);
            const glm::vec2 side(-d.y, d.x);
            const auto edge = map.screen(c + axes[i]);
            const auto tip = edge + d * 24.f;
            dl->AddLine(map.pixel(edge), map.pixel(tip), color, 2);
            dl->AddTriangleFilled(map.pixel(tip),
                                  map.pixel(tip - d * 8.f + side * 4.f),
                                  map.pixel(tip - d * 8.f - side * 4.f),
                                  color);
        }
        dl->AddCircleFilled(map.pixel(center), 4.f, ink);
        dl->AddCircleFilled(map.pixel(center), 2.6f, color);
        const float span = 2 * std::max(glm::length(ax), glm::length(az)) * map.state.view.scale;
        if (map.state.labels && span > 78 && map.visible().contains(c)) {
            std::string label = nodeName(scene, node);
            if (mask & (kEnvInfNegY | kEnvInfPosY))
                label += "  Y inf";
            map.tag(center + glm::vec2(6, -12), label.c_str(), color);
        }
        if (hit) {
            result.pointed = node;
            map.hint("%s  #%u%s\nPriority %.1f   Fog %.6f / m\nFeather %.1f m",
                     nodeName(scene, node).c_str(),
                     node,
                     disabled ? "  off" : "",
                     priority,
                     row.environment.volumetricDensity,
                     volume ? volume->volume.blendRadius : 0.f);
        }
    }
    return result;
}
} // namespace tour::worldmap

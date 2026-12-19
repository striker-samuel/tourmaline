// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/App/world_page.h>

namespace tour {
// The world owns solar authoring in its active SceneEnv. Cookers materialize
// that state as a distinguished light in the existing typed light table.
// A bare import can still use its KHR directional as the initial source.
struct WorldSunSettings {
    float sunAzimuth = 30.0f, sunElevation = 55.0f;
    float sunIntensity = 10000.0f, skyIntensity = 600.0f;
    glm::vec3 sunColor{1.0f, 0.95f, 0.90f};
};

inline bool EnsureWorldSun(WorldPage& cluster, const WorldSunSettings& be) {
    bool hasSun = false, hasDirectional = false;
    cluster.lights.forEachHandle([&](WorldPageLightHandle h) {
        if (const auto* l = cluster.lights.get(h)) {
            hasSun |= l->type == SceneLight::Type::Sun;
            hasDirectional |= l->type == SceneLight::Type::Directional;
        }
    });
    if (hasSun || (hasDirectional && !cluster.m_hierarchy.envAuthored) ||
        cluster.m_hierarchy.hierarchy.empty())
        return false;
    // toSun from compass azimuth (0 = +Z) + elevation — the same formula
    // as EnvironmentSettings::SunDirectionToSun (unit by construction).
    const float az = be.sunAzimuth * 0.01745329252f;
    const float el = be.sunElevation * 0.01745329252f;
    const float ce = std::cos(el);
    const glm::vec3 toSun{std::sin(az) * ce, std::sin(el), std::cos(az) * ce};
    // Node frame: the aim reads G*(0,0,-1) in EVERY coordFix mode
    // (GltfPunctualAimAxis; raw locals, the basis rides the chain top),
    // so local -Z maps to the emission direction -toSun — local +Z =
    // toSun (orthonormal basis, det +1). Under the conjugated Sponza
    // root the plain +Z read flips (az/el inverted on the seed — the
    // verify cook caught it); parent under the SCENE root (addNode -1)
    // instead, whose global frame is the raw identity, so the -Z read
    // is exact and the ::tour::App decode matches this construction 1:1.
    const glm::vec3 z = toSun;
    glm::vec3 up(0.0f, 1.0f, 0.0f);
    const float facing = glm::dot(z, up);
    if (facing > 0.999f || facing < -0.999f)
        up = glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 x = glm::normalize(glm::cross(up, z));
    const glm::vec3 y = glm::cross(z, x);
    glm::mat4 m(1.0f);
    m[0] = glm::vec4(x, 0.0f);
    m[1] = glm::vec4(y, 0.0f);
    m[2] = glm::vec4(z, 0.0f);
    const int node = addNode(cluster.m_hierarchy, -1, 1);
    cluster.m_hierarchy.localTransform[size_t(node)] = m;
    if (size_t(node) < cluster.m_hierarchy.globalTransform.size())
        cluster.m_hierarchy.globalTransform[size_t(node)] = m; // scene-root child: global == local
    ::tour::setNodeName(cluster.m_hierarchy, node, "WorldSun");
    ::tour::SceneLight sun{};
    sun.type = SceneLight::Type::Sun;
    sun.color = be.sunColor;
    sun.intensity = be.sunIntensity;
    sun.name = "WorldSun";
    sun.flags |= ::tour::SceneLight::kSceneLightFlag_Static;
    const auto h = cluster.CreateLight(std::move(sun));
    if (!h.valid())
        return false;
    cluster.RegisterLightUri("sun/world", h);
    SetLight(cluster.m_hierarchy, uint32_t(node), h.index());
    return true;
}

} // namespace tour

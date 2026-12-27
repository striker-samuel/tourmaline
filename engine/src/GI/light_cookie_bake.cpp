// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/GI/light_cookie_bake.h>

#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/tour.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Scene/scene.h>
#include <Engine/Scene/scene_tables.h>

#include <glm/glm.hpp>
#include <source_import/gltf.h>

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace tour {

bool PrepareSpotCookieCapture(World& world,
                              const LightCookieBake& recipe,
                              SpotCookieCapture& out,
                              std::string& err) {
    out = {};
    err.clear();
    // The .tour parser already bounds these (resolution 16..4096 pow2,
    // samples 1..4096, captureDistance > 0), but the recipe may also be
    // constructed programmatically — guard the baker's own invariants.
    if (recipe.lightUuid.empty()) {
        err = "light cookie bake: recipe carries no light uuid";
        return false;
    }
    if (recipe.resolution < 16 || recipe.resolution > 4096 ||
        (recipe.resolution & (recipe.resolution - 1))) {
        err = "light cookie bake: resolution must be a power of two in 16..4096";
        return false;
    }
    if (recipe.samples == 0 || recipe.samples > 4096) {
        err = "light cookie bake: samples must be in 1..4096";
        return false;
    }
    if (!std::isfinite(recipe.captureDistance) || recipe.captureDistance <= 0.0f) {
        err = "light cookie bake: capture distance must be positive";
        return false;
    }

    ::tour::TransformHierarchy& scene = world.m_hierarchy;
    ::tour::recalculateGlobalTransforms(scene);

    // Resolve the light node by stable uuid (node reorder-safe).
    const uint32_t nodeCount = uint32_t(scene.hierarchy.size());
    uint32_t lightNode = 0;
    bool foundLight = false;
    for (uint32_t i = 0; i < nodeCount; ++i) {
        if (!::tour::IsNodeAlive(scene, i))
            continue;
        if (GetNodeUuid(scene, i) == recipe.lightUuid) {
            lightNode = i;
            foundLight = true;
            break;
        }
    }
    if (!foundLight) {
        err = "light cookie bake: light uuid '" + recipe.lightUuid + "' not found";
        return false;
    }
    const ::tour::LightRow* lrow = FindLight(scene, lightNode);
    if (!lrow || lrow->light >= world.lightLocations.size()) {
        err = "light cookie bake: light node carries no cooked light";
        return false;
    }
    const World::LightLocation& ll = world.lightLocations[lrow->light];
    const ::tour::SceneLight* light = ll.cluster ? ll.cluster->lights.get(ll.handle) : nullptr;
    if (!light) {
        err = "light cookie bake: light handle invalid";
        return false;
    }
    if (light->type != ::tour::SceneLight::Type::Spot) {
        err = "light cookie bake: light is not a spot (point/directional unsupported)";
        return false;
    }

    const auto origin = glm::vec3(scene.globalTransform[lightNode][3]);
    glm::vec3 aim =
        glm::vec3(scene.globalTransform[lightNode] * glm::vec4(GltfPunctualAimAxis(0), 0.0f));
    const float aimLen = glm::length(aim);
    if (!(aimLen > 1e-6f)) {
        err = "light cookie bake: degenerate light aim";
        return false;
    }
    aim /= aimLen;
    out.tanOuter = std::tan(std::min(light->outerConeAngle, 1.5f));
    if (!(out.tanOuter > 0.0f)) {
        err = "light cookie bake: empty spot cone";
        return false;
    }
    out.nearPlane = std::min(0.0001f, recipe.captureDistance * 0.001f);
    const glm::vec3 upRef = std::abs(aim.y) > 0.99f ? glm::vec3(0, 0, 1) : glm::vec3(0, 1, 0);
    const glm::vec3 right = glm::normalize(glm::cross(aim, upRef));
    const glm::vec3 up = glm::cross(right, aim);

    // A missing retained upload must not produce a silently partial bake.
    auto& positions = out.vertices;
    auto& indices = out.indices;
    std::unordered_set<std::string> missing(recipe.occluderUuids.begin(),
                                            recipe.occluderUuids.end());
    for (uint32_t i = 0; i < nodeCount; ++i) {
        if (!::tour::IsNodeAlive(scene, i))
            continue;
        const std::string& uuid = GetNodeUuid(scene, i);
        if (uuid.empty())
            continue;
        if (!missing.contains(uuid))
            continue;

        const ::tour::MeshRow* mrow = FindMesh(scene, i);
        if (!mrow || mrow->mesh >= world.meshLocations.size())
            continue;
        const World::MeshLocation& ml = world.meshLocations[mrow->mesh];
        const MeshData* upload = ml.cluster ? ml.cluster->GetRetainedUpload(ml.handle) : nullptr;
        if (!upload || upload->vertices.empty() || upload->indices.empty())
            continue;

        missing.erase(uuid);
        if (upload->vertices.size() > UINT32_MAX - positions.size() ||
            upload->indices.size() > UINT32_MAX - indices.size() || upload->indices.size() % 3) {
            err = "light cookie bake: invalid triangle list or draw too large";
            return false;
        }
        const uint32_t base = uint32_t(positions.size());
        const glm::mat4& G = scene.globalTransform[i];
        for (const MeshVertex& v : upload->vertices) {
            const glm::vec4 wp = G * glm::vec4(v.pos, 1.0f);
            const glm::vec3 p = glm::vec3(wp) - origin;
            positions.emplace_back(glm::dot(right, p), glm::dot(up, p), glm::dot(aim, p));
        }
        for (const uint32_t k : upload->indices) {
            if (k >= upload->vertices.size()) {
                err = "light cookie bake: mesh index outside vertex buffer";
                return false;
            }
            indices.push_back(base + k);
        }
    }
    if (!missing.empty()) {
        err = "light cookie bake: occluder uuid '" + *missing.begin() +
              "' not found or lacks retained geometry";
        return false;
    }
    if (indices.empty()) {
        err = "light cookie bake: occluder nodes carry no geometry";
        return false;
    }

    return true;
}
} // namespace tour

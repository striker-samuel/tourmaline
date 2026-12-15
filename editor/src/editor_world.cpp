// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Live world-scene surgery: reparent / rename / material-flag refresh.
//
// All edits preserve node indices (no add/delete), so the world's drawItems,
// selection, overrides and pick map stay valid without a Resolve pass.

#include "editor_app.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <Engine/Asset/tour.h>
#include <source_import/gltf.h>

namespace editor {

void EditorApp::RenameNode(uint32_t node, const std::string& name) {
    if (!m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return;
    const uint32_t id = uint32_t(m_world->m_hierarchy.nodeNames.size());
    m_world->m_hierarchy.nodeNames.push_back(name);
    SetNodeNameIndex(m_world->m_hierarchy, node, id);
}

void EditorApp::ReparentNode(uint32_t node, uint32_t newParent) {
    if (!m_world)
        return;
    ::tour::transformhierarchy::TransformHierarchy& scene = m_world->m_hierarchy;
    if (node >= scene.hierarchy.size() || newParent >= scene.hierarchy.size())
        return;
    // Authoring can reparent freely within the same ownership region.
    // Cross-region transfers need an explicit content-owner migration,
    // not merely a hierarchy pointer change.
    if (!m_world->regions.CanReparent(scene, node, newParent))
        return;
    const int before = scene.hierarchy[node].parent;
    smvk::tour::TourReparent(scene, node, newParent);
    if (scene.hierarchy[node].parent != before) {
        ::tour::transformhierarchy::markAsChanged(scene, int(node));
        ::tour::transformhierarchy::recalculateGlobalTransforms(scene);
    }
}

// Mirrors World::ResolveAndFixup_pages flag rules for one node.
void EditorApp::RefreshNodeDrawState(uint32_t node) {
    if (!m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return;
    if (m_deletedNodes.contains(node))
        return; // deleted: links stay dropped (no wide-override resurrect)
    ::tour::transformhierarchy::TransformHierarchy& scene = m_world->m_hierarchy;
    if (!FindMesh(scene, node))
        return;
    smvk::IteratorFlags f = smvk::IteratorFlags(smvk::IteratorFlagBit_Renderable |
                                                smvk::IteratorFlagBit_StaticVertexFmt);
    if (::tour::transformhierarchy::IsCastsVolumetricShadowNode(scene, int(node)))
        f |= smvk::IteratorFlags(smvk::IteratorFlagBit_CastVolumetricShadow);
    const ::tour::transformhierarchy::MaterialRow* matRow = FindMaterial(scene, node);
    uint32_t matIdx = tour::World::kInvalidIndex;
    if (matRow && matRow->material < m_world->materialLocations.size()) {
        matIdx = matRow->material;
        const auto& loc = m_world->materialLocations[matIdx];
        if (loc.cluster && loc.handle.valid()) {
            if (auto* mat = loc.cluster->materials.get(loc.handle)) {
                if (mat->isTransparent()) {
                    f |= smvk::IteratorFlags(smvk::IteratorFlagBit_Transparent);
                } else {
                    f |= smvk::IteratorFlags(smvk::IteratorFlagBit_Opaque);
                    if (mat->castsShadows)
                        f |= smvk::IteratorFlags(smvk::IteratorFlagBit_CastShadow);
                    if (mat->shadingModel == smvk::ShadingModel::Masked)
                        f |= smvk::IteratorFlags(smvk::IteratorFlagBit_Masked);
                }
            } else {
                f |= smvk::IteratorFlags(smvk::IteratorFlagBit_Opaque |
                                         smvk::IteratorFlagBit_CastShadow);
            }
        } else {
            f |= smvk::IteratorFlags(smvk::IteratorFlagBit_Opaque |
                                     smvk::IteratorFlagBit_CastShadow);
        }
    } else {
        f |= smvk::IteratorFlags(smvk::IteratorFlagBit_Opaque | smvk::IteratorFlagBit_CastShadow);
    }
    if (node < m_world->flags.size())
        m_world->flags[node] = f;
    for (size_t i = 0; i < m_world->drawItems.size(); ++i) {
        if (m_world->drawItems[i].node == node) {
            m_world->drawItems[i].flags = f;
            m_world->drawItems[i].material = matIdx;
            if (i < m_world->itemFlags.size())
                m_world->itemFlags[i] = f;
        }
    }
    // Reclassify + re-sort + rebuild the PSO-bin offsets (a material/flag
    // change shifts an item's (psoClass, material) sort key).
    m_world->RebuildDrawOrder();
}

void EditorApp::RefreshMaterialNodes(uint32_t mat) {
    if (!m_world)
        return;
    // Collect first: RefreshNodeDrawState re-sorts drawItems (RebuildDrawOrder),
    // so iterating drawItems by reference while calling it would invalidate
    // the iterator.
    std::vector<uint32_t> nodes;
    for (const auto& item : m_world->drawItems)
        if (item.material == mat)
            nodes.push_back(item.node);
    for (uint32_t node : nodes)
        RefreshNodeDrawState(node);
}

// Definition + world aim for a light node (null when the node has none).
// Aim resolves through the node's global transform with the glTF -Z
// axis (see GltfPunctualAimAxis): raw locals (the coordFix basis rides
// the imported chain's top node), so the plain -Z read is exact in
// every mode.
const ::tour::transformhierarchy::SceneLight* EditorApp::FindNodeLight(uint32_t node, glm::vec3* outAimWs) const {
    if (outAimWs)
        *outAimWs = glm::vec3(0.0f);
    if (!m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return nullptr;
    const ::tour::transformhierarchy::TransformHierarchy& scene = m_world->m_hierarchy;
    auto lit = FindLight(scene, node);
    if (!lit || lit->light >= m_world->lightLocations.size())
        return nullptr;
    const auto& loc = m_world->lightLocations[lit->light];
    if (!loc.cluster || !loc.handle.valid())
        return nullptr;
    const ::tour::transformhierarchy::SceneLight* l = loc.cluster->lights.get(loc.handle);
    if (!l)
        return nullptr;
    if (outAimWs &&
        (l->type == ::tour::transformhierarchy::SceneLight::Type::Directional || l->type == ::tour::transformhierarchy::SceneLight::Type::Spot) &&
        node < scene.globalTransform.size()) {
        const glm::vec3 aimAxis = GltfPunctualAimAxis(0);
        const glm::vec3 emis = glm::vec3(scene.globalTransform[node] * glm::vec4(aimAxis, 0.0f));
        if (glm::length(emis) > 1e-9f)
            *outAimWs = glm::normalize(emis);
    }
    return l;
}

// Definition for a camera node (null when the node has none).
// Resolves through world cameraLocations -> cluster cameras pool.
const ::tour::transformhierarchy::SceneCamera* EditorApp::FindNodeCamera(uint32_t node) const {
    if (!m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return nullptr;
    const ::tour::transformhierarchy::TransformHierarchy& scene = m_world->m_hierarchy;
    auto cit = FindCamera(scene, node);
    if (!cit || cit->camera >= m_world->cameraLocations.size())
        return nullptr;
    const auto& loc = m_world->cameraLocations[cit->camera];
    if (!loc.cluster || !loc.handle.valid())
        return nullptr;
    return loc.cluster->cameras.get(loc.handle);
}

uint32_t EditorApp::FindCameraNode() const {
    // First camera node in hierarchy order (outliner order parity).
    if (!m_world)
        return UINT32_MAX;
    uint32_t best = UINT32_MAX;
    for (const ::tour::transformhierarchy::CameraRow& _row : m_world->m_hierarchy.tables.cameras) {
        const ::tour::transformhierarchy::NodeId node = _row.node;
        const auto& ci = _row.camera;
        (void)ci;
        if (node < m_world->m_hierarchy.hierarchy.size() && (best == UINT32_MAX || node < best))
            best = node;
    }
    return best;
}

// Cooked-light census + viewport-sun seeding. First directional wins as
// the sun (App parity); its sliders are seeded from the decoded aim so a
// pak sun lights the viewport exactly as baked. Intensity is lux-scale in
// the asset but the editor viewport is LDR, so the slider takes the
// clamped value while the log keeps the physical one.
void EditorApp::RebuildCookedLights() {
    m_hasCookedSun = false;
    m_cookedSunName.clear();
    m_cookedDirs = m_cookedPoints = m_cookedSpots = 0;
    m_cookedStaticSkipped = 0;
    if (!m_world)
        return;
    const ::tour::transformhierarchy::TransformHierarchy& scene = m_world->m_hierarchy;
    if (scene.tables.lights.empty()) {
        Log("Cooked lights: none (viewport sun default).");
        return;
    }
    std::vector<uint32_t> nodes;
    nodes.reserve(scene.tables.lights.size());
    for (const ::tour::transformhierarchy::LightRow& _row : scene.tables.lights) {
        const ::tour::transformhierarchy::NodeId n = _row.node;
        const auto& li = _row.light;
        nodes.push_back(n);
    }
    std::sort(nodes.begin(), nodes.end());
    bool sunTaken = false;
    for (uint32_t node : nodes) {
        glm::vec3 aimWs(0.0f);
        const ::tour::transformhierarchy::SceneLight* l = FindNodeLight(node, &aimWs);
        if (!l)
            continue;
        if (l->type == ::tour::transformhierarchy::SceneLight::Type::Directional) {
            ++m_cookedDirs;
            if (sunTaken || glm::length(aimWs) < 1e-9f)
                continue;
            const glm::vec3 toSun = -aimWs;
            m_cookedSunName = l->name.empty() ? ("node " + std::to_string(node)) : l->name;
            tour::transformhierarchy::SceneEnv& env =
                m_world->m_hierarchy.defaultEnvironment; // seed the scene default
            env.sunAzimuth = glm::degrees(std::atan2(toSun.x, toSun.z));
            if (env.sunAzimuth < 0.0f)
                env.sunAzimuth += 360.0f;
            env.sunElevation = glm::degrees(std::asin(glm::clamp(toSun.y, -1.0f, 1.0f)));
            env.sunColor = l->color;
            env.sunIntensity = l->intensity; // lux-native env: straight in
            m_hasCookedSun = true;
            sunTaken = true;
            char buf[384];
            std::snprintf(buf,
                          sizeof(buf),
                          "Cooked sun '%s' (node %u): toSun=(%.3f,%.3f,%.3f) az=%.1f el=%.1f "
                          "color=(%.2f,%.2f,%.2f) I=%.1f lux (env block, lux-native)",
                          m_cookedSunName.c_str(),
                          node,
                          toSun.x,
                          toSun.y,
                          toSun.z,
                          env.sunAzimuth,
                          env.sunElevation,
                          l->color.x,
                          l->color.y,
                          l->color.z,
                          env.sunIntensity);
            Log(buf);
        } else if (l->type == ::tour::transformhierarchy::SceneLight::Type::Point) {
            ++m_cookedPoints;
            if ((l->flags & ::tour::transformhierarchy::SceneLight::kSceneLightFlag_Static) != 0)
                ++m_cookedStaticSkipped;
        } else {
            ++m_cookedSpots;
            if ((l->flags & ::tour::transformhierarchy::SceneLight::kSceneLightFlag_Static) != 0)
                ++m_cookedStaticSkipped;
        }
    }
    char buf[256];
    std::snprintf(buf,
                  sizeof(buf),
                  "Cooked lights: %u dir, %u point, %u spot (%u static/bake-only)%s",
                  m_cookedDirs,
                  m_cookedPoints,
                  m_cookedSpots,
                  m_cookedStaticSkipped,
                  sunTaken ? "" : " — no sun, viewport default stands in");
    Log(buf);
    if ((m_cookedPoints + m_cookedSpots) != 0)
        Log("Note: points/spots are logged only — the viewport renders the sun (no forward+ "
            "path).");
    // The cooked sun seeded the scene default above — resolve into the
    // rendered look.
    ResolveSceneEnv();
}

} // namespace editor

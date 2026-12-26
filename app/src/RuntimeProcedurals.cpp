// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
//
// Runtime-only test fixtures for WorldRenderer's Procedurals tab.
// No editor scene, asset database, source import or .tour is involved.
// Meshes/materials live in the World's dynamic cluster and are discarded
// with the running App session.

#include "RuntimeProcedurals.h"
#include <Engine/App/world_page.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Scene/scene.h>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <utility>

namespace app {
namespace {

constexpr float kPi = 3.14159265358979323846f;

struct MeshRecipe {
    tour::MeshData upload{};

    uint32_t Vertex(const glm::vec3& p, const glm::vec3& n, const glm::vec2& uv) {
        tour::MeshVertex v{};
        v.pos = p;
        v.normal = glm::normalize(n);
        v.tangent = glm::vec4(glm::abs(v.normal.y) < 0.98f
                                  ? glm::normalize(glm::cross(glm::vec3(0, 1, 0), v.normal))
                                  : glm::vec3(1, 0, 0),
                              1.0f);
        v.texCoord = uv;
        v.color = glm::vec4(1.0f);
        v.chartId = UINT32_MAX; // never baked into a lightmap
        const uint32_t index = uint32_t(upload.vertices.size());
        upload.vertices.push_back(v);
        return index;
    }

    void Triangle(uint32_t a, uint32_t b, uint32_t c) {
        const glm::vec3 e0 = upload.vertices[b].pos - upload.vertices[a].pos;
        const glm::vec3 e1 = upload.vertices[c].pos - upload.vertices[a].pos;
        if (glm::dot(glm::cross(e0, e1), upload.vertices[a].normal) < 0.0f)
            std::swap(b, c);
        upload.indices.insert(upload.indices.end(), {a, b, c});
    }

    void Quad(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        Triangle(a, b, c);
        Triangle(a, c, d);
    }

    tour::MeshData Finish() {
        if (!upload.vertices.empty()) {
            upload.aabbMin = upload.aabbMax = upload.vertices.front().pos;
            for (const auto& v : upload.vertices) {
                upload.aabbMin = glm::min(upload.aabbMin, v.pos);
                upload.aabbMax = glm::max(upload.aabbMax, v.pos);
            }
            upload.surfaces.push_back(tour::Surface{0u, uint32_t(upload.indices.size()), 0});
        }
        return std::move(upload);
    }
};

void Sphere(MeshRecipe& mesh,
            const glm::vec3& origin,
            float radius,
            int slices,
            int stacks,
            bool inside = false) {
    const uint32_t first = uint32_t(mesh.upload.vertices.size());
    const uint32_t stride = uint32_t(slices + 1);
    for (int y = 0; y <= stacks; ++y) {
        const float v = float(y) / stacks;
        const float elevation = kPi * v;
        for (int x = 0; x <= slices; ++x) {
            const float u = float(x) / slices;
            const float azimuth = 2.0f * kPi * u;
            const glm::vec3 n(std::sin(elevation) * std::cos(azimuth),
                              std::cos(elevation),
                              std::sin(elevation) * std::sin(azimuth));
            mesh.Vertex(origin + n * radius, inside ? -n : n, {u, v});
        }
    }
    for (int y = 0; y < stacks; ++y)
        for (int x = 0; x < slices; ++x) {
            const uint32_t a = first + uint32_t(y) * stride + uint32_t(x);
            const uint32_t b = a + stride;
            if (y > 0)
                mesh.Triangle(a, a + 1, b);
            if (y + 1 < stacks)
                mesh.Triangle(a + 1, b + 1, b);
        }
}

void Face(MeshRecipe& mesh,
          const glm::vec3& center,
          const glm::vec3& tangent,
          const glm::vec3& bitangent,
          const glm::vec3& normal) {
    const uint32_t a = mesh.Vertex(center - tangent - bitangent, normal, {0, 0});
    const uint32_t b = mesh.Vertex(center + tangent - bitangent, normal, {1, 0});
    const uint32_t c = mesh.Vertex(center + tangent + bitangent, normal, {1, 1});
    const uint32_t d = mesh.Vertex(center - tangent + bitangent, normal, {0, 1});
    mesh.Quad(a, b, c, d);
}

void Box(MeshRecipe& mesh, float hx, float hy, float hz) {
    Face(mesh, {hx, 0, 0}, {0, hy, 0}, {0, 0, hz}, {1, 0, 0});
    Face(mesh, {-hx, 0, 0}, {0, hy, 0}, {0, 0, hz}, {-1, 0, 0});
    Face(mesh, {0, hy, 0}, {hx, 0, 0}, {0, 0, hz}, {0, 1, 0});
    Face(mesh, {0, -hy, 0}, {hx, 0, 0}, {0, 0, hz}, {0, -1, 0});
    Face(mesh, {0, 0, hz}, {hx, 0, 0}, {0, hy, 0}, {0, 0, 1});
    Face(mesh, {0, 0, -hz}, {hx, 0, 0}, {0, hy, 0}, {0, 0, -1});
}

void Torus(MeshRecipe& mesh, float size, int segments) {
    const int ring = std::max(8, segments / 2);
    const uint32_t first = uint32_t(mesh.upload.vertices.size());
    const uint32_t stride = uint32_t(ring + 1);
    for (int i = 0; i <= segments * 2; ++i) {
        const float u = 2.0f * kPi * float(i) / float(segments * 2);
        const glm::vec3 radial(std::cos(u), 0, std::sin(u));
        for (int j = 0; j <= ring; ++j) {
            const float v = 2.0f * kPi * float(j) / ring;
            const glm::vec3 n = radial * std::cos(v) + glm::vec3(0, std::sin(v), 0);
            mesh.Vertex(radial * (size * 0.35f + size * 0.15f * std::cos(v)) +
                            glm::vec3(0, size * 0.15f * std::sin(v), 0),
                        n,
                        {float(i) / (segments * 2), float(j) / ring});
        }
    }
    for (int i = 0; i < segments * 2; ++i)
        for (int j = 0; j < ring; ++j) {
            const uint32_t a = first + uint32_t(i) * stride + uint32_t(j);
            mesh.Quad(a, a + 1, a + stride + 1, a + stride);
        }
}

void WavePlane(MeshRecipe& mesh, float size, int resolution, float amplitude, float cycles) {
    const uint32_t stride = uint32_t(resolution + 1);
    const float omega = 2.0f * kPi * cycles / size;
    for (int z = 0; z <= resolution; ++z)
        for (int x = 0; x <= resolution; ++x) {
            const float u = float(x) / resolution;
            const float v = float(z) / resolution;
            const float px = (u - 0.5f) * size;
            const float pz = (v - 0.5f) * size;
            const float y = amplitude * 0.5f * (std::sin(omega * px) + std::cos(omega * pz * 0.8f));
            const float dx = amplitude * 0.5f * omega * std::cos(omega * px);
            const float dz = -amplitude * 0.4f * omega * std::sin(omega * pz * 0.8f);
            mesh.Vertex({px, y, pz}, glm::normalize(glm::vec3(-dx, 1.0f, -dz)), {u, v});
        }
    for (int z = 0; z < resolution; ++z)
        for (int x = 0; x < resolution; ++x) {
            const uint32_t a = uint32_t(z) * stride + uint32_t(x);
            mesh.Quad(a, a + 1, a + stride + 1, a + stride);
        }
}

void HairBundle(MeshRecipe& mesh, float size, int resolution) {
    const int strands = std::clamp(resolution, 12, 48);
    constexpr int sides = 8;
    constexpr int rows = 12;
    for (int strand = 0; strand < strands; ++strand) {
        const float a = 2.0f * kPi * float(strand) / strands;
        const glm::vec3 radial(std::cos(a), 0, std::sin(a));
        const glm::vec3 binormal(-radial.z, 0, radial.x);
        const uint32_t first = uint32_t(mesh.upload.vertices.size());
        const uint32_t stride = sides + 1;
        for (int y = 0; y <= rows; ++y) {
            const float t = float(y) / rows;
            const glm::vec3 center = radial * size * (0.2f + 0.38f * t * t) +
                                     binormal * size * (0.08f * std::sin(kPi * t)) +
                                     glm::vec3(0, size * (t - 0.5f), 0);
            const float r = size * (0.032f * (1.0f - t) + 0.002f);
            for (int j = 0; j <= sides; ++j) {
                const float v = 2.0f * kPi * float(j) / sides;
                const glm::vec3 n = radial * std::cos(v) + binormal * std::sin(v);
                mesh.Vertex(center + r * n, n, {float(j) / sides, t});
            }
        }
        for (int y = 0; y < rows; ++y)
            for (int j = 0; j < sides; ++j) {
                const uint32_t v = first + uint32_t(y) * stride + uint32_t(j);
                mesh.Quad(v, v + 1, v + stride + 1, v + stride);
            }
    }
}

tour::MeshData MakeFixture(int shape,
                           float size,
                           int resolution,
                           float thickness,
                           float amplitude,
                           float frequency) {
    MeshRecipe mesh;
    switch (shape) {
    case 0:
        Sphere(mesh, {}, size * 0.5f, resolution * 2, resolution);
        break;
    case 1:
        Box(mesh, size * 0.5f, size * 0.5f, size * 0.5f);
        break;
    case 2:
        Torus(mesh, size, resolution);
        break;
    case 3:
        WavePlane(mesh, size, resolution, amplitude, frequency);
        break;
    case 4:
        Box(mesh, size * 0.5f, thickness * 0.5f, size * 0.5f);
        break;
    case 5:
        HairBundle(mesh, size, resolution);
        break;
    case 6:
        for (int z = -1; z <= 1; ++z)
            for (int x = -1; x <= 1; ++x)
                Sphere(mesh,
                       {x * size * 0.85f, 0, z * size * 0.85f},
                       size * 0.3f,
                       resolution,
                       std::max(8, resolution / 2));
        break;
    case 7: // thickness test: front and inward-facing back shell
        Sphere(mesh, {}, size * 0.5f, resolution * 2, resolution);
        Sphere(mesh, {}, size * 0.42f, resolution * 2, resolution, true);
        break;
    }
    return mesh.Finish();
}

tour::MaterialCreateInfo FixtureMaterial(int shape) {
    tour::MaterialCreateInfo info{};
    info.metallicFactor = (shape == 2) ? 0.85f : 0.0f;
    info.roughnessFactor = (shape == 3 || shape == 7) ? 0.08f : 0.36f;
    switch (shape) {
    case 3:
        info.baseColorFactor = {0.12f, 0.46f, 0.72f, 1};
        break;
    case 4:
        info.baseColorFactor = {0.88f, 0.44f, 0.34f, 1};
        break;
    case 5:
        info.baseColorFactor = {0.38f, 0.22f, 0.12f, 1};
        break;
    case 7:
        info.baseColorFactor = {0.52f, 0.79f, 0.95f, 0.25f};
        info.alphaMode = tour::AlphaMode::Blend;
        info.doubleSided = true;
        info.castsShadows = false;
        break;
    default:
        info.baseColorFactor = {0.75f, 0.75f, 0.77f, 1};
        break;
    }
    return info;
}

} // namespace

// Queued by ImGui during the last frame. Rebuild only at the next frame
// boundary, before the rendergraph records any view of the new world.
void RuntimeProcedurals::ApplyRuntimeProceduralRequest() {
    if (m_runtimeProcRequest == 0 || !World() || !m_host.GetResourceManager()) {
        m_runtimeProcRequest = 0;
        return;
    }
    const int request = std::exchange(m_runtimeProcRequest, 0);
    tour::WorldPage& dyn = World()->EnsureDynamicPage(m_host.GetResourceManager());

    if (request == 1) {
        const tour::MeshData upload = MakeFixture(std::clamp(m_runtimeProcShape, 0, 7),
                                                  std::clamp(m_runtimeProcSize, 0.2f, 20.0f),
                                                  std::clamp(m_runtimeProcResolution, 8, 64),
                                                  std::clamp(m_runtimeProcThickness, 0.02f, 5.0f),
                                                  std::clamp(m_runtimeProcWaveHeight, 0.0f, 3.0f),
                                                  std::clamp(m_runtimeProcWaveFreq, 0.25f, 10.0f));
        if (upload.vertices.empty() || upload.indices.empty())
            return;
        const auto newMesh = dyn.UploadMesh(upload);
        if (!newMesh.valid()) {
            std::fprintf(stderr, "[Procedurals] mesh upload failed\n");
            return;
        }
        const auto newMaterial = dyn.CreateMaterial(FixtureMaterial(m_runtimeProcShape));
        if (!newMaterial.valid()) {
            dyn.DestroyMesh(newMesh);
            std::fprintf(stderr, "[Procedurals] material creation failed\n");
            return;
        }
        // Preserve the old fixture until replacement allocation succeeds.
        const int node = addNode(dyn.m_hierarchy, -1, 0);
        if (node < 0) {
            dyn.DestroyMesh(newMesh);
            dyn.DestroyMaterial(newMaterial);
            return;
        }
        if (m_runtimeProcNode != UINT32_MAX) {
            RemoveMesh(dyn.m_hierarchy, m_runtimeProcNode);
            RemoveMaterial(dyn.m_hierarchy, m_runtimeProcNode);
            ::tour::RetireNodeSlot(dyn.m_hierarchy, m_runtimeProcNode);
            m_retired.push_back({m_runtimeProcMesh, m_runtimeProcMaterial});
        }
        m_runtimeProcNode = uint32_t(node);
        const glm::vec3 center = m_renderer.CameraPositioner().getPosition() +
                                 m_renderer.CameraPositioner().getForward() * m_runtimeProcDistance;
        dyn.m_hierarchy.localTransform[size_t(node)] = glm::translate(glm::mat4(1.0f), center);
        dyn.m_hierarchy.globalTransform[size_t(node)] =
            dyn.m_hierarchy.localTransform[size_t(node)];
        SetMesh(dyn.m_hierarchy, uint32_t(node), newMesh.index());
        SetMaterial(dyn.m_hierarchy, uint32_t(node), newMaterial.index());
        m_runtimeProcMesh = newMesh;
        m_runtimeProcMaterial = newMaterial;
    } else if (request == 2) {
        if (m_runtimeProcNode == UINT32_MAX)
            return;
        RemoveMesh(dyn.m_hierarchy, m_runtimeProcNode);
        RemoveMaterial(dyn.m_hierarchy, m_runtimeProcNode);
        ::tour::RetireNodeSlot(dyn.m_hierarchy, m_runtimeProcNode);
        m_runtimeProcNode = UINT32_MAX;
        m_retired.push_back({m_runtimeProcMesh, m_runtimeProcMaterial});
    }
    World()->MarkPageDirty(dyn);
    if (request == 2) {
        m_runtimeProcMesh = {};
        m_runtimeProcMaterial = {};
    }
}

// Queued by ImGui during the last frame, applied at the frame boundary
// like the fixture request. Spawns a REAL ::tour::SceneLight spot (dynamic
// cluster) at the camera, aimed along the camera's forward — no
// renderer-synthetic crowd, so it rides authored light selection,
// shadows and per-tile lists exactly like an editor spot.
void RuntimeProcedurals::ApplyRuntimeSpotRequest() {
    if (m_runtimeSpotRequest == 0 || !World() || !m_host.GetResourceManager()) {
        m_runtimeSpotRequest = 0;
        return;
    }
    const int request = std::exchange(m_runtimeSpotRequest, 0);
    tour::WorldPage& dyn = World()->EnsureDynamicPage(m_host.GetResourceManager());

    auto removeSpot = [&]() {
        RemoveLight(dyn.m_hierarchy, m_runtimeSpotNode);
        ::tour::RetireNodeSlot(dyn.m_hierarchy, m_runtimeSpotNode);
        dyn.lights.destroy(m_runtimeSpotLight);
        m_runtimeSpotNode = UINT32_MAX;
        m_runtimeSpotLight = {};
    };

    if (request == 1) {
        const auto& cam = m_renderer.CameraPositioner();
        // Spot aim = node local -Z (GltfPunctualAimAxis == (0,0,-1));
        // the camera's forward is also its local -Z, so casting the
        // camera orientation into the node frame points the cone where
        // the camera looks. Translate * Rotate (parent = root -> global
        // == local).
        const glm::mat4 frame = glm::translate(glm::mat4(1.0f), cam.getPosition()) *
                                glm::mat4_cast(cam.getOrientation());
        const int node = addNode(dyn.m_hierarchy, -1, 0);
        if (node < 0)
            return;
        ::tour::SceneLight def{};
        def.type = ::tour::SceneLight::Type::Spot;
        def.color = m_spotColor;
        def.intensity = std::max(m_spotIntensity, 0.0f);
        def.range = std::max(m_spotRange, 0.0f);
        def.innerConeAngle = glm::radians(std::clamp(m_spotInnerDeg, 0.0f, 89.0f));
        def.outerConeAngle = glm::radians(std::clamp(m_spotOuterDeg, 0.0f, 89.0f));
        def.flags = ::tour::SceneLight::kSceneLightFlag_CastShadow;
        def.name = "runtime_spot";
        const tour::WorldPageLightHandle handle = dyn.CreateLight(std::move(def));
        if (!handle.valid()) {
            ::tour::RetireNodeSlot(dyn.m_hierarchy, node);
            return;
        }
        dyn.m_hierarchy.localTransform[size_t(node)] = frame;
        dyn.m_hierarchy.globalTransform[size_t(node)] = frame;
        SetLight(dyn.m_hierarchy, uint32_t(node), handle.index());
        // Keep the current light until the replacement is linked.
        if (m_runtimeSpotNode != UINT32_MAX)
            removeSpot();
        m_runtimeSpotNode = uint32_t(node);
        m_runtimeSpotLight = handle;
    } else if (request == 2) {
        if (m_runtimeSpotNode == UINT32_MAX)
            return;
        removeSpot();
    }
    World()->MarkPageDirty(dyn);
}

void RuntimeProcedurals::DrawRuntimeProceduralsTab() {
    ImGui::TextWrapped("Runtime-only rendering fixtures. No .tour, "
                       "project assets or editor entities are created.");
    ImGui::SeparatorText("Geometry");
    static constexpr const char* names = "Sphere (PBR)\0Cube (hard edges)\0Torus (specular)\0"
                                         "Wave surface (water)\0Thin slab (SSS)\0"
                                         "Strand bundle (hair)\0Nine-sphere grid\0Glass shell\0";
    ImGui::Combo("Fixture", &m_runtimeProcShape, names);
    ImGui::SliderFloat("Size", &m_runtimeProcSize, 0.2f, 20.0f, "%.2f m");
    ImGui::SliderInt("Resolution", &m_runtimeProcResolution, 8, 64);
    ImGui::SliderFloat("Spawn distance", &m_runtimeProcDistance, 2.0f, 30.0f, "%.1f m");
    if (m_runtimeProcShape == 4)
        ImGui::SliderFloat("Slab thickness", &m_runtimeProcThickness, 0.02f, 5.0f, "%.2f m");
    if (m_runtimeProcShape == 3) {
        ImGui::SliderFloat("Wave height", &m_runtimeProcWaveHeight, 0.0f, 3.0f, "%.2f m");
        ImGui::SliderFloat("Wave cycles", &m_runtimeProcWaveFreq, 0.25f, 10.0f);
        ImGui::TextDisabled("Static geometry (no wave simulation).");
    }
    if (m_runtimeProcShape == 5)
        ImGui::TextDisabled("Solid strands, not alpha-tested hair cards.");
    const bool canSpawn = World() != nullptr;
    ImGui::BeginDisabled(!canSpawn);
    if (ImGui::Button("Spawn / replace fixture")) {
        m_runtimeProcRequest = 1;
    }
    ImGui::SameLine();
    if (ImGui::Button("Remove fixture") && m_runtimeProcNode != UINT32_MAX) {
        m_runtimeProcRequest = 2;
    }
    ImGui::EndDisabled();
    if (!canSpawn)
        ImGui::TextDisabled("Only available in the standalone App, not borrowed editor worlds.");

    ImGui::SeparatorText("Fixture material");
    if (canSpawn && m_runtimeProcMaterial.valid()) {
        tour::WorldPage& dyn = World()->EnsureDynamicPage(m_host.GetResourceManager());
        if (tour::Material* mat = dyn.materials.get(m_runtimeProcMaterial)) {
            ImGui::ColorEdit3("Base color", &mat->values.diffuse.x);
            ImGui::SliderFloat("Metallic", &mat->values.params.y, 0, 1);
            ImGui::SliderFloat("Roughness", &mat->values.params.z, 0.02f, 1);
            ImGui::ColorEdit3("Emissive", &mat->values.emissiveFactor.x);
            if (mat->alphaMode == tour::AlphaMode::Blend)
                ImGui::SliderFloat("Opacity", &mat->values.diffuse.w, 0.01f, 1);
            ImGui::TextDisabled("Material values update live on the runtime GPU table.");
        }
    } else {
        ImGui::TextDisabled("Spawn a fixture to edit its material.");
    }

    ImGui::SeparatorText("Rendering diagnostic");
    if (ImGui::Button("Lit"))
        m_renderer.SetDebugView(tour::ViewMode::Lit);
    ImGui::SameLine();
    if (ImGui::Button("SSS debug"))
        m_renderer.SetDebugView(tour::ViewMode::SssPreview);
    ImGui::SameLine();
    if (ImGui::Button("Hair debug"))
        m_renderer.SetDebugView(tour::ViewMode::HairPreview);
    if (ImGui::Button("Water debug"))
        m_renderer.SetDebugView(tour::ViewMode::WaterPreview);
    ImGui::TextDisabled(
        "SSS/hair/water modes are existing renderer diagnostics, not physical shaders.");

    ImGui::SeparatorText("Light Crowd");
    auto& light = m_renderer.LightCrowdSettings();
    ImGui::Checkbox("Enable light crowd", &light.enabled);
    ImGui::SameLine();
    ImGui::TextDisabled(m_renderer.LightCrowdCount() > 0 ? "(spawned)" : "(off)");
    ImGui::SliderInt("Count", &light.count, 0, 96);
    ImGui::SliderFloat3("Center", &light.center.x, -30.0f, 30.0f);
    ImGui::SameLine();
    if (ImGui::Button("At camera"))
        light.center = m_renderer.CameraPositioner().getPosition();
    ImGui::SliderFloat("Spiral radius (m)", &light.radius, 0.5f, 30.0f);
    ImGui::SliderFloat("Height (m)", &light.height, 0.0f, 12.0f);
    ImGui::SliderFloat("Bob (m)", &light.bob, 0.0f, 4.0f);
    ImGui::SliderFloat("Cutoff range (m)", &light.range, 0.5f, 20.0f);
    ImGui::SliderFloat("Intensity (cd)", &light.intensity, 0.0f, 200000.0f, "%.0f");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Sunlit scenes may need 20000+ cd to read clearly.");
    ImGui::SliderFloat("Orbit speed (rad/s)", &light.speed, 0.0f, 2.0f);
    ImGui::SliderFloat("Base hue", &light.baseHue, 0.0f, 1.0f);
    ImGui::SliderFloat("Hue spread", &light.hueSpread, 0.0f, 1.0f);
    ImGui::Checkbox("Cast shadows (crowd)", &light.castShadows);
    if (light.castShadows) {
        const int cap = std::min(int(smvk::kMaxPointShadowLights), std::max(light.count, 1));
        int shadows = std::min(light.shadowCount, cap);
        if (ImGui::SliderInt("Shadow casters", &shadows, 0, cap))
            light.shadowCount = shadows;
    }

    ImGui::SeparatorText("Spotlight (from camera)");
    ImGui::SliderFloat("Spot intensity (cd)", &m_spotIntensity, 0.0f, 200000.0f, "%.0f");
    ImGui::SliderFloat("Spot range (m)", &m_spotRange, 0.5f, 60.0f);
    ImGui::SliderFloat("Inner cone (deg)", &m_spotInnerDeg, 0.0f, 89.0f);
    ImGui::SliderFloat("Outer cone (deg)", &m_spotOuterDeg, 0.0f, 89.0f);
    ImGui::ColorEdit3("Spot color", &m_spotColor.x);
    const bool spotCanSpawn = World() != nullptr;
    ImGui::BeginDisabled(!spotCanSpawn);
    if (ImGui::Button("Spawn spot at camera"))
        m_runtimeSpotRequest = 1;
    ImGui::SameLine();
    if (ImGui::Button("Remove spot") && m_runtimeSpotNode != UINT32_MAX)
        m_runtimeSpotRequest = 2;
    ImGui::EndDisabled();
    if (!spotCanSpawn)
        ImGui::TextDisabled("Only available in the standalone App, not borrowed editor worlds.");
}

void RuntimeProcedurals::RetireResources() {
    if (m_retired.empty())
        return;
    auto* world = World();
    if (!world) {
        m_retired.clear();
        return;
    }
    auto* ctx = m_host.GetResourceManager();
    if (!ctx)
        return;
    auto& dyn = world->EnsureDynamicPage(ctx);
    for (const auto& item : m_retired) {
        if (item.mesh.valid())
            dyn.DestroyMesh(item.mesh);
        if (item.material.valid())
            dyn.DestroyMaterial(item.material);
    }
    m_retired.clear();
}

void RuntimeProcedurals::onUpdate(float) {
    // Last frame's World resolution no longer references retired handles.
    RetireResources();
    ApplyRuntimeProceduralRequest();
    ApplyRuntimeSpotRequest();
}

void RuntimeProcedurals::onDetach() {
    m_renderer.SetExtraUi({});
    m_host.WaitForDeviceIdle();
    RetireResources();
    m_runtimeProcRequest = 0;
}

} // namespace app

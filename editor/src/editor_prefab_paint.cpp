// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_layer_paint.h"
#include <glm/gtx/intersect.hpp>

namespace editor {
namespace {
struct Hit {
    uint32_t node = UINT32_MAX;
    glm::vec3 point{};
    float t = std::numeric_limits<float>::max();
    bool back = false;
};

Hit closestSurface(const tour::World& world, glm::vec3 eye, glm::vec3 direction) {
    Hit hit;
    const auto& scene = world.m_hierarchy;
    for (const auto& row : scene.tables.meshes) {
        if (row.node >= scene.globalTransform.size() || row.mesh >= world.meshLocations.size() ||
            !tour::IsVisibleNode(scene, int(row.node)))
            continue;
        const auto& loc = world.meshLocations[row.mesh];
        const auto* mesh = loc.cluster ? loc.cluster->GetRetainedUpload(loc.handle) : nullptr;
        if (!mesh || !mesh->skin.empty())
            continue;
        const auto& model = scene.globalTransform[row.node];
        if (std::abs(glm::determinant(model)) < 1e-12f)
            continue;
        const auto inverse = glm::inverse(model);
        const auto origin = glm::vec3(inverse * glm::vec4(eye, 1.f));
        // Leave the local ray unnormalized so t stays in metres across scales.
        const auto ray = glm::mat3(inverse) * direction;
        float start = 0, end = hit.t;
        for (int i = 0; i < 3; ++i) {
            if (std::abs(ray[i]) < 1e-10f) {
                if (origin[i] < mesh->aabbMin[i] || origin[i] > mesh->aabbMax[i])
                    end = -1;
            } else {
                float a = (mesh->aabbMin[i] - origin[i]) / ray[i],
                      b = (mesh->aabbMax[i] - origin[i]) / ray[i];
                start = std::max(start, std::min(a, b));
                end = std::min(end, std::max(a, b));
            }
        }
        if (start > end + 1e-5f)
            continue;
        const auto& verts = mesh->vertices;
        const auto& indices = mesh->indices;
        const auto index = [&](size_t i) { return indices.empty() ? uint32_t(i) : indices[i]; };
        for (size_t i = 0; i + 2 < (indices.empty() ? verts.size() : indices.size()); i += 3) {
            const auto a = index(i), b = index(i + 1), c = index(i + 2);
            if (std::max({a, b, c}) >= verts.size())
                continue;
            glm::vec2 uv;
            float t;
            if (glm::intersectRayTriangle(
                    origin, ray, verts[a].pos, verts[b].pos, verts[c].pos, uv, t) &&
                t > 0 && t < hit.t) {
                const auto normal = (1 - uv.x - uv.y) * verts[a].normal + uv.x * verts[b].normal +
                                    uv.y * verts[c].normal;
                const bool back = glm::dot(normal, ray) > 0;
                if (back) {
                    const auto* binding = FindMaterial(scene, row.node);
                    const auto* mat = binding ? world.GetMaterial(binding->material) : nullptr;
                    if (!mat || !mat->doubleSided)
                        continue;
                }
                hit = {uint32_t(row.node), eye + direction * t, t, back};
            }
        }
    }
    return hit;
}

uint32_t localNode(const tour::World& world, uint32_t node) {
    if (world.pageMergedNodes.empty())
        return UINT32_MAX;
    const auto& mapping = world.pageMergedNodes.front();
    auto it = std::find(mapping.begin(), mapping.end(), node);
    return it == mapping.end() ? UINT32_MAX : uint32_t(it - mapping.begin());
}

tour::Command* paintCommand(tour::Doc& doc, uint32_t local, const std::string& id) {
    for (auto it = doc.commands.rbegin(); it != doc.commands.rend(); ++it) {
        if (it->verb == tour::Verb::SetVertexColors &&
            (it->uuid.empty() ? it->node == local : it->uuid == id))
            return &*it;
    }
    return nullptr;
}
} // namespace

void EditorApp::RestorePrefabColors() {
    auto& brush = m_layerBrush;
    brush.strokeNode = UINT32_MAX;
    brush.changed = 0;
    brush.hint.clear();
    auto& world = *m_prefab.world;
    if (world.pages.empty() || world.pageMergedNodes.empty())
        return;
    auto& page = *world.pages.front();
    for (const auto& [local, rest] : brush.original) {
        const auto* row = FindMesh(page.m_hierarchy, local);
        if (!row || local >= world.pageMergedNodes.front().size())
            continue;
        const auto node = world.pageMergedNodes.front()[local];
        const auto* c =
            paintCommand(m_prefab.document, local, GetNodeUuid(world.m_hierarchy, node));
        if (!page.SetVertexColors(page.staticMeshes.getHandle(row->mesh), c ? c->text : rest))
            m_prefab.error = "The mesh changed. Reopen this prefab before painting.";
    }
}

const char* EditorApp::PaintPrefab(std::span<const tcp::PenContact> path,
                                   bool write,
                                   float& pixels) {
    if (path.empty() || path.size() > tcp::maxContacts || !m_prefab.world || !m_prefabRenderer ||
        !m_prefabRendererValid || !m_prefabRectFresh || m_prefabAnimationPreview || m_graphPose)
        return "no_viewport";
    auto& world = *m_prefab.world;
    const auto& scene = world.m_hierarchy;
    auto& brush = m_layerBrush;
    const auto size = m_prefabRenderer->InlineTargetExtent();
    if (!size.width || !size.height)
        return "no_viewport";
    const auto inv = glm::inverse(m_prefabRenderer->CameraPositioner().getViewMatrix());
    const glm::vec3 eye = inv[3];
    constexpr float tangent = .41421356f; // tan(45 degrees / 2), UpdatePrefabBoundary
    std::array<Hit, tcp::maxContacts> hits;
    // A remote stroke either stays on one surface or changes nothing.
    for (size_t i = 0; i < path.size(); ++i) {
        const auto& s = path[i];
        const glm::vec3 screen(
            (2 * s.x - 1) * tangent * size.width / size.height, (1 - 2 * s.y) * tangent, 0.f);
        const auto basis = glm::mat3(inv);
        const auto origin = m_prefab.orthographic ? eye + basis * screen * m_prefab.distance : eye;
        const auto ray = m_prefab.orthographic
                             ? -basis[2]
                             : glm::normalize(basis * (screen - glm::vec3(0, 0, 1)));
        hits[i] = closestSurface(world, origin, ray);
        if (hits[i].node == UINT32_MAX)
            return "miss";
        if (hits[i].node != hits[0].node || hits[i].back != hits[0].back)
            return "cross_mesh";
    }
    const auto node = hits[0].node;
    const auto* mat = FindMaterial(scene, node);
    const auto* material = mat ? world.GetMaterial(mat->material) : nullptr;
    if (!material || material->values.layerMaterials.w < 2 || material->values.layerMaterials.w > 4)
        return "no_layers";
    const unsigned count = unsigned(material->values.layerMaterials.w);
    if (brush.layer >= count ||
        (brush.layer > 0 && material->values.layerMaterials[brush.layer - 1] < 0))
        return "unused_layer";
    const auto local = localNode(world, node);
    const auto* row = FindMesh(scene, node);
    if (local == UINT32_MAX || !row)
        return "nested_mesh";
    const auto& loc = world.meshLocations[row->mesh];
    if (loc.cluster != world.pages.front().get())
        return "nested_mesh";
    const auto& mesh = *loc.cluster->GetRetainedUpload(loc.handle);
    // Material weights belong to geometry. Never silently recolour siblings.
    if (std::count_if(scene.tables.meshes.begin(),
                      scene.tables.meshes.end(),
                      [&](const auto& other) { return other.mesh == row->mesh; }) != 1)
        return "shared_mesh";
    const float z = m_prefab.orthographic ? m_prefab.distance
                                          : -glm::dot(hits[0].point - eye, glm::vec3(inv[2]));
    pixels =
        brush.radius * (m_prefabRectMax.y - m_prefabRectMin.y) / (2 * tangent * std::max(.01f, z));
    if (!write)
        return nullptr;
    if (brush.strokeNode != UINT32_MAX && brush.strokeNode != node)
        return "cross_mesh";
    const auto model = scene.globalTransform[node];
    const auto normalMatrix = glm::transpose(glm::inverse(glm::mat3(model)));
    std::vector<uint32_t> colors;
    colors.reserve(mesh.vertices.size());
    uint32_t changed = 0;
    for (const auto& v : mesh.vertices) {
        auto old = tour::vertex_colors::pack(v.color);
        const auto p = glm::vec3(model * glm::vec4(v.pos, 1));
        float pressure = 0;
        // Two-sided cards are paintable from either side. Anchor the
        // normal test to the hit surface so thin solid walls do not bleed.
        if ((glm::dot(eye - p, normalMatrix * v.normal) < 0) == hits[0].back) {
            for (size_t i = 0; i < path.size(); ++i) {
                const auto a = i                          ? hits[i - 1].point
                               : brush.strokeNode == node ? brush.previous
                                                          : hits[i].point;
                const auto d = hits[i].point - a;
                const auto t = glm::dot(d, d) > 1e-10f
                                   ? std::clamp(glm::dot(p - a, d) / glm::dot(d, d), 0.f, 1.f)
                                   : 1.f;
                const auto delta = p - a - t * d;
                const float weight =
                    i ? glm::mix(path[i - 1].pressure, path[i].pressure, t) : path[i].pressure;
                pressure =
                    std::max(pressure,
                             layer_paint::influence(
                                 glm::dot(delta, delta), brush.radius, weight * brush.strength));
            }
        }
        auto next = pressure > 0 ? layer_paint::mix(v.color, count, brush.layer, pressure) : old;
        changed += old != next;
        colors.push_back(next);
    }
    if (!changed) {
        if (brush.strokeNode == node)
            brush.previous = hits[path.size() - 1].point;
        return "unchanged";
    }
    const auto& id = GetNodeUuid(scene, node);
    auto* command = paintCommand(m_prefab.document, local, id);
    if (command && !tour::vertex_colors::matches(mesh, command->text))
        return "stale_mesh";
    auto painted = tour::vertex_colors::encode(mesh, colors);
    if (!brush.original.contains(local))
        brush.original.emplace(local, tour::vertex_colors::encode(mesh));
    if (!loc.cluster->SetVertexColors(loc.handle, painted))
        return "stale_mesh";
    if (brush.strokeNode != node) {
        CapturePrefabUndo();
        brush.strokeNode = node;
    }
    if (!command)
        command = &m_prefab.document.commands.emplace_back();
    command->node = local;
    command->name = tour::getNodeName(scene, int(node));
    command->uuid = id;
    command->verb = tour::Verb::SetVertexColors;
    command->text = std::move(painted);
    brush.previous = hits[path.size() - 1].point;
    brush.changed = changed;
    m_prefab.dirty = true;
    return nullptr;
}

void EditorApp::DrawLayerBrush() {
    auto& brush = m_layerBrush;
    if (m_prefabAnimationPreview || m_graphPose) {
        brush.enabled = false;
        return;
    }
    ImGui::Checkbox("Paint layers", &brush.enabled);
    ImGui::SetItemTooltip("Paint static mesh material layers through vertex colours. Use the "
                          "material inspector to set up 2 to 4 layers.");
    if (!brush.enabled)
        return;
    const char* labels[] = {"R  Base", "G  2", "B  3", "A  4"};
    const ImVec4 colors[] = {
        {.64f, .22f, .16f, 1}, {.12f, .46f, .23f, 1}, {.16f, .34f, .67f, 1}, {.48f, .38f, .62f, 1}};
    for (unsigned i = 0; i < 4; ++i) {
        ImGui::SameLine();
        const bool active = brush.layer == i;
        if (active)
            ImGui::PushStyleColor(ImGuiCol_Button, colors[i]);
        if (ImGui::Button(labels[i]))
            brush.layer = i;
        if (active)
            ImGui::PopStyleColor();
    }
    const float width = std::max(100.f, ImGui::GetContentRegionAvail().x * .48f);
    ImGui::SetNextItemWidth(width);
    ImGui::SliderFloat(
        "##layerRadius", &brush.radius, .01f, 5.f, "Radius %.2f m", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(width);
    ImGui::SliderFloat("##layerStrength",
                       &brush.strength,
                       .01f,
                       1.f,
                       "Strength %.2f",
                       ImGuiSliderFlags_AlwaysClamp);
    if (!brush.hint.empty())
        ImGui::TextColored({1, .74f, .38f, 1}, "%s", brush.hint.c_str());
    else if (brush.changed)
        ImGui::TextDisabled("%u vertices changed   |   R restores the base", brush.changed);
    else
        ImGui::TextDisabled("Drag to paint   |   Right drag to orbit");
}
void EditorApp::DrawLayerCursor(ImVec2 origin, ImVec2 size) {
    auto& brush = m_layerBrush;
    const bool held = ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (!held || !brush.enabled)
        brush.strokeNode = UINT32_MAX;
    if (!brush.enabled || !m_prefabRectFresh || !ImGui::IsItemHovered() ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        brush.hint.clear();
        brush.strokeNode = UINT32_MAX;
        return;
    }
    const auto& io = ImGui::GetIO();
    const auto mouse = io.MousePos;
    const tcp::PenContact contact{(mouse.x - origin.x) / size.x, (mouse.y - origin.y) / size.y, 1};
    float pixels = 0;
    const bool write = held && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                                io.MouseDelta.x != 0 || io.MouseDelta.y != 0);
    const auto* error = PaintPrefab(std::span(&contact, 1), write, pixels);
    const std::string_view message = error ? error : "";
    brush.hint.clear();
    if (error && message != "unchanged") {
        if (message == "no_layers")
            brush.hint = "Assign 2 to 4 material layers first.";
        else if (message == "unused_layer")
            brush.hint = "Choose an assigned layer.";
        else if (message == "shared_mesh")
            brush.hint = "Make the mesh unique before painting.";
        else if (message == "nested_mesh")
            brush.hint = "Open the source prefab to paint this mesh.";
        else if (message == "stale_mesh")
            brush.hint = "The source geometry changed.";
        return;
    }
    if (write && message == "unchanged" && brush.strokeNode == UINT32_MAX)
        brush.hint = "No change. Try a wider brush or another layer.";
    auto* dl = ImGui::GetWindowDrawList();
    dl->AddCircle(mouse, pixels, IM_COL32(0, 0, 0, 175), 64, 3);
    dl->AddCircle(mouse, pixels, IM_COL32(255, 235, 185, 235), 64, 1.5f);
    dl->AddCircleFilled(mouse, 2, IM_COL32_WHITE);
}

tcp::Result EditorApp::TcpLayerPaint(const tcp::Action& a) {
    using Op = tcp::LayerOp;
    if (!m_prefab.world || m_prefabRequestClose || !m_prefabRequestedPath.empty() || m_graphPose ||
        m_prefabAnimationPreview)
        return {"not_ready"};
    if (a.layerOp != Op::Status && a.mode != tcp::WorkMode::Active)
        return {"active_required"};
    auto& b = m_layerBrush;
    switch (a.layerOp) {
    case Op::Status:
        break;
    case Op::On:
        b.enabled = true;
        break;
    case Op::Off:
        b.enabled = false;
        break;
    case Op::Layer:
        b.layer = a.tipIndex;
        break;
    case Op::Radius:
        b.radius = a.points[0];
        break;
    case Op::Strength:
        b.strength = a.points[0];
        break;
    case Op::Stroke: {
        if (!b.enabled)
            return {"brush_off"};
        b.strokeNode = UINT32_MAX;
        float pixels = 0;
        const auto* error = PaintPrefab(std::span(a.contacts).first(a.contactCount), true, pixels);
        b.strokeNode = UINT32_MAX;
        if (error)
            return {error};
        break;
    }
    case Op::Undo:
        if (m_prefab.undo.empty())
            return {"empty"};
        PrefabUndo();
        break;
    case Op::Redo:
        if (m_prefab.redo.empty())
            return {"empty"};
        PrefabRedo();
        break;
    case Op::Save:
        if (!m_tcpConfig.projectWrites)
            return {"project_read_only"};
        if (!SavePrefab())
            return {"save_failed"};
        break;
    case Op::Revert:
        RevertPrefab();
        break;
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    result.data = tcp::LayerInfo{b.layer,
                                 b.changed,
                                 uint32_t(m_prefab.undo.size()),
                                 uint32_t(m_prefab.redo.size()),
                                 b.radius,
                                 b.strength,
                                 b.enabled,
                                 m_prefab.dirty};
    return result;
}
} // namespace editor

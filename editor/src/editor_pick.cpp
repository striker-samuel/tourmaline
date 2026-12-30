// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// CPU ray picking: mouse -> world ray -> closest mesh node.
//
// Mouse/extent are VIEWPORT-LOCAL (the central rect between the panels;
// the projection is built for that aspect). Exact triangle tests read the
// CLUSTER's retained uploads (WorldPage::GetRetainedUpload — the same CPU
// geometry the cook/bake paths consume) through the world's asset
// registry (meshLocations); nodes whose cluster did not retain geometry
// fall back to AABB picking.

#include "editor_app.h"
#include "editor_pick_meshlets.h"

#include <Engine/Renderer/mesh.h>
#include <Engine/Renderer/renderview.h>
#include <Engine/Scene/spatial_volume.h> // the shared OBB decode (audio rooms)
#include <algorithm>
#include <cfloat>
#include <cmath>

namespace editor {
namespace {

// Moller-Trumbore. Returns t or -1.
float RayTri(const glm::vec3& o,
             const glm::vec3& d,
             const glm::vec3& a,
             const glm::vec3& b,
             const glm::vec3& c) {
    const glm::vec3 e1 = b - a, e2 = c - a;
    const glm::vec3 p = glm::cross(d, e2);
    const float det = glm::dot(e1, p);
    if (std::fabs(det) < 1e-12f)
        return -1.0f;
    const float inv = 1.0f / det;
    const glm::vec3 t = o - a;
    const float u = glm::dot(t, p) * inv;
    if (u < 0.0f || u > 1.0f)
        return -1.0f;
    const glm::vec3 q = glm::cross(t, e1);
    const float v = glm::dot(d, q) * inv;
    if (v < 0.0f || u + v > 1.0f)
        return -1.0f;
    const float tt = glm::dot(e2, q) * inv;
    return (tt > 1e-6f) ? tt : -1.0f;
}

bool RayAabb(const glm::vec3& o,
             const glm::vec3& inv,
             const glm::vec3& mn,
             const glm::vec3& mx,
             float& tOut) {
    float tmin = 0.0f, tmax = FLT_MAX;
    for (int i = 0; i < 3; ++i) {
        float t0 = (mn[i] - o[i]) * inv[i];
        float t1 = (mx[i] - o[i]) * inv[i];
        if (inv[i] < 0.0f)
            std::swap(t0, t1);
        tmin = std::max(tmin, t0);
        tmax = std::min(tmax, t1);
        if (tmax < tmin)
            return false;
    }
    tOut = tmin;
    return true;
}

} // namespace

// ---- retained-geometry lookup (the editor's single CPU source) ---------
// The editor retains uploads on its world cluster (source imports), so
// the world's asset registry resolves node -> mesh -> CPU geometry with
// no importer-side state left alive.

const tour::MeshData* EditorApp::MeshUploadOf(uint32_t worldMeshIdx) const {
    if (!m_world || worldMeshIdx >= m_world->meshLocations.size())
        return nullptr;
    const tour::World::MeshLocation& loc = m_world->meshLocations[worldMeshIdx];
    if (!loc.cluster || !loc.handle.valid())
        return nullptr;
    return loc.cluster->GetRetainedUpload(loc.handle);
}

const tour::MeshData* EditorApp::NodeMeshUpload(uint32_t node) const {
    if (!m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return nullptr;
    const ::tour::MeshRow* row = FindMesh(m_world->m_hierarchy, node);
    if (!row)
        return nullptr;
    return MeshUploadOf(row->mesh);
}

glm::vec2 EditorApp::UvToFlatNdc(glm::vec2 uv, float zoom, glm::vec2 pan) const {
    // Must match uvflat.vert.hlsli: uvT = (uv-0.5)*zoom + 0.5 + pan,
    // then NDC = uvT*2-1. glTF image space (0,0) top-left maps to NDC
    // (-1,-1) at screen top (Vulkan Y-flip handled by the viewport).
    const float z = (zoom > 1e-6f) ? zoom : 1.0f;
    const glm::vec2 t = (uv - glm::vec2(0.5f)) * z + glm::vec2(0.5f) + pan;
    return t * 2.0f - glm::vec2(1.0f);
}

glm::vec3 EditorApp::MouseRay(float mouseX,
                              float mouseY,
                              smvk::Extent2D extent,
                              const glm::mat4& viewProj,
                              glm::vec3& outOrigin) const {
    // Mouse pixels (top-left origin) -> NDC (Y-down after the Vulkan flip)
    // -> world ray via the inverse view-projection. Depth is REVERSED-Z:
    // NDC z=1 is the near plane, z=0 the far plane (see
    // tour::MakeReversedZProjRH) — unprojecting z=0 as "near" builds a
    // backwards ray that hits geometry behind the camera instead of
    // what's under the cursor.
    const float nx = (extent.width > 0) ? (mouseX / float(extent.width)) * 2.0f - 1.0f : 0.0f;
    const float ny = (extent.height > 0) ? (mouseY / float(extent.height)) * 2.0f - 1.0f : 0.0f;
    // NOTE: locals are nearPt/farPt, not near/far — the latter collide
    // with macros pulled in through the Windows SDK headers.
    const glm::vec4 nearPt = glm::inverse(viewProj) * glm::vec4(nx, ny, 1.0f, 1.0f);
    const glm::vec4 farPt = glm::inverse(viewProj) * glm::vec4(nx, ny, 0.0f, 1.0f);
    const glm::vec3 n = glm::vec3(nearPt) / nearPt.w;
    const glm::vec3 f = glm::vec3(farPt) / farPt.w;
    outOrigin = n;
    return glm::normalize(f - n);
}

// A point pick, the brush depth cross and a selection rectangle all use
// the same candidate geometry. Visibility is checked live after rejection.
const EditorApp::PickBounds& EditorApp::PickCandidates() const {
    return PickCandidatesFor(*m_world, m_pickBounds);
}

const EditorApp::PickBounds& EditorApp::PickCandidatesFor(tour::World& world,
                                                          PickBounds& cache) const {
    const auto& scene = world.m_hierarchy;
    if (cache.topology == world.gpuSceneTopologyRevision &&
        cache.transforms == scene.globalTransformRevision &&
        cache.geometry == world.meshBoundsRevision)
        return cache;
    const tour::IteratorFlags req = tour::IteratorFlags(tour::IteratorFlagBit_Renderable |
                                                        tour::IteratorFlagBit_StaticVertexFmt);
    const auto& indices = world.ItemIndicesFor(req);
    if (&cache == &m_pickBounds)
        for (auto& helper : m_helperDraws)
            helper.valid = false;
    cache.Rebuild(indices.size(), [&](auto& rows) {
        for (auto index : indices) {
            const auto& item = world.drawItems[index];
            const auto* mesh = world.GetMesh(item.mesh);
            if (!mesh || item.node >= scene.globalTransform.size())
                continue;
            const auto& g = mesh->geometry;
            const tour::Aabb box{g.aabbMin, g.aabbMax};
            rows.push_back(
                {item.node, item.mesh, box.transformed(scene.globalTransform[item.node]), index});
        }
    });
    cache.topology = world.gpuSceneTopologyRevision;
    cache.transforms = scene.globalTransformRevision;
    cache.geometry = world.meshBoundsRevision;
    return cache;
}

std::optional<EditorApp::PickHit> EditorApp::PickNode(int vpIdx,
                                                      float mouseX,
                                                      float mouseY,
                                                      smvk::Extent2D extent) const {
    if (!m_world || m_world->m_hierarchy.hierarchy.empty())
        return std::nullopt;
    glm::vec3 origin;
    const auto& vp = m_viewports[std::clamp(vpIdx, 0, kMaxViewports - 1)];
    const glm::vec3 dir = MouseRay(mouseX, mouseY, extent, vp.viewProj, origin);
    return PickRay(origin, dir, HelperMain(vp));
}

std::optional<EditorApp::PickHit> EditorApp::PickRay(glm::vec3 origin,
                                                     glm::vec3 dir,
                                                     const std::optional<glm::mat4>& main,
                                                     bool trianglesOnly) const {
    return PickWorldRay(*m_world, PickCandidates(), origin, dir, main, trianglesOnly);
}

std::optional<EditorApp::PickHit> EditorApp::PickWorldRay(tour::World& world,
                                                          const PickBounds& bounds,
                                                          glm::vec3 origin,
                                                          glm::vec3 dir,
                                                          const std::optional<glm::mat4>& main,
                                                          bool trianglesOnly) const {
    std::optional<PickBounds::Frustum> inMain;
    if (main)
        inMain.emplace(*main);
    const glm::vec3 inv(1.0f / dir.x, 1.0f / dir.y, 1.0f / dir.z);

    PickHit best{};
    best.t = FLT_MAX;
    bool found = false;
    const auto& scene = world.m_hierarchy;
    auto overlaps = [&](const tour::Aabb& box) {
        float t;
        return RayAabb(origin, inv, box.mn, box.mx, t) && t < best.t;
    };
    bounds.ForEachCandidate(overlaps, [&](const PickBounds::Entry& item) {
        float entry;
        if (!RayAabb(origin, inv, item.bounds.mn, item.bounds.mx, entry) || entry >= best.t ||
            (inMain && !(*inMain)(item.bounds)) || !tour::IsVisibleNode(scene, int(item.node)))
            return;
        const auto& model = scene.globalTransform[item.node];
        float tHit = FLT_MAX;
        const tour::MeshData* up = nullptr;
        if (item.mesh < world.meshLocations.size()) {
            const auto& loc = world.meshLocations[item.mesh];
            if (loc.cluster && loc.handle.valid())
                up = loc.cluster->GetRetainedUpload(loc.handle);
        }
        if (up && !up->vertices.empty()) {
            // Preserve the exact retained CPU triangles, including their
            // original world-space transform and double-sided hit test.
            const auto triangle = [&](uint32_t a, uint32_t b, uint32_t c) {
                if (a >= up->vertices.size() || b >= up->vertices.size() ||
                    c >= up->vertices.size())
                    return;
                const auto world = [&](uint32_t i) {
                    return glm::vec3(model * glm::vec4(up->vertices[i].pos, 1.f));
                };
                const float t = RayTri(origin, dir, world(a), world(b), world(c));
                if (t > 0.f && t < tHit)
                    tHit = t;
            };
            const auto intersects = [&](const tour::Aabb& box) {
                float t;
                return RayAabb(origin, inv, box.mn, box.mx, t) && t < std::min(best.t, tHit);
            };
            const auto& indices = up->indices;
            const auto* mesh = world.GetMesh(item.mesh);
            if (indices.empty()) {
                for (size_t i = 0; i + 2 < up->vertices.size(); i += 3)
                    triangle(uint32_t(i), uint32_t(i + 1), uint32_t(i + 2));
            } else if (!mesh || !mesh->meshlets ||
                       !picking::VisitMeshlets(*mesh->meshlets,
                                               up->vertices.size(),
                                               indices.size(),
                                               model,
                                               intersects,
                                               triangle)) {
                tHit = FLT_MAX;
                for (size_t i = 0; i + 2 < indices.size(); i += 3)
                    triangle(indices[i], indices[i + 1], indices[i + 2]);
            }
        } else if (!trianglesOnly) {
            // The broad phase already intersected the rotated mesh's world bounds.
            tHit = entry;
        }
        if (tHit < FLT_MAX && (!found || tHit < best.t)) {
            best.node = item.node;
            best.t = tHit;
            found = true;
        }
    });
    if (!found)
        return std::nullopt;
    return best;
}

bool EditorApp::UnprojectViewportDepthPoint(float x,
                                            float y,
                                            float depth,
                                            const glm::mat4& viewProj,
                                            glm::vec2 viewportSize,
                                            glm::vec3& point) const {
    if (viewportSize.x <= 0.0f || viewportSize.y <= 0.0f || !(depth > 1e-7f && depth <= 1.0f))
        return false;

    // The editor uses reversed-Z: clear is 0 and the near plane is 1.
    // Unproject the sampled depth value with this viewport's own projection;
    // no CPU triangle walk or mesh topology is involved in brush placement.
    const float nx = x / viewportSize.x * 2.0f - 1.0f;
    const float ny = y / viewportSize.y * 2.0f - 1.0f;
    const glm::vec4 world = glm::inverse(viewProj) * glm::vec4(nx, ny, depth, 1.0f);
    if (std::fabs(world.w) <= 1e-7f)
        return false;
    point = glm::vec3(world) / world.w;
    return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

// Choose a world-space anchor near a strong scene-depth discontinuity.
// Sample a small pixel cross around the cursor using the editor's exact
// mesh picker; this works without a synchronous GPU depth-buffer readback.
// An occlusion/silhouette edge is a >10% AND >0.5 m range jump. If the
// center is on the distant side, prefer the nearer surface within 6 px.
// Ordinary continuous surfaces keep the exact center hit. The caller can
// fall back to its working plane when all samples miss.
bool EditorApp::SpatialVolumeBrushDepthPoint(int viewport,
                                             float x,
                                             float y,
                                             glm::vec3& point) const {
    const EditorViewport& vp = m_viewports[std::clamp(viewport, 0, kMaxViewports - 1)];
    const smvk::Extent2D ext{uint32_t(vp.rect.w), uint32_t(vp.rect.h)};
    if (!ext.width || !ext.height)
        return false;
    constexpr float radius = 6.0f;
    const glm::vec2 offsets[] = {{0, 0}, {-radius, 0}, {radius, 0}, {0, -radius}, {0, radius}};
    struct Sample {
        glm::vec3 point{};
        float distance = FLT_MAX;
        bool hit = false;
    };
    Sample samples[5];
    for (int i = 0; i < 5; ++i) {
        const float sx = x + offsets[i].x, sy = y + offsets[i].y;
        if (sx < 0.0f || sy < 0.0f || sx >= vp.rect.w || sy >= vp.rect.h)
            continue;
        const auto hit = PickNode(viewport, sx, sy, ext);
        if (!hit)
            continue;
        glm::vec3 origin;
        const glm::vec3 ray = MouseRay(sx, sy, ext, vp.viewProj, origin);
        samples[i] = {origin + ray * hit->t, hit->t, true};
    }
    int best = samples[0].hit ? 0 : -1;
    for (int i = 1; i < 5; ++i) {
        if (!samples[i].hit)
            continue;
        // Missing center is a silhouette. Otherwise snap only to a
        // substantial foreground/background split, never surface noise.
        if (best < 0 ||
            (samples[i].distance < samples[best].distance &&
             (samples[best].distance - samples[i].distance > 0.5f &&
              samples[best].distance - samples[i].distance > 0.1f * samples[best].distance)))
            best = i;
    }
    if (best < 0)
        return false;
    point = samples[best].point;
    return true;
}

// ---- gizmo-marker picking (nodes with no mesh to raycast) -------------
// Lights, GI volume centers and cubemap pins draw as X-ray markers with no
// geometry behind them, so the triangle walk can never hit them. This
// projects each marker center to viewport pixels and takes the nearest
// one inside the threshold — the click twin of what the eye sees. Only
// markers whose View-menu toggle is on participate (hidden kinds are not
// clickable, exactly like they are not drawn).
std::optional<EditorApp::PickHit> EditorApp::PickGizmoMarker(int vpIdx,
                                                             float mouseX,
                                                             float mouseY,
                                                             smvk::Extent2D extent) const {
    // Layout can also show pins while the probe panel is open.
    const bool lighting = m_mode == EditorMode::Lighting;
    if (!ProbeToolsVisible())
        return std::nullopt;
    if (!m_world || m_world->m_hierarchy.hierarchy.empty())
        return std::nullopt;
    if (extent.width == 0 || extent.height == 0)
        return std::nullopt;
    const glm::mat4 viewProj = m_viewports[std::clamp(vpIdx, 0, kMaxViewports - 1)].viewProj;
    glm::vec3 origin;
    const glm::vec3 dir = MouseRay(mouseX, mouseY, extent, viewProj, origin);
    const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    PickHit best{};
    best.t = FLT_MAX;
    bool found = false;
    static constexpr float kPxThreshold = 14.0f;
    auto consider = [&](uint32_t node, const glm::vec3& center) {
        if (node >= scene.hierarchy.size() || node >= scene.globalTransform.size())
            return;
        if (!::tour::IsVisibleNode(scene, int(node)))
            return; // hidden subtrees are not pickable
        const float t = glm::dot(center - origin, dir);
        if (!(t > 0.0f) || t >= best.t)
            return; // behind the camera, or farther than the best
        const glm::vec4 c = viewProj * glm::vec4(center, 1.0f);
        if (!(c.w > 1e-6f))
            return;
        // Same NDC->pixel convention as the overlay projection (no
        // Y-flip on either side, so the threshold test is consistent).
        const float px = (c.x / c.w * 0.5f + 0.5f) * float(extent.width);
        const float py = (c.y / c.w * 0.5f + 0.5f) * float(extent.height);
        const float dx = px - mouseX, dy = py - mouseY;
        if (dx * dx + dy * dy > kPxThreshold * kPxThreshold)
            return;
        best.node = node;
        best.t = t;
        found = true;
    };
    if (lighting && m_showLightGizmos) {
        for (const ::tour::LightRow& _row : scene.tables.lights) {
            const ::tour::NodeId node = _row.node;
            const auto& li = _row.light;
            (void)li;
            if (node >= scene.globalTransform.size())
                continue;
            consider(node, glm::vec3(scene.globalTransform[node][3]));
        }
    }
    if (lighting && m_showGiVolumeGizmos) {
        for (const ::tour::GiVolumeRow& _row : scene.tables.giVolumes) {
            const ::tour::NodeId node = _row.node;
            const auto& def = _row.volume;
            (void)def;
            glm::vec3 mn, mx;
            if (!GiVolumeBox(node, mn, mx))
                continue;
            consider(node, (mn + mx) * 0.5f);
        }
    }
    if (lighting && m_showAudioRoomGizmos) {
        // Audio rooms: pick by the OBB's center (the same shape decode
        // the gizmo draws).
        for (const tour::AudioRoomRow& _row : scene.tables.audioRooms) {
            const ::tour::NodeId node = _row.node;
            if (node >= scene.globalTransform.size())
                continue;
            const tour::SpatialVolumeBox box =
                tour::VolumeBoxFromGlobalTransform(scene.globalTransform[node]);
            if (!box.Valid())
                continue;
            consider(node, box.center);
        }
    }
    if (m_showCubemapGizmos) {
        for (const CubemapRow& _row : scene.tables.cubemaps) {
            const ::tour::NodeId node = _row.node;
            const auto& def = _row.cubemap;
            (void)def;
            if (node >= scene.globalTransform.size())
                continue;
            consider(node, glm::vec3(scene.globalTransform[node][3]));
        }
    }
    if (!lighting)
        return found ? std::optional<PickHit>(best) : std::nullopt;
    // Locators: bare transform nodes (the teal crosses in the gizmo
    // pass — see IsLocatorNode). Click-to-select like the light
    // markers; the 14 px threshold matches.
    for (uint32_t node = 0; node < scene.hierarchy.size(); ++node) {
        if (!::tour::IsNodeAlive(scene, node))
            continue; // retired slot (Epoch 6b): a hole, not a locator
        if (!IsLocatorNode(scene, node))
            continue;
        if (node >= scene.globalTransform.size())
            continue;
        consider(node, glm::vec3(scene.globalTransform[node][3]));
    }
    if (!found)
        return std::nullopt;
    return best;
}

std::optional<EditorApp::SubHit> EditorApp::PickSubObject(int vpIdx,
                                                          float mouseX,
                                                          float mouseY,
                                                          smvk::Extent2D extent) const {
    // Brute-force triangle walk (no acceleration structures, per request):
    // closest triangle under the cursor + nearest of its 3 verts.
    if (!m_world || m_world->m_hierarchy.hierarchy.empty())
        return std::nullopt;
    glm::vec3 origin;
    const glm::mat4 viewProj = m_viewports[std::clamp(vpIdx, 0, kMaxViewports - 1)].viewProj;
    const glm::vec3 dir = MouseRay(mouseX, mouseY, extent, viewProj, origin);
    SubHit best{};
    float bestT = FLT_MAX;
    bool found = false;
    const tour::IteratorFlags req = tour::IteratorFlags(tour::IteratorFlagBit_Renderable |
                                                        tour::IteratorFlagBit_StaticVertexFmt);
    m_world->forEachRenderItem(req, [&](const tour::World::RenderItem& item) {
        if (!::tour::IsVisibleNode(m_world->m_hierarchy, int(item.node)))
            return;
        tour::StaticMesh* mesh = m_world->GetMesh(item.mesh);
        if (!mesh)
            return;
        const glm::mat4& model = m_world->m_hierarchy.globalTransform[item.node];
        glm::vec3 c;
        float r = 0.0f;
        smvk::MeshBoundsToWorld(model, mesh->geometry.aabbMin, mesh->geometry.aabbMax, c, r);
        const glm::vec3 oc = c - origin;
        const float tca = glm::dot(oc, dir);
        if (tca < 0.0f && glm::dot(oc, oc) > r * r)
            return;
        if (glm::dot(oc, oc) - tca * tca > r * r)
            return;
        if (found && tca - r >= bestT)
            return;
        const tour::MeshData* up = MeshUploadOf(item.mesh);
        if (!up || up->vertices.empty() || up->indices.empty())
            return; // no exact geometry: no sub-object info
        const size_t vcount = up->vertices.size();
        auto vAt = [&](uint32_t idx, glm::vec3& out) {
            if (idx >= vcount)
                return false;
            out = glm::vec3(model * glm::vec4(up->vertices[idx].pos, 1.0f));
            return true;
        };
        const size_t tcount = up->indices.size() / 3;
        for (size_t t = 0; t < tcount; ++t) {
            const uint32_t ix[3] = {
                up->indices[t * 3 + 0], up->indices[t * 3 + 1], up->indices[t * 3 + 2]};
            glm::vec3 a, b, cc;
            if (!vAt(ix[0], a) || !vAt(ix[1], b) || !vAt(ix[2], cc))
                continue;
            const float th = RayTri(origin, dir, a, b, cc);
            if (th > 0.0f && th < bestT) {
                bestT = th;
                best.node = item.node;
                best.tri = uint32_t(t);
                const glm::vec3 hit = origin + dir * th;
                float d0 = glm::distance(hit, a);
                float d1 = glm::distance(hit, b);
                float d2 = glm::distance(hit, cc);
                best.vert = (d0 <= d1 && d0 <= d2) ? ix[0] : (d1 <= d2) ? ix[1] : ix[2];
                best.pos = hit;
                found = true;
            }
        }
    });
    if (!found)
        return std::nullopt;
    return best;
}

void EditorApp::ApplySubSelection(const SubHit& h) {
    if (h.node == UINT32_MAX)
        return;
    SetSelection(h.node);
    m_revealNode = h.node;
    if (m_selMode == SelMode::Face) {
        m_selFaceNode = h.node;
        m_selFaceTri = h.tri;
        m_selFacePos = h.pos;
        m_selVertNode = UINT32_MAX;
        m_selVertIdx = UINT32_MAX;
        Log("Face select: node " + std::to_string(h.node) + " tri " + std::to_string(h.tri));
    } else if (m_selMode == SelMode::Vertex) {
        m_selVertNode = h.node;
        m_selVertIdx = h.vert;
        m_selVertPos = h.pos;
        m_selFaceNode = UINT32_MAX;
        m_selFaceTri = UINT32_MAX;
        Log("Vertex select: node " + std::to_string(h.node) + " vert " + std::to_string(h.vert));
    } else {
        ClearSubSelection();
    }
}

bool EditorApp::SelectedFaceUvs(glm::vec2 outUv[3], ViewMode mode) const {
    if (m_selFaceNode == UINT32_MAX || m_selFaceTri == UINT32_MAX)
        return false;
    const tour::MeshData* up = NodeMeshUpload(m_selFaceNode);
    if (!up || m_selFaceTri >= up->indices.size() / 3)
        return false;
    const bool lightmap = (mode == ViewMode::FlatUv1);
    const uint32_t ix[3] = {up->indices[size_t(m_selFaceTri) * 3 + 0],
                            up->indices[size_t(m_selFaceTri) * 3 + 1],
                            up->indices[size_t(m_selFaceTri) * 3 + 2]};
    for (int k = 0; k < 3; ++k) {
        if (ix[k] >= up->vertices.size())
            return false;
        outUv[k] = lightmap ? up->vertices[ix[k]].texCoord2 : up->vertices[ix[k]].texCoord;
    }
    return true;
}

bool EditorApp::SelectedFaceWorld(glm::vec3 outW[3]) const {
    // World positions of the selected triangle (brute-force read, no
    // acceleration structures; selection only, never edited).
    if (m_selFaceNode == UINT32_MAX || m_selFaceTri == UINT32_MAX || !m_world ||
        m_selFaceNode >= m_world->m_hierarchy.hierarchy.size())
        return false;
    const tour::MeshData* up = NodeMeshUpload(m_selFaceNode);
    if (!up || m_selFaceTri >= up->indices.size() / 3)
        return false;
    const uint32_t ix[3] = {up->indices[size_t(m_selFaceTri) * 3 + 0],
                            up->indices[size_t(m_selFaceTri) * 3 + 1],
                            up->indices[size_t(m_selFaceTri) * 3 + 2]};
    const glm::mat4& model = m_world->m_hierarchy.globalTransform[m_selFaceNode];
    for (int k = 0; k < 3; ++k) {
        if (ix[k] >= up->vertices.size())
            return false;
        outW[k] = glm::vec3(model * glm::vec4(up->vertices[ix[k]].pos, 1.0f));
    }
    return true;
}

bool EditorApp::SelectedVertWorld(glm::vec3& outW) const {
    if (m_selVertNode == UINT32_MAX || m_selVertIdx == UINT32_MAX || !m_world ||
        m_selVertNode >= m_world->m_hierarchy.hierarchy.size())
        return false;
    const tour::MeshData* up = NodeMeshUpload(m_selVertNode);
    if (!up || m_selVertIdx >= up->vertices.size())
        return false;
    outW = glm::vec3(m_world->m_hierarchy.globalTransform[m_selVertNode] *
                     glm::vec4(up->vertices[m_selVertIdx].pos, 1.0f));
    return true;
}

bool EditorApp::SelectedVertUv(glm::vec2& outUv, ViewMode mode) const {
    if (m_selVertNode == UINT32_MAX || m_selVertIdx == UINT32_MAX)
        return false;
    const tour::MeshData* up = NodeMeshUpload(m_selVertNode);
    if (!up || m_selVertIdx >= up->vertices.size())
        return false;
    outUv = (mode == ViewMode::FlatUv1) ? up->vertices[m_selVertIdx].texCoord2
                                        : up->vertices[m_selVertIdx].texCoord;
    return true;
}

} // namespace editor

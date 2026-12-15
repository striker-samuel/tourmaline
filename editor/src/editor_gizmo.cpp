// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Selection gizmo: screen-space axis handles drawn as debug lines +
// mouse interaction (translate/rotate/scale). Rotate/scale work in the
// node's LOCAL frame, translate in WORLD axes (noted in the overlay).

#include "editor_app.h"
#include "editor_gizmo_rotation.h"
#include "editor_transform_trs.h"
#include <Engine/Renderer/vertex_layouts.h>

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/matrix_decompose.hpp>

#include <Engine/Renderer/mesh.h>
#include <Engine/Scene/spatial_volume.h> // the shared OBB decode (audio rooms)

namespace editor {
namespace {

struct LineBatch {
    glm::vec4 color{1, 1, 1, 1};
    bool depthTest = false; // grid wires: occluded by geometry
    std::vector<smvk::DebugLineVertex> verts;
};

glm::vec2 ToScreen(const glm::vec3& w, const glm::mat4& vp, smvk::Extent2D extent) {
    const glm::vec4 c = vp * glm::vec4(w, 1.0f);
    const float inv = (std::fabs(c.w) > 1e-9f) ? 1.0f / c.w : 0.0f;
    return glm::vec2((c.x * inv * 0.5f + 0.5f) * float(extent.width),
                     (c.y * inv * 0.5f + 0.5f) * float(extent.height));
}

float DistPointSeg(glm::vec2 p, glm::vec2 a, glm::vec2 b) {
    const glm::vec2 ab = b - a;
    const float len2 = glm::dot(ab, ab);
    const float t = (len2 > 1e-9f) ? std::clamp(glm::dot(p - a, ab) / len2, 0.0f, 1.0f) : 0.0f;
    return glm::length(p - (a + ab * t));
}

// Point in convex screen-space quad (same-side test, edge-inclusive
// so glancing-angle thin quads stay grabbable) — plane-handle picking.
bool PointInQuad(glm::vec2 p, glm::vec2 q0, glm::vec2 q1, glm::vec2 q2, glm::vec2 q3) {
    auto side = [](glm::vec2 a, glm::vec2 b, glm::vec2 c) {
        return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    };
    const float s0 = side(q0, q1, p), s1 = side(q1, q2, p);
    const float s2 = side(q2, q3, p), s3 = side(q3, q0, p);
    return (s0 >= 0.0f && s1 >= 0.0f && s2 >= 0.0f && s3 >= 0.0f) ||
           (s0 <= 0.0f && s1 <= 0.0f && s2 <= 0.0f && s3 <= 0.0f);
}

void AddCircle(LineBatch& b,
               const glm::vec3& center,
               const glm::vec3& u,
               const glm::vec3& v,
               float r,
               int segs = 48) {
    for (int i = 0; i < segs; ++i) {
        const float a0 = float(i) / segs * 6.2831853f;
        const float a1 = float(i + 1) / segs * 6.2831853f;
        b.verts.push_back({center + u * std::cos(a0) * r + v * std::sin(a0) * r});
        b.verts.push_back({center + u * std::cos(a1) * r + v * std::sin(a1) * r});
    }
}

// Wire box from the 8 corners (OBB: the GI volume authoring box carries
// the node's rotation — same 12 edges, rotated corners). Corner layout
// is BIT-ENCODED (i&1 = +axis0, i&2 = +axis1, i&4 = +axis2), so the
// edge table is the hypercube set: every pair differs in EXACTLY ONE
// bit (a spatial box edge — never a face diagonal).
void AddBoxCorners(LineBatch& b, const glm::vec3 c[8]) {
    static const int e[12][2] = {{0, 1},
                                 {2, 3},
                                 {4, 5},
                                 {6, 7},
                                 {0, 2},
                                 {1, 3},
                                 {4, 6},
                                 {5, 7},
                                 {0, 4},
                                 {1, 5},
                                 {2, 6},
                                 {3, 7}};
    for (auto& k : e) {
        b.verts.push_back({c[k[0]]});
        b.verts.push_back({c[k[1]]});
    }
}

void AddBox(LineBatch& b, const glm::vec3& mn, const glm::vec3& mx) {
    glm::vec3 c[8];
    for (int i = 0; i < 8; ++i)
        c[i] = glm::vec3((i & 1) ? mx.x : mn.x, (i & 2) ? mx.y : mn.y, (i & 4) ? mx.z : mn.z);
    AddBoxCorners(b, c);
}

// Wire diamond (octahedron edges): symbolic marker core for lights.
void AddDiamond(LineBatch& b, const glm::vec3& p, float s) {
    const glm::vec3 t = p + glm::vec3(0, s, 0);
    const glm::vec3 bo = p - glm::vec3(0, s, 0);
    const glm::vec3 e[4] = {p + glm::vec3(s, 0, 0),
                            p + glm::vec3(0, 0, s),
                            p - glm::vec3(s, 0, 0),
                            p - glm::vec3(0, 0, s)};
    for (int i = 0; i < 4; ++i) {
        b.verts.push_back({t});
        b.verts.push_back({e[i]});
        b.verts.push_back({bo});
        b.verts.push_back({e[i]});
    }
}

// Wire arrowhead: 4-sided pyramid with apex at `tip`, axis `ax`
// (unit), base `len` behind the tip, base half-width `r`.
void AddArrowHead(LineBatch& b, const glm::vec3& tip, const glm::vec3& ax, float len, float r) {
    const glm::vec3 bc = tip - ax * len;
    glm::vec3 u = std::fabs(ax.y) < 0.9f ? glm::cross(ax, glm::vec3(0, 1, 0))
                                         : glm::cross(ax, glm::vec3(1, 0, 0));
    u = glm::normalize(u);
    const glm::vec3 v = glm::cross(ax, u);
    glm::vec3 c[4];
    for (int i = 0; i < 4; ++i) {
        const float a = float(i) / 4 * 6.2831853f + 0.7853982f;
        c[i] = bc + (u * std::cos(a) + v * std::sin(a)) * r;
    }
    for (int i = 0; i < 4; ++i) {
        b.verts.push_back({tip});
        b.verts.push_back({c[i]});
        b.verts.push_back({c[i]});
        b.verts.push_back({c[(i + 1) % 4]});
    }
}

namespace {
// Small plain-data bundle so the grid builder stays file-local (the
// editor app owns the actual settings).
struct EditorAppViewGizmo {
    float cellSize = 1.0f;
    int extentCells = 40;
};
} // namespace

// Ground grid (XZ plane at y = 0): minor lines every m_gridSize, a
// stronger major line every 5 cells, axis-colored X/Z through the
// origin. Vertices are cheap enough to rebuild per frame alongside the
// other gizmo batches.
static void AddGrid(LineBatch& minor, LineBatch& major, const EditorAppViewGizmo& cfg) {
    const float cell = cfg.cellSize;
    const int n = int(cfg.extentCells);
    // Minor grid (both directions), skipping the axis lines.
    for (int i = -n; i <= n; ++i) {
        const float v = float(i) * cell;
        if (i % 5 == 0)
            continue; // major lines below
        minor.verts.push_back({glm::vec3(-float(n) * cell, 0.0f, v)});
        minor.verts.push_back({glm::vec3(float(n) * cell, 0.0f, v)});
        minor.verts.push_back({glm::vec3(v, 0.0f, -float(n) * cell)});
        minor.verts.push_back({glm::vec3(v, 0.0f, float(n) * cell)});
    }
    for (int i = -n; i <= n; i += 5) {
        const float v = float(i) * cell;
        major.verts.push_back({glm::vec3(-float(n) * cell, 0.0f, v)});
        major.verts.push_back({glm::vec3(float(n) * cell, 0.0f, v)});
        major.verts.push_back({glm::vec3(v, 0.0f, -float(n) * cell)});
        major.verts.push_back({glm::vec3(v, 0.0f, float(n) * cell)});
    }
}

glm::vec3 GizmoOrigin(const ::tour::transformhierarchy::TransformHierarchy& scene, uint32_t node) {
    return glm::vec3(scene.globalTransform[node][3]);
}

} // namespace

glm::vec3 EditorApp::GizmoPivotPoint() {
    // Per m_gizmoPivot: the node origin (as before), the selection's
    // subtree AABB center, or — MULTI-SELECT — the combined AABB center
    // of EVERY selected subtree (the local-pivot feature: transforms
    // act about the whole selection's bb center; falls back through
    // the primary's bounds to the origin without mesh bounds).
    if (m_gizmoPivot == GizmoPivot::BoundsCenter && m_world && m_selected != UINT32_MAX &&
        m_selected < m_world->m_hierarchy.hierarchy.size()) {
        glm::vec3 c;
        if (SelectionPivotCenter(c))
            return c;
        if (m_selection.size() > 1) {
            glm::vec3 pc;
            float pr = 0.0f;
            if (SelectionBounds(pc, pr))
                return pc;
        }
    }
    return GizmoOrigin(m_world->m_hierarchy, m_selected);
}

void EditorApp::ApplyMultiDragTranslate() {
    // Multi-select translate: the SAME world delta rides every other
    // selected node (the primary's local delta -> world through its
    // parent, -> each node's parent frame; same inverse-parent
    // approximation the single-node path uses).
    if (m_dragMulti.empty() || !m_world)
        return;
    const int p = m_world->m_hierarchy.hierarchy[m_selected].parent;
    const glm::mat4 pw = (p >= 0) ? m_world->m_hierarchy.globalTransform[size_t(p)] : glm::mat4(1.0f);
    const glm::vec3 dW = glm::vec3(pw * glm::vec4(m_dragCurT - m_dragBaseT, 0.0f));
    for (const auto& ms : m_dragMulti) {
        glm::vec3 t = ms.t;
        const glm::mat3 p3(ms.parentWorld);
        if (std::fabs(glm::determinant(p3)) > 1e-12f)
            t = ms.t + glm::vec3(glm::inverse(ms.parentWorld) * glm::vec4(dW, 0.0f));
        WriteLocalTRS(ms.node, t, ms.r, ms.s);
    }
}

void EditorApp::ApplyMultiDragRotate() {
    // Multi-select rotate: the SAME world rotation delta rides every
    // other selected node (the primary's qNew * inv(qBase)); per node
    // -> its parent frame + its own pivot compensation (the whole
    // selection rotates about the SHARED pivot).
    if (m_dragMulti.empty() || !m_world)
        return;
    // Convert the primary's parent-local rotation delta into a WORLD
    // delta, then map it to each other node's parent frame. Do not
    // quaternion-cast a scaled matrix: that is not a pure rotation.
    const int primaryParent = m_world->m_hierarchy.hierarchy[m_selected].parent;
    glm::vec3 pt(0.0f), pr(0.0f), ps(1.0f);
    if (primaryParent >= 0)
        transform::ReadLocalTRS(m_world->m_hierarchy.globalTransform[size_t(primaryParent)], pt, pr, ps);
    const glm::quat primaryParentQ = gizmo_rotation::Orientation(pr);
    const glm::quat primaryDelta = gizmo_rotation::LocalDelta(m_dragBaseR, m_dragCurR);
    const glm::quat worldDelta = primaryParentQ * primaryDelta * glm::inverse(primaryParentQ);
    for (const auto& ms : m_dragMulti) {
        glm::vec3 parentT, parentR, parentS;
        transform::ReadLocalTRS(ms.parentWorld, parentT, parentR, parentS);
        const glm::quat parentQ = gizmo_rotation::Orientation(parentR);
        const glm::quat delta = gizmo_rotation::InFrame(worldDelta, parentQ);
        const glm::quat localQ = delta * gizmo_rotation::Orientation(ms.r);
        const glm::vec3 r = glm::degrees(glm::eulerAngles(localQ));
        const glm::vec3 t = gizmo_rotation::RotatePosition(ms.t, ms.pivotP, delta);
        WriteLocalTRS(ms.node, t, r, ms.s);
    }
}

void EditorApp::ApplyMultiDragScaleUniform(float ratio) {
    // Multi-select uniform scale: the same factor rides every other
    // selected node, with its own pivot compensation (the whole
    // selection scales about the SHARED pivot).
    if (m_dragMulti.empty() || !m_world)
        return;
    for (const auto& ms : m_dragMulti) {
        const glm::vec3 s = ms.s * ratio;
        const glm::vec3 t = ms.pivotP + ratio * (ms.t - ms.pivotP);
        WriteLocalTRS(ms.node, t, ms.r, s);
    }
}

void EditorApp::RecordGizmo(smvk::CommandBuffer& cmd,
                            const smvk::FrameContext& fc,
                            const smvk::PassData& pd) {
    auto* self = static_cast<EditorApp*>(const_cast<void*>(pd.config));
    const GizmoFrame& f = fc.rg->FrameData().Get<GizmoFrame>(pd.frameSlot);
    if (self->m_gizmoLines.empty() || self->m_lineProgram.shaderCount != 2)
        return;
    const smvk::RasterSettings raster{.cullMode = smvk::CullMode::None};
    cmd.BindVertexBuffer(self->m_gizmoLines, 0, 0);
    bool depthPipeline = false;
    bool drewAny = false;
    for (const auto& r : f.ranges) {
        // Rebind the pipeline only when the depth mode changes
        // (grid wires = depth-tested, helpers = on top).
        if (r.depthTest != depthPipeline || drewAny == false) {
            depthPipeline = r.depthTest;
            if (depthPipeline)
                cmd.BindRenderPipeline(
                    self->m_lineProgram,
                    ::tour::vertex_layouts::DebugLine,
                    smvk::DepthSettings{.depthFunc = smvk::CompareOp::GreaterEqual,
                                        .writeEnable = false,
                                        .depthTestEnable = true},
                    smvk::StencilSettings{},
                    smvk::BlendSettings{},
                    smvk::MSAASettings{},
                    raster,
                    smvk::PrimitiveTopology::LineList);
            else
                cmd.BindRenderPipeline(
                    self->m_lineProgram,
                    ::tour::vertex_layouts::DebugLine,
                    smvk::DepthSettings{.depthFunc = smvk::CompareOp::Always,
                                        .writeEnable = false,
                                        .depthTestEnable = false},
                    smvk::StencilSettings{},
                    smvk::BlendSettings{},
                    smvk::MSAASettings{},
                    raster,
                    smvk::PrimitiveTopology::LineList);
        }
        engine::LineDebugPush lp{};
        std::memcpy(lp.viewProj, glm::value_ptr(f.vpViewProj), sizeof(lp.viewProj));
        lp.color[0] = r.color.x;
        lp.color[1] = r.color.y;
        lp.color[2] = r.color.z;
        lp.color[3] = r.color.w;
        cmd.PushConstants(0, sizeof(lp), &lp, smvk::ShaderStage::All);
        cmd.Draw(r.count, 1, r.first, 0);
        drewAny = true;
    }
}

void EditorApp::RecordGizmoPass(smvk::LogicalImageViewHandle swapView,
                                tour::DebugDrawList* debugOutput) {
    if (!m_world || (!debugOutput && swapView.empty()))
        return;
    if (!debugOutput && m_lineProgram.shaderCount != 2)
        return;
    SetupDefaultCameras();
    std::vector<LineBatch> batches;
    // MODAL-MODE GIZMO FOCUS: LIGHTING concentrates the viewport on the
    // light authoring set — light markers (sun/point/spot), convex GI
    // volumes and cubemap pins show ONLY here, so LAYOUT stays on the
    // object set (meshes/cameras/grid). Cameras and the ground grid step
    // aside in LIGHTING so the light reads dominate the frame; the
    // View-menu toggles stay live in both and gate the kinds inside
    // LIGHTING mode.
    const bool lightingFocus = m_mode == EditorMode::Lighting;
    // MODAL LIGHT SET: light markers, convex GI volumes and cubemap pins
    // belong to LIGHTING mode (the light-authoring viewport) — LAYOUT
    // stays on the object set (meshes/cameras/grid). The View-menu
    // toggles below are the per-kind master switches INSIDE that mode.
    const bool lightSetVisible = lightingFocus;
    // Ground grid (XZ at y = 0): minor + major cells; the translate snap
    // step equals the cell size (Shift-drag). Editor-drawn, depth-tested
    // against the editor pass's own depth.
    if (m_showGrid && !lightingFocus) {
        EditorAppViewGizmo cfg{};
        cfg.cellSize = std::max(m_gridSize, 0.01f);
        cfg.extentCells = int(std::clamp<uint32_t>(m_gridExtent, 2, 512));
        LineBatch minor, major;
        minor.color = glm::vec4(0.32f, 0.34f, 0.38f, 1.0f);
        minor.depthTest = true; // grid: hidden behind geometry
        major.color = glm::vec4(0.45f, 0.47f, 0.52f, 1.0f);
        major.depthTest = true;
        AddGrid(minor, major, cfg);
        if (!minor.verts.empty())
            batches.push_back(std::move(minor));
        if (!major.verts.empty())
            batches.push_back(std::move(major));
    }
    // Light markers: one small distance-scaled diamond per light node
    // (sun = yellow + emission arrow, point = orange, spot = cyan +
    // cone), LIGHTING mode only — light nodes carry no mesh to click.
    // Flat-UV wires live in the UV editor window (its own record pass
    // with the window's zoom/pan) — never in viewport gizmo batches.
    if (lightSetVisible && m_showLightGizmos && !m_world->m_hierarchy.tables.lights.empty()) {
        const glm::vec3 eye = EditorCamEye(ActiveCam());
        for (const ::tour::transformhierarchy::LightRow& _row : m_world->m_hierarchy.tables.lights) {
            const ::tour::transformhierarchy::NodeId node = _row.node;
            const auto& li = _row.light;
            if (node >= m_world->m_hierarchy.hierarchy.size() ||
                node >= m_world->m_hierarchy.globalTransform.size())
                continue;
            glm::vec3 aimWs(0.0f);
            const ::tour::transformhierarchy::SceneLight* l = FindNodeLight(node, &aimWs);
            if (!l)
                continue;
            const glm::vec3 p = glm::vec3(m_world->m_hierarchy.globalTransform[node][3]);
            float s = glm::distance(eye, p) * 0.045f;
            if (!(s > 1e-5f))
                continue;
            if (node == m_selected)
                s *= 1.6f; // selected marker reads bigger
            LineBatch b;
            if (l->type == ::tour::transformhierarchy::SceneLight::Type::Directional) {
                b.color = glm::vec4(1.0f, 0.85f, 0.3f, 1.0f);
                AddDiamond(b, p, s);
                if (glm::length(aimWs) > 1e-6f) {
                    const glm::vec3 tip = p + aimWs * s * 3.0f;
                    b.verts.push_back({p});
                    b.verts.push_back({tip - aimWs * s * 0.66f});
                    AddArrowHead(b, tip, aimWs, s * 0.66f, s * 0.18f);
                }
            } else if (l->type == ::tour::transformhierarchy::SceneLight::Type::Spot) {
                b.color = glm::vec4(0.3f, 0.85f, 1.0f, 1.0f);
                AddDiamond(b, p, s);
                glm::vec3 ax = glm::length(aimWs) > 1e-6f ? aimWs : glm::vec3(0, -1, 0);
                const float outer = std::clamp(l->outerConeAngle, 0.05f, 1.4f);
                glm::vec3 u = std::fabs(ax.y) < 0.9f ? glm::cross(ax, glm::vec3(0, 1, 0))
                                                     : glm::cross(ax, glm::vec3(1, 0, 0));
                u = glm::normalize(u);
                const glm::vec3 v = glm::cross(ax, u);
                // Draw a geometrically correct cone: outer angle is
                // measured from the aim axis, so radius = depth * tan(angle).
                // Selected spots show their actual finite reach; idle spots
                // remain compact so a large scene stays readable.
                const float len = node == m_selected && l->range > 0.0f ? l->range : s * 2.5f;
                const float radius = len * std::tan(outer);
                for (int i = 0; i < 8; ++i) {
                    const float a = float(i) / 8 * 6.2831853f;
                    const glm::vec3 rim =
                        p + ax * len + (u * std::cos(a) + v * std::sin(a)) * radius;
                    b.verts.push_back({p});
                    b.verts.push_back({rim});
                }
                AddCircle(b, p + ax * len, u, v, radius, 48);
                if (node == m_selected && l->innerConeAngle > 0.0f) {
                    LineBatch inner;
                    inner.color = glm::vec4(0.25f, 0.65f, 0.9f, 1.0f);
                    AddCircle(inner,
                              p + ax * len,
                              u,
                              v,
                              len * std::tan(std::min(l->innerConeAngle, outer)),
                              48);
                    batches.push_back(std::move(inner));
                }
            } else {
                b.color = glm::vec4(1.0f, 0.55f, 0.2f, 1.0f);
                AddDiamond(b, p, s);
            }
            if (node == m_selected && l->range > 0.0f && l->type != ::tour::transformhierarchy::SceneLight::Type::Directional)
                AddCircle(b, p, glm::vec3(1, 0, 0), glm::vec3(0, 0, 1), l->range, 48);
            if (!b.verts.empty())
                batches.push_back(std::move(b));
        }
    }
    // Locator markers: one distance-scaled 3-axis cross per bare
    // transform node (no mesh/light/camera/etc — see IsLocatorNode).
    // The cross reads as "a named anchor point" (the Maya locator look)
    // — it is the click target and the world-position marker for game
    // code anchors (spawn points, trigger zones, patrol markers).
    // LIGHTING mode only — locators carry no mesh to raycast.
    if (lightSetVisible && m_world && m_world->m_hierarchy.hierarchy.size() > 0) {
        const glm::vec3 eye = EditorCamEye(ActiveCam());
        const ::tour::transformhierarchy::TransformHierarchy& scene = m_world->m_hierarchy;
        for (uint32_t node = 0; node < scene.hierarchy.size(); ++node) {
            if (!::tour::transformhierarchy::IsNodeAlive(scene, node))
                continue; // retired slot (Epoch 6b): a hole, not a locator
            if (!IsLocatorNode(scene, node))
                continue;
            if (node >= scene.globalTransform.size())
                continue;
            if (!::tour::transformhierarchy::IsVisibleNode(scene, int(node)))
                continue;
            const glm::vec3 p = glm::vec3(scene.globalTransform[node][3]);
            float s = glm::distance(eye, p) * 0.03f;
            if (!(s > 1e-5f))
                continue;
            if (node == m_selected)
                s *= 1.6f; // selected marker reads bigger
            LineBatch b;
            // Teal cross — distinct from the light diamonds and the
            // gizmo axis colors.
            b.color = (node == m_selected) ? glm::vec4(0.4f, 1.0f, 0.9f, 1.0f)
                                           : glm::vec4(0.2f, 0.8f, 0.7f, 1.0f);
            // 3-axis cross (X/Z horizontal, Y vertical) — the position
            // reads at a glance from any view angle.
            b.verts.push_back({p - glm::vec3(s, 0, 0)});
            b.verts.push_back({p + glm::vec3(s, 0, 0)});
            b.verts.push_back({p - glm::vec3(0, s, 0)});
            b.verts.push_back({p + glm::vec3(0, s, 0)});
            b.verts.push_back({p - glm::vec3(0, 0, s)});
            b.verts.push_back({p + glm::vec3(0, 0, s)});
            if (!b.verts.empty())
                batches.push_back(std::move(b));
        }
    }
    // GI-volume boxes: one X-ray wire box per GI volume node (shape =
    // node translate/scale/ROTATION — an OBB), priority-hued like the GI
    // preview overlay so authored and baked volumes read the same; the
    // selection draws bright. LIGHTING mode only — GI volume nodes carry
    // no mesh to click.
    if (lightSetVisible && m_showGiVolumeGizmos && !m_world->m_hierarchy.tables.giVolumes.empty()) {
        const auto priorityRgb = [](uint32_t priority) {
            // HSV(h, 0.7, 1.0) with h = priority * 0.13 mod 1 (same
            // hue as DrawGiVolumePreviewOverlay's priorityColor).
            const float h = std::fmod(float(priority) * 0.13f, 1.0f);
            const float s = 0.7f, v = 1.0f;
            const float c = v * s;
            const float x = c * (1.0f - std::fabs(std::fmod(h * 6.0f, 2.0f) - 1.0f));
            const float m = v - c;
            float r = 0, g = 0, b = 0;
            const int sector = int(h * 6.0f) % 6;
            if (sector == 0) {
                r = c;
                g = x;
            } else if (sector == 1) {
                r = x;
                g = c;
            } else if (sector == 2) {
                g = c;
                b = x;
            } else if (sector == 3) {
                g = x;
                b = c;
            } else if (sector == 4) {
                r = x;
                b = c;
            } else {
                r = c;
                b = x;
            }
            return glm::vec3(r + m, g + m, b + m);
        };
        for (const ::tour::transformhierarchy::GiVolumeRow& _row : m_world->m_hierarchy.tables.giVolumes) {
            const ::tour::transformhierarchy::NodeId node = _row.node;
            const auto& def = _row.volume;
            glm::vec3 corners[8];
            if (!GiVolumeBoxCorners(node, corners))
                continue;
            LineBatch b;
            b.depthTest = false; // X-ray: author shapes against walls
            if (node == m_selected)
                b.color = glm::vec4(1.0f, 0.9f, 0.3f, 1.0f);
            else
                b.color = glm::vec4(priorityRgb(def.priority), 1.0f);
            AddBoxCorners(b, corners);
            // Center anchor diamond (the box itself has no mesh to
            // click; the marker reads at a glance like light nodes).
            glm::vec3 c(0.0f);
            for (const glm::vec3& k : corners)
                c += k;
            c *= 0.125f;
            glm::vec3 mn(c), mx(c);
            for (const glm::vec3& k : corners) {
                mn = glm::min(mn, k);
                mx = glm::max(mx, k);
            }
            const float s = std::max(glm::length(mx - mn) * 0.02f, 0.05f);
            AddDiamond(b, c, s);
            if (!b.verts.empty())
                batches.push_back(std::move(b));
        }
    }
    // Audio-room boxes (View toggle): one X-ray wire box per
    // AudioRoomRow — the SAME OBB decode as the GI volumes
    // (spatial_volume.h's shared shape math; the placement convention
    // is identical), TEAL to read apart from the GI priority hues
    // (orange/cyan/yellow) and the cubemap magenta; the selection
    // draws bright gold like every other volume kind. Disabled rooms
    // draw dim. LIGHTING mode only — room nodes carry no mesh.
    if (lightSetVisible && m_showAudioRoomGizmos && !m_world->m_hierarchy.tables.audioRooms.empty()) {
        for (const tour::transformhierarchy::AudioRoomRow& _row :
             m_world->m_hierarchy.tables.audioRooms) {
            const ::tour::transformhierarchy::NodeId node = _row.node;
            const auto& def = _row.room;
            if (node >= m_world->m_hierarchy.globalTransform.size())
                continue;
            const tour::transformhierarchy::SpatialVolumeBox box =
                tour::transformhierarchy::VolumeBoxFromGlobalTransform(
                    m_world->m_hierarchy.globalTransform[node]);
            if (!box.Valid())
                continue;
            glm::vec3 corners[8];
            tour::transformhierarchy::SpatialVolumeCorners(box, corners);
            LineBatch b;
            b.depthTest = false; // X-ray: author shapes against walls
            if (node == m_selected)
                b.color = glm::vec4(1.0f, 0.9f, 0.3f, 1.0f);
            else if (def.enabled)
                b.color = glm::vec4(0.2f, 0.85f, 0.8f, 1.0f); // teal
            else
                b.color = glm::vec4(0.2f, 0.85f, 0.8f, 0.25f); // dim
            AddBoxCorners(b, corners);
            glm::vec3 c(0.0f);
            for (const glm::vec3& k : corners)
                c += k;
            c *= 0.125f;
            glm::vec3 mn(c), mx(c);
            for (const glm::vec3& k : corners) {
                mn = glm::min(mn, k);
                mx = glm::max(mx, k);
            }
            const float s = std::max(glm::length(mx - mn) * 0.02f, 0.05f);
            AddDiamond(b, c, s);
            if (!b.verts.empty())
                batches.push_back(std::move(b));
        }
    }
    // A single neutral box for generic Spatial Volumes and triggers
    // without an existing GI/Audio gizmo. Shares spatial_volume.h's
    // OBB convention and avoids superimposed duplicate boxes.
    if (lightSetVisible && m_showGiVolumeGizmos) {
        const ::tour::transformhierarchy::TransformHierarchy& scene = m_world->m_hierarchy;
        for (uint32_t node = 0; node < scene.hierarchy.size(); ++node) {
            if (m_deletedNodes.contains(node) || node >= scene.globalTransform.size() ||
                FindGiVolume(scene, node) || tour::transformhierarchy::FindAudioRoom(scene, node))
                continue;
            const bool hasTrigger =
                tour::transformhierarchy::FindTriggerVolume(scene, node) != nullptr;
            const std::string name = ::tour::transformhierarchy::getNodeName(scene, int(node));
            const bool authoredSpatial = name.rfind("SpatialVolume", 0) == 0;
            if (!hasTrigger && !authoredSpatial)
                continue;
            const auto shape =
                tour::transformhierarchy::VolumeBoxFromGlobalTransform(scene.globalTransform[node]);
            if (!shape.Valid())
                continue;
            glm::vec3 corners[8];
            tour::transformhierarchy::SpatialVolumeCorners(shape, corners);
            LineBatch b;
            b.depthTest = false;
            b.color = (node == m_selected) ? glm::vec4(1.0f, 0.9f, 0.3f, 1.0f)
                      : hasTrigger         ? glm::vec4(1.0f, 0.45f, 0.65f, 1.0f)
                                           : glm::vec4(0.65f, 0.75f, 1.0f, 0.7f);
            AddBoxCorners(b, corners);
            if (!b.verts.empty())
                batches.push_back(std::move(b));
        }
    }
    // Cubemap capture visuals (X-ray batches): a distance-scaled diamond +
    // the influence ring per AUTHORED capture node (position = the node's
    // global translate). Magenta reads apart from lights
    // (orange/cyan/yellow) and GI volumes (priority hues); the selection
    // draws bright. The CHROME-BALL visualization of the LOADED baked
    // captures is the WorldRenderer's lit probe-ball pass (see
    // Rendergraph/probeball.h + the View menu) — not a gizmo: the App
    // renders it inside Main with the scene's depth/IBL.
    // LIGHTING mode only, like the rest of the light set.
    if (lightSetVisible && m_showCubemapGizmos && !m_world->m_hierarchy.tables.cubemaps.empty()) {
        const glm::vec3 eye = EditorCamEye(ActiveCam());
        for (const CubemapRow& _row : m_world->m_hierarchy.tables.cubemaps) {
            const ::tour::transformhierarchy::NodeId node = _row.node;
            const auto& def = _row.cubemap;
            if (node >= m_world->m_hierarchy.hierarchy.size() ||
                node >= m_world->m_hierarchy.globalTransform.size())
                continue;
            const glm::vec3 p = glm::vec3(m_world->m_hierarchy.globalTransform[node][3]);
            float s = glm::distance(eye, p) * 0.035f;
            if (!(s > 1e-5f))
                continue;
            if (node == m_selected)
                s *= 1.6f; // selected marker reads bigger
            LineBatch b;
            b.depthTest = false; // X-ray: pin probes inside geometry
            b.color = (node == m_selected) ? glm::vec4(1.0f, 0.9f, 0.3f, 1.0f)
                                           : glm::vec4(0.9f, 0.3f, 1.0f, 1.0f);
            AddDiamond(b, p, s);
            // The location marker stays visible for picking (X-ray).
            if (!b.verts.empty())
                batches.push_back(std::move(b));
            // Selected influence only: 3 intersecting great circles form a
            // world-space spherical guide; depth testing hides occluded arcs.
            // Keep the guide in a separate batch so the marker remains X-ray.
            if (node == m_selected && def.radius > 0.0f) {
                LineBatch influence;
                influence.depthTest = true;
                influence.color = glm::vec4(1.0f, 0.9f, 0.3f, 0.75f);
                AddCircle(influence, p, glm::vec3(1, 0, 0), glm::vec3(0, 0, 1), def.radius, 48);
                AddCircle(influence, p, glm::vec3(1, 0, 0), glm::vec3(0, 1, 0), def.radius, 48);
                AddCircle(influence, p, glm::vec3(0, 1, 0), glm::vec3(0, 0, 1), def.radius, 48);
                batches.push_back(std::move(influence));
            }
        }
    }
    // Camera frustum markers: one X-ray eye diamond + near/far box per
    // authored camera node (pose = node transform, forward = -Z). Green
    // reads apart from lights (orange/cyan/yellow), GI volumes (priority
    // hues) and cubemaps (magenta); the selection draws bright. Aspect
    // follows the active viewport (schematic when panels disagree).
    // LIGHTING mode steps these aside (the light set owns the viewport).
    if (m_showCameraGizmos && !lightingFocus && !m_world->m_hierarchy.tables.cameras.empty()) {
        const glm::vec3 eye = EditorCamEye(ActiveCam());
        const ViewportRect& ar = m_viewports[m_activeVp].rect;
        const float aspect = ar.h > 0.0f ? ar.w / ar.h : 16.0f / 9.0f;
        for (const ::tour::transformhierarchy::CameraRow& _row : m_world->m_hierarchy.tables.cameras) {
            const ::tour::transformhierarchy::NodeId node = _row.node;
            const auto& ci = _row.camera;
            const ::tour::transformhierarchy::SceneCamera* C = FindNodeCamera(node);
            if (!C || node >= m_world->m_hierarchy.hierarchy.size() ||
                node >= m_world->m_hierarchy.globalTransform.size())
                continue;
            const glm::mat4& G = m_world->m_hierarchy.globalTransform[node];
            const glm::vec3 p = glm::vec3(G[3]);
            glm::vec3 fwd = glm::vec3(G * glm::vec4(0, 0, -1, 0));
            if (!(glm::length(fwd) > 1e-6f))
                continue;
            fwd = glm::normalize(fwd);
            glm::vec3 right = glm::vec3(G * glm::vec4(1, 0, 0, 0));
            if (!(glm::length(right) > 1e-6f))
                right = glm::vec3(1, 0, 0);
            right = glm::normalize(right);
            glm::vec3 up = glm::cross(fwd, right);
            if (!(glm::length(up) > 1e-6f))
                continue;
            up = glm::normalize(up);
            float s = glm::distance(eye, p) * 0.035f;
            if (!(s > 1e-5f))
                continue;
            if (node == m_selected)
                s *= 1.6f; // selected marker reads bigger
            // Frustum extent: half-height at a schematic depth tied to
            // the marker size (depthTest off, so absolute depth is free).
            const float depth = std::max(s * 12.0f, 0.5f);
            float hh = 0.0f;
            if (C->projection == ::tour::transformhierarchy::SceneCamera::Projection::Orthographic) {
                hh = std::max(C->orthoHalfH, 0.01f);
            } else {
                hh = std::tan(glm::radians(std::clamp(C->fovYDeg, 1.0f, 179.0f)) * 0.5f) * depth;
            }
            const float hw = hh * aspect;
            const glm::vec3 fc = p + fwd * depth;
            const glm::vec3 corners[4] = {
                fc + up * hh - right * hw,
                fc + up * hh + right * hw,
                fc - up * hh + right * hw,
                fc - up * hh - right * hw,
            };
            LineBatch b;
            b.depthTest = false; // X-ray: frame cameras inside geometry
            b.color = (node == m_selected) ? glm::vec4(1.0f, 0.9f, 0.3f, 1.0f)
                                           : glm::vec4(0.3f, 1.0f, 0.55f, 1.0f);
            AddDiamond(b, p, s);
            for (int k = 0; k < 4; ++k) {
                b.verts.push_back({p});
                b.verts.push_back({corners[k]});
                b.verts.push_back({corners[k]});
                b.verts.push_back({corners[(k + 1) & 3]});
            }
            if (!b.verts.empty())
                batches.push_back(std::move(b));
        }
    }
    // Build batches: selection box + gizmo axes.
    if (m_selected == UINT32_MAX || m_selected >= m_world->m_hierarchy.hierarchy.size()) {
        // No selection: markers (if any) still draw below.
    } else {
        {
            LineBatch box;
            box.color = glm::vec4(1.0f, 0.9f, 0.2f, 1.0f);
            // Selection box aligned to the SELECTED NODE's frame (an OBB,
            // Maya-style: the box follows the object, not the world axes).
            // The subtree's mesh corners are min/max-ed IN the node's own
            // frame, then the 8 corners transform back through it (raw
            // locals — no import artifact).
            const glm::mat4 frame = m_world->m_hierarchy.globalTransform[m_selected];
            const glm::mat4 invFrame = glm::inverse(frame);
            bool has = false;
            glm::vec3 mn(FLT_MAX), mx(-FLT_MAX);
            // [SELBOX] dev trace (TOURMALINE_SELBOX_TRACE=1): the box-vs-mesh
            // rotation diagnostic — prints the OBB's world corner extents +
            // the frame basis next to the subtree cloud's RAW world AABB.
            // A 90-degree disagreement (box X extent == cloud Z extent with
            // the other axes crossed) = the frame/AABB basis bug class.
            static const bool selboxTrace = std::getenv("TOURMALINE_SELBOX_TRACE") != nullptr;
            static int selboxPrints = 0;
            glm::vec3 wMn(FLT_MAX), wMx(-FLT_MAX);
            std::vector<uint32_t> stack{m_selected};
            std::unordered_set<uint32_t> inSubtree;
            while (!stack.empty()) {
                const uint32_t n = stack.back();
                stack.pop_back();
                if (n >= m_world->m_hierarchy.hierarchy.size() || !inSubtree.insert(n).second)
                    continue;
                for (int c = m_world->m_hierarchy.hierarchy[n].firstChild; c != -1;
                     c = m_world->m_hierarchy.hierarchy[c].nextSibling)
                    stack.push_back((uint32_t)c);
            }
            for (const auto& item : m_world->drawItems) {
                if (!inSubtree.contains(item.node))
                    continue;
                smvk::StaticMesh* m = m_world->GetMesh(item.mesh);
                if (!m)
                    continue;
                const glm::mat4& model = m_world->m_hierarchy.globalTransform[item.node];
                for (int k = 0; k < 8; ++k) {
                    const glm::vec3 corner((k & 1) ? m->geometry.aabbMax.x : m->geometry.aabbMin.x,
                                           (k & 2) ? m->geometry.aabbMax.y : m->geometry.aabbMin.y,
                                           (k & 4) ? m->geometry.aabbMax.z : m->geometry.aabbMin.z);
                    const glm::vec3 w = glm::vec3(model * glm::vec4(corner, 1.0f));
                    if (selboxTrace) {
                        wMn = glm::min(wMn, w);
                        wMx = glm::max(wMx, w);
                    }
                    // Frame-local: min/max in the node's own coordinates.
                    const glm::vec3 q = glm::vec3(invFrame * glm::vec4(w, 1.0f));
                    mn = glm::min(mn, q);
                    mx = glm::max(mx, q);
                    has = true;
                }
            }
            if (has) {
                // The frame's box corners back to world (bit-encoded:
                // k&1 = x, k&2 = y, k&4 = z — AddBoxCorners' layout).
                glm::vec3 c[8];
                for (int k = 0; k < 8; ++k) {
                    const glm::vec3 q(
                        (k & 1) ? mx.x : mn.x, (k & 2) ? mx.y : mn.y, (k & 4) ? mx.z : mn.z);
                    c[k] = glm::vec3(frame * glm::vec4(q, 1.0f));
                }
                if (selboxTrace && selboxPrints < 3 && ++selboxPrints) {
                    glm::vec3 bMn(FLT_MAX), bMx(-FLT_MAX);
                    for (int k = 0; k < 8; ++k) {
                        bMn = glm::min(bMn, c[k]);
                        bMx = glm::max(bMx, c[k]);
                    }
                    const glm::vec3 fx(frame[0]), fy(frame[1]), fz(frame[2]);
                    std::fprintf(stderr,
                                 "[SELBOX] node=%u cloudWorld=(%.2f..%.2f, %.2f..%.2f, "
                                 "%.2f..%.2f) boxWorld=(%.2f..%.2f, %.2f..%.2f, "
                                 "%.2f..%.2f)\n[SELBOX]   frameBasis x=(%.3f,%.3f,%.3f) "
                                 "y=(%.3f,%.3f,%.3f) z=(%.3f,%.3f,%.3f)\n",
                                 m_selected,
                                 wMn.x,
                                 wMx.x,
                                 wMn.y,
                                 wMx.y,
                                 wMn.z,
                                 wMx.z,
                                 bMn.x,
                                 bMx.x,
                                 bMn.y,
                                 bMx.y,
                                 bMn.z,
                                 bMx.z,
                                 fx.x,
                                 fx.y,
                                 fx.z,
                                 fy.x,
                                 fy.y,
                                 fy.z,
                                 fz.x,
                                 fz.y,
                                 fz.z);
                    std::fflush(stderr);
                }
                AddBoxCorners(box, c);
                batches.push_back(std::move(box));
            }
        }

        if (m_transposeEnabled) {
            // An unoccluded, viewport-independent action line. No mesh deformation:
            // it drives the same node TRS and undo commands as the old gizmo.
            if (m_transposeOwner != m_selected) {
                m_transposeOwner = m_selected;
                m_transposeA = GizmoPivotPoint();
                const glm::mat4 invVP = glm::inverse(m_viewports[m_activeVp].viewProj);
                glm::vec3 up = -glm::vec3(invVP[1]);
                if (glm::length(up) < 1e-5f || !std::isfinite(up.x))
                    up = {0, 1, 0};
                else
                    up = glm::normalize(up);
                const float distance = glm::distance(EditorCamEye(ActiveCam()), m_transposeA);
                m_transposeB = m_transposeA + up * std::max(distance * m_gizmoScale * 2.0f, 0.01f);
            }
            const glm::vec3 mid = (m_transposeA + m_transposeB) * 0.5f;
            LineBatch line;
            line.color = {1.0f, 0.82f, 0.16f, 1.0f};
            line.verts.push_back({m_transposeA});
            line.verts.push_back({m_transposeB});
            batches.push_back(std::move(line));
            const glm::vec3 points[3] = {m_transposeA, mid, m_transposeB};
            for (int h = 0; h < 3; ++h) {
                LineBatch handle;
                handle.color = (m_transposeDrag && m_transposeHandle == h)
                                   ? glm::vec4(1, 1, 1, 1)
                                   : (h == 0   ? glm::vec4(1, 0.4f, 0.2f, 1)
                                      : h == 1 ? glm::vec4(1, 0.92f, 0.25f, 1)
                                               : glm::vec4(0.35f, 0.9f, 1, 1));
                const float radius =
                    std::max(glm::distance(EditorCamEye(ActiveCam()), points[h]) * 0.009f, 0.002f);
                AddDiamond(handle, points[h], radius);
                batches.push_back(std::move(handle));
            }
        } else {
            // Gizmo origin = the PIVOT (Q quick menu): the node origin (as
            // before) or the selection's bounds center. Steady while dragging
            // (the snapshot pivot, so rings/handles don't wobble).
            glm::vec3 O =
                (m_gizmoDragging && m_gizmoAxis >= 0) ? m_dragNodeOrigin : GizmoPivotPoint();
            const float dist = glm::distance(EditorCamEye(ActiveCam()), O);
            // Configurable gizmo size (m_gizmoScale, default half the original
            // 0.14 factor); tiny floors keep the handles clickable.
            const float s = std::max(dist * m_gizmoScale, 1e-4f);
            const glm::mat4& global = m_world->m_hierarchy.globalTransform[m_selected];
            const glm::vec3 axesW[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
            // The LOCAL frame = the node's own world basis. Imported chains keep
            // RAW locals (the coordFix basis rides the chain's TOP node only),
            // so an axis-aligned mesh shows axis-aligned handles — no import
            // artifact to un-apply.
            glm::vec3 axesL[3];
            for (int i = 0; i < 3; ++i) {
                axesL[i] = glm::normalize(glm::vec3(global * glm::vec4(axesW[i], 0.0f)));
                if (!std::isfinite(axesL[i].x))
                    axesL[i] = axesW[i];
            }
            // Handle orientation (Q quick menu, World default): Local aligns to
            // the node's world-rotated axes; World to the scene axes. SCALE is
            // always local (per-axis world scaling of a rotated node has no
            // TRS form).
            const bool useLocal =
                (m_gizmoMode == GizmoMode::Scale) || (m_gizmoSpace == GizmoSpace::Local);
            const glm::vec3* axesG = useLocal ? axesL : axesW;
            const glm::vec4 axisColors[3] = {
                {1, 0.25f, 0.25f, 1}, {0.3f, 1, 0.3f, 1}, {0.35f, 0.5f, 1, 1}};
            for (int i = 0; i < 3; ++i) {
                const glm::vec3 ax = axesG[i];
                LineBatch b;
                b.color =
                    (m_gizmoDragging && m_gizmoAxis == i) ? glm::vec4(1, 1, 0, 1) : axisColors[i];
                if (m_gizmoMode == GizmoMode::Rotate) {
                    const glm::vec3 u =
                        glm::normalize(std::fabs(ax.y) < 0.9f ? glm::cross(ax, glm::vec3(0, 1, 0))
                                                              : glm::cross(ax, glm::vec3(1, 0, 0)));
                    const glm::vec3 v = glm::cross(ax, u);
                    AddCircle(b, O, u, v, s);
                } else if (m_gizmoMode == GizmoMode::Translate) {
                    // Maya-style arrow: shaft + wire pyramid head at the tip.
                    const glm::vec3 tip = O + ax * s;
                    b.verts.push_back({O});
                    b.verts.push_back({tip - ax * s * 0.22f});
                    AddArrowHead(b, tip, ax, s * 0.22f, s * 0.06f);
                } else {
                    // Maya-style scale: shaft + wire cube handle at the tip.
                    const glm::vec3 tip = O + ax * s;
                    b.verts.push_back({O});
                    b.verts.push_back({tip});
                    const glm::vec3 h(s * 0.055f);
                    AddBox(b, tip - h, tip + h);
                }
                batches.push_back(std::move(b));
            }
            if (m_gizmoMode != GizmoMode::Rotate) {
                // Plane handles (two-axis drags): wire quads spanned by each
                // axis pair at 0.35*s, tinted by the FIXED (normal) axis —
                // the axis that does not move. Frame: axesG (the space
                // option; scale is local per the rule above).
                const float qd = s * 0.35f;
                for (int n = 0; n < 3; ++n) {
                    const int a = (n + 1) % 3, b = (n + 2) % 3;
                    const glm::vec3 axA = axesG[a];
                    const glm::vec3 axB = axesG[b];
                    LineBatch pb;
                    pb.color = (m_gizmoDragging && m_gizmoAxis == 3 + n) ? glm::vec4(1, 1, 0, 1)
                                                                         : axisColors[n];
                    const glm::vec3 p00 = O;
                    const glm::vec3 p10 = O + axA * qd;
                    const glm::vec3 p11 = O + axA * qd + axB * qd;
                    const glm::vec3 p01 = O + axB * qd;
                    pb.verts.push_back({p00});
                    pb.verts.push_back({p10});
                    pb.verts.push_back({p10});
                    pb.verts.push_back({p11});
                    pb.verts.push_back({p11});
                    pb.verts.push_back({p01});
                    pb.verts.push_back({p01});
                    pb.verts.push_back({p00});
                    batches.push_back(std::move(pb));
                }
            }
            if (m_gizmoMode != GizmoMode::Rotate) {
                // Uniform center cube: all three axes at once (translate =
                // full 3D move, scale = uniform factor). Idle light gray,
                // yellow while dragged.
                LineBatch cb;
                cb.color = (m_gizmoDragging && m_gizmoAxis == 7) ? glm::vec4(1, 1, 0, 1)
                                                                 : glm::vec4(0.75f, 0.75f, 0.8f, 1);
                const glm::vec3 ch(s * 0.055f);
                AddBox(cb, O - ch, O + ch);
                batches.push_back(std::move(cb));
            }
        }
        // Sub-object highlight (3D viewports, wire mode included): the
        // selected triangle (yellow loop, on top) or vertex (cyan diamond
        // + cross, on top). Selection only — never edits geometry.
        if (m_selMode == SelMode::Face && m_selFaceNode != UINT32_MAX) {
            glm::vec3 w[3];
            if (SelectedFaceWorld(w)) {
                LineBatch hl;
                hl.color = glm::vec4(1.0f, 0.9f, 0.2f, 1.0f);
                hl.depthTest = false;
                for (int k = 0; k < 3; ++k) {
                    hl.verts.push_back({w[k]});
                    hl.verts.push_back({w[(k + 1) % 3]});
                }
                batches.push_back(std::move(hl));
            }
        } else if (m_selMode == SelMode::Vertex && m_selVertNode != UINT32_MAX) {
            glm::vec3 p;
            if (SelectedVertWorld(p)) {
                LineBatch hl;
                hl.color = glm::vec4(0.3f, 1.0f, 1.0f, 1.0f);
                hl.depthTest = false;
                const float s = glm::distance(EditorCamEye(ActiveCam()), p) * 0.02f + 0.02f;
                AddDiamond(hl, p, s * 0.5f);
                hl.verts.push_back({p + glm::vec3(-s, 0, 0)});
                hl.verts.push_back({p + glm::vec3(s, 0, 0)});
                hl.verts.push_back({p + glm::vec3(0, -s, 0)});
                hl.verts.push_back({p + glm::vec3(0, s, 0)});
                hl.verts.push_back({p + glm::vec3(0, 0, -s)});
                hl.verts.push_back({p + glm::vec3(0, 0, s)});
                batches.push_back(std::move(hl));
            }
        }
    }

    // Flatten into one upload with per-batch draw ranges. Grid + flat-UV
    // wire ranges are DEPTH-TESTED against the viewport's depth (the
    // grid hides behind geometry; flat wires land over the UV fill);
    // every helper (gizmo axes, AABB, light markers, face/vertex
    // highlights) draws on top like a DCC overlay.
    std::vector<GizmoRange> ranges;
    std::vector<smvk::DebugLineVertex> all;
    for (auto& b : batches) {
        if (b.verts.empty())
            continue;
        ranges.push_back({uint32_t(all.size()), uint32_t(b.verts.size()), b.color, b.depthTest});
        all.insert(all.end(), b.verts.begin(), b.verts.end());
    }
    if (debugOutput) {
        // The world renderer owns the depth buffer, HDR target and final
        // viewport composition. Emit the exact same editor gizmo batches
        // as world-space primitives; mouse picking stays in the editor.
        for (const auto& batch : batches) {
            const glm::vec3 color(batch.color);
            const tour::DebugDepthMode depth =
                batch.depthTest ? tour::DebugDepthMode::Tested : tour::DebugDepthMode::Always;
            for (size_t i = 1; i < batch.verts.size(); i += 2)
                debugOutput->Line(batch.verts[i - 1].pos, batch.verts[i].pos, color, depth);
        }
        return;
    }
    if (all.empty())
        return;
    const size_t bytes = all.size() * sizeof(all[0]);
    if (m_gizmoLines.empty() || m_gizmoLinesCap < uint32_t(all.size())) {
        m_gizmoLines =
            m_context->CreateBuffer(bytes, smvk::BufferType_Vertex, "editor gizmo lines");
        m_gizmoLinesCap = uint32_t(all.size());
    }
    if (m_gizmoLines.empty())
        return;
    m_context->UploadDataToBuffer(m_gizmoLines,
                                  all.data(),
                                  bytes,
                                  smvk::PipelineStageBit_Vertex,
                                  smvk::AccessFlags::VertexAttributeRead);

    // One line pass PER VISIBLE VIEWPORT: same uploaded batches, each
    // viewport's own viewProj + rect.
    for (int vpIdx = 0; vpIdx < ViewportCount(); ++vpIdx) {
        const ViewportRect& vp = m_viewports[vpIdx].rect;
        const glm::mat4 vpViewProj = m_viewports[vpIdx].viewProj;
        auto& pass = m_rendergraph->AddPass("EditorGizmo")
                         .SetOffset(uint32_t(vp.x), uint32_t(vp.y))
                         .SetExtent(smvk::Extent2D{uint32_t(vp.w), uint32_t(vp.h)})
                         .SetColor({swapView},
                                   smvk::AttachmentLoadOp::Load,
                                   smvk::AttachmentStoreOp::Store,
                                   smvk::ClearColor(0, 0, 0, 1))
                         .SetDepth(m_depth.logicalView,
                                   smvk::AttachmentLoadOp::Load,
                                   smvk::AttachmentStoreOp::Store,
                                   smvk::ClearDepthStencil(0.0f, 0));
        GizmoFrame& frame = m_rendergraph->PassFrameData<GizmoFrame>(pass);
        frame.ranges = m_rendergraph->FrameData().CopyArray<GizmoRange>(ranges);
        frame.vpViewProj = vpViewProj;
        pass.SetRecordFn(&EditorApp::RecordGizmo, this);
    } // per-viewport loop
}

bool EditorApp::GizmoHandleInput() {
    if (m_selected == UINT32_MAX || !m_world || m_selected >= m_world->m_hierarchy.hierarchy.size())
        return false;
    // ACTIVE viewport-local mouse + dims + viewProj for the hit tests.
    const ViewportRect& vp = m_viewports[m_activeVp].rect;
    const smvk::Extent2D extent{uint32_t(vp.w), uint32_t(vp.h)};
    const glm::mat4 viewProj = m_viewports[m_activeVp].viewProj;
    const float mx = float(m_input.getMouseX()) - vp.x;
    const float my = float(m_input.getMouseY()) - vp.y;
    const bool shiftHeld =
        m_input.isKeyHeld(::tour::input::TOUR_KEY_LEFT_SHIFT) || m_input.isKeyHeld(::tour::input::TOUR_KEY_RIGHT_SHIFT);
    // Gizmo origin = the PIVOT (Q quick menu): the node origin (as
    // before) or the selection's bounds center. LIVE while idle (the
    // drawn gizmo); the drag-start snapshot below anchors the drag.
    glm::vec3 O = (m_gizmoDragging && m_gizmoAxis >= 0) ? m_dragNodeOrigin : GizmoPivotPoint();
    const float dist = glm::distance(EditorCamEye(ActiveCam()), O);
    const float s = std::max(dist * m_gizmoScale, 1e-4f);
    // Handle orientation (Q quick menu, World default; scale always
    // local — same rule as the draw path).
    const bool useLocal = (m_gizmoMode == GizmoMode::Scale) || (m_gizmoSpace == GizmoSpace::Local);
    const glm::mat4& global = m_world->m_hierarchy.globalTransform[m_selected];
    const glm::vec3 axesW[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    // The LOCAL frame = the node's own world basis (raw locals — no
    // import artifact to un-apply; draw-path parity).
    glm::vec3 axesL[3];
    for (int i = 0; i < 3; ++i) {
        axesL[i] = glm::normalize(glm::vec3(global * glm::vec4(axesW[i], 0.0f)));
        if (!std::isfinite(axesL[i].x))
            axesL[i] = axesW[i];
    }
    const glm::vec3* axesG = useLocal ? axesL : axesW;

    if (!m_gizmoDragging) {
        // Hit test. Rotate: the axis whose PROJECTED ring passes
        // closest to the mouse wins (48 samples, thick invisible grab);
        // clicks inside the sphere but off the rings grab the arcball
        // (free rotation). Translate/scale: plane quads first (two-axis
        // handles), then the axis shafts.
        int best = -1;
        const glm::vec2 oPx = ToScreen(O, viewProj, extent);
        if (m_gizmoMode == GizmoMode::Rotate) {
            float bestD = 15.0f;
            for (int i = 0; i < 3; ++i) {
                glm::vec3 ax = axesG[i];
                const glm::vec3 u =
                    glm::normalize(std::fabs(ax.y) < 0.9f ? glm::cross(ax, glm::vec3(0, 1, 0))
                                                          : glm::cross(ax, glm::vec3(1, 0, 0)));
                const glm::vec3 v = glm::cross(ax, u);
                for (int k = 0; k < 48; ++k) {
                    const float a0 = float(k) / 48 * 6.2831853f;
                    const float a1 = float(k + 1) / 48 * 6.2831853f;
                    const glm::vec2 p0 =
                        ToScreen(O + (u * std::cos(a0) + v * std::sin(a0)) * s, viewProj, extent);
                    const glm::vec2 p1 =
                        ToScreen(O + (u * std::cos(a1) + v * std::sin(a1)) * s, viewProj, extent);
                    const float d = DistPointSeg({mx, my}, p0, p1);
                    if (d < bestD) {
                        bestD = d;
                        best = i;
                    }
                }
            }
            if (best < 0) {
                // Arcball zone: inside the projected sphere, off the
                // rings — unconstrained rotation (DCC style).
                const glm::mat4 invVP = glm::inverse(viewProj);
                const glm::vec3 camRightW = glm::normalize(glm::vec3(invVP[0]));
                const float radiusPx =
                    glm::length(ToScreen(O + camRightW * s, viewProj, extent) - oPx);
                if (radiusPx > 4.0f && glm::length(glm::vec2(mx, my) - oPx) < radiusPx)
                    best = 6;
            }
        } else {
            // Uniform center cube first (all three axes at once):
            // explicit click on the cube wins over the shafts.
            if (glm::length(glm::vec2(mx, my) - oPx) < 12.0f) {
                best = 7;
            } else {
                const float qd = s * 0.35f;
                float bestPlaneD = FLT_MAX;
                int bestPlane = -1;
                for (int n = 0; n < 3; ++n) {
                    const int a = (n + 1) % 3, b = (n + 2) % 3;
                    const glm::vec3 axA = axesG[a];
                    const glm::vec3 axB = axesG[b];
                    const glm::vec2 q0 = oPx;
                    const glm::vec2 q1 = ToScreen(O + axA * qd, viewProj, extent);
                    const glm::vec2 q2 = ToScreen(O + axA * qd + axB * qd, viewProj, extent);
                    const glm::vec2 q3 = ToScreen(O + axB * qd, viewProj, extent);
                    if (PointInQuad({mx, my}, q0, q1, q2, q3)) {
                        const float d =
                            glm::length(glm::vec2(mx, my) - (q0 + q1 + q2 + q3) * 0.25f);
                        if (d < bestPlaneD) {
                            bestPlaneD = d;
                            bestPlane = n;
                        }
                    }
                }
                if (bestPlane >= 0) {
                    best = 3 + bestPlane;
                } else {
                    float bestD = 10.0f;
                    for (int i = 0; i < 3; ++i) {
                        glm::vec3 ax = axesG[i];
                        glm::vec3 end = O + ax * s;
                        const glm::vec2 tipPx = ToScreen(end, viewProj, extent);
                        float d = DistPointSeg({mx, my}, ToScreen(O, viewProj, extent), tipPx);
                        // Generous grab on the head (arrow tip / scale cube).
                        if (glm::length(glm::vec2(mx, my) - tipPx) < 16.0f)
                            d = 0.0f;
                        if (d < bestD) {
                            bestD = d;
                            best = i;
                        }
                    }
                }
            }
        }
        if (best < 0)
            return false;
        // Begin drag: snapshot the full baseline local matrix + grab data.
        // The drag writes live values; release pushes ONE undoable command.
        m_gizmoDragging = true;
        m_gizmoAxis = best;
        m_dragBaseMat = m_world->m_hierarchy.localTransform[m_selected];
        ReadLocalTRS(m_selected, m_dragCurT, m_dragCurR, m_dragCurS);
        m_dragBaseT = m_dragCurT;
        m_dragBaseR = m_dragCurR;
        m_dragBaseS = m_dragCurS;
        m_dragGrabPoint = O;
        m_dragNodeOrigin = O;
        m_dragLastX = mx;
        m_dragLastY = my;
        m_dragStartDist = s;
        m_dragArcQ = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
        // Pivot in the NODE's local frame (rotate/scale compensate the
        // translate so they act ABOUT it): the world pivot mapped
        // through the drag-start parent world matrix. Zero + false when
        // the pivot IS the node origin (no compensation).
        m_dragPivotL = glm::vec3(0.0f);
        m_dragHasPivot = false;
        if (m_gizmoPivot == GizmoPivot::BoundsCenter) {
            const int parent = m_world->m_hierarchy.hierarchy[m_selected].parent;
            const glm::mat4& pw =
                (parent >= 0) ? m_world->m_hierarchy.globalTransform[size_t(parent)] : glm::mat4(1.0f);
            const glm::mat3 rot(pw);
            const float det = glm::determinant(rot);
            if (std::fabs(det) > 1e-12f) {
                // World->parent-local: inverse of the parent's
                // rotation*scale (a point, not a direction — use the
                // full inverse, then express in the node's translate
                // frame: t lives in parent units, so map the pivot
                // through inv(parent world) directly).
                const glm::vec3 pLocal = glm::vec3(glm::inverse(pw) * glm::vec4(O, 1.0f));
                // The node's translate frame == the parent frame: the
                // compensation offsets (t - p) live there.
                if (glm::length(pLocal - m_dragBaseT) > 1e-6f) {
                    m_dragPivotL = pLocal;
                    m_dragHasPivot = true;
                }
            }
        }
        // MULTI-SELECT snapshot (Maya-style): every OTHER selected node
        // rides the same world transform (translate delta / rotation
        // delta / uniform scale ratio), converted into each node's
        // parent frame + its own pivot compensation. Per-axis scale
        // (shaft/plane handles) stays single-select (logged once).
        m_dragMulti.clear();
        m_dragMultiLogged = false;
        if (m_selection.size() > 1) {
            const bool perAxis = (m_gizmoMode == GizmoMode::Scale && best != 7);
            if (perAxis)
                Log("Gizmo: multi-select per-axis scale unsupported "
                    "(only the primary node scales; uniform cube + "
                    "translate/rotate are multi).");
            if (!perAxis) {
                for (uint32_t n : m_selection) {
                    if (n == m_selected || n >= m_world->m_hierarchy.hierarchy.size())
                        continue;
                    GizmoMultiSnap ms{};
                    ms.node = n;
                    ms.baseMat = m_world->m_hierarchy.localTransform[size_t(n)];
                    ReadLocalTRS(n, ms.t, ms.r, ms.s);
                    const int p = m_world->m_hierarchy.hierarchy[size_t(n)].parent;
                    ms.parentWorld =
                        (p >= 0) ? m_world->m_hierarchy.globalTransform[size_t(p)] : glm::mat4(1.0f);
                    const glm::mat3 pr(ms.parentWorld);
                    if (std::fabs(glm::determinant(pr)) > 1e-12f)
                        ms.pivotP = glm::vec3(glm::inverse(ms.parentWorld) * glm::vec4(O, 1.0f));
                    else
                        ms.pivotP = ms.t;
                    m_dragMulti.push_back(std::move(ms));
                }
            }
        }
        if (best == 6) {
            // Arcball: sphere-tracked below, no grab plane needed.
            m_dragBaseAngle = 0.0f;
            return true;
        }
        // Ray-plane for translate/scale: single axes drag in the plane
        // containing the axis and facing the camera (axis-plane drag);
        // plane handles drag in the axis-pair plane itself; the uniform
        // cube drags in the camera-facing plane through the origin.
        glm::vec3 origin;
        const glm::vec3 ray = MouseRay(mx, my, extent, viewProj, origin);
        if (best == 7) {
            const glm::vec3 camDir = glm::normalize(O - EditorCamEye(ActiveCam()));
            m_dragPlaneN = camDir;
        } else if (best >= 3) {
            const int n = best - 3;
            m_dragPlaneN = axesG[n];
        } else {
            const glm::vec3 ax = axesG[best];
            const glm::vec3 camDir = glm::normalize(O - EditorCamEye(ActiveCam()));
            m_dragPlaneN = glm::normalize(glm::cross(ax, glm::cross(camDir, ax)));
        }
        const float denom = glm::dot(ray, m_dragPlaneN);
        if (std::fabs(denom) > 1e-9f) {
            const float t = glm::dot(O - origin, m_dragPlaneN) / denom;
            if (t > 0.0f)
                m_dragGrabPoint = origin + ray * t;
        }
        m_dragBaseAngle = 0.0f;
        return true;
    }

    // Continue drag (or finish on release).
    if (!m_input.isMouseButtonHeld(::tour::input::TOUR_MOUSE_BUTTON_LEFT)) {
        m_gizmoDragging = false;
        // One undoable command for the whole gesture.
        EditCmd c{};
        c.node = m_selected;
        c.beforeMat = m_dragBaseMat;
        if (m_gizmoMode == GizmoMode::Translate) {
            c.verb = EditVerb::Translate;
            c.afterVec = m_dragCurT;
        } else if (m_gizmoMode == GizmoMode::Rotate) {
            c.verb = EditVerb::Rotate;
            c.afterVec = m_dragCurR;
        } else {
            c.verb = EditVerb::Scale;
            c.afterVec = m_dragCurS;
        }
        m_gizmoAxis = -1;
        PushDone(c);
        // MULTI-SELECT: one undoable command per additional node (the
        // live values were already written per frame; PushDone records
        // them without re-executing).
        for (const auto& ms : m_dragMulti) {
            glm::vec3 t, r, s;
            ReadLocalTRS(ms.node, t, r, s);
            EditCmd mc{};
            mc.node = ms.node;
            mc.beforeMat = ms.baseMat;
            if (m_gizmoMode == GizmoMode::Translate) {
                mc.verb = EditVerb::Translate;
                mc.afterVec = t;
            } else if (m_gizmoMode == GizmoMode::Rotate) {
                mc.verb = EditVerb::Rotate;
                mc.afterVec = r;
            } else {
                mc.verb = EditVerb::Scale;
                mc.afterVec = s;
            }
            PushDone(mc);
        }
        if (!m_dragMulti.empty())
            Log("Gizmo edit: " + std::to_string(m_dragMulti.size() + 1) + " node(s) (multi).");
        m_dragMulti.clear();
        Log("Gizmo edit (" +
            std::string(m_gizmoMode == GizmoMode::Translate ? "move"
                        : m_gizmoMode == GizmoMode::Rotate  ? "rotate"
                                                            : "scale") +
            " #" + std::to_string(m_selected) + ")");
        return true;
    }
    const int axIdx = m_gizmoAxis;
    if (axIdx < 0 || axIdx > 6)
        return true;
    glm::vec3 ax = axesG[std::min(axIdx, 2)];
    if (glm::length(ax) < 1e-9f)
        return true;
    ax = glm::normalize(ax);

    if (m_gizmoMode == GizmoMode::Translate) {
        glm::vec3 origin;
        const glm::vec3 ray = MouseRay(mx, my, extent, viewProj, origin);
        const float denom = glm::dot(ray, m_dragPlaneN);
        if (std::fabs(denom) > 1e-9f) {
            const float t = glm::dot(O - origin, m_dragPlaneN) / denom;
            if (t > 0.0f) {
                const glm::vec3 cur = origin + ray * t;
                // World delta -> parent-local delta (rotation part only).
                const int parent = m_world->m_hierarchy.hierarchy[m_selected].parent;
                auto toLocal = [&](const glm::vec3& w) {
                    if (parent < 0)
                        return w;
                    const glm::mat3 pw(m_world->m_hierarchy.globalTransform[parent]);
                    const float det = glm::determinant(pw);
                    return (std::fabs(det) > 1e-12f) ? glm::inverse(pw) * w : w;
                };
                if (axIdx == 7) {
                    // Uniform cube: full 3D move (no axis projection).
                    const glm::vec3 dW = cur - m_dragGrabPoint;
                    m_dragCurT = m_dragBaseT + toLocal(dW);
                } else if (axIdx <= 2) {
                    const float d = glm::dot(cur - m_dragGrabPoint, ax);
                    m_dragCurT = m_dragBaseT + toLocal(ax * d);
                } else {
                    // Plane handle: move on both tangent axes at once
                    // (the space-selected frame).
                    const int n = axIdx - 3;
                    const int a = (n + 1) % 3, b = (n + 2) % 3;
                    const glm::vec3 axA = axesG[a], axB = axesG[b];
                    const glm::vec3 dvec = cur - m_dragGrabPoint;
                    const glm::vec3 dW = axA * glm::dot(dvec, axA) + axB * glm::dot(dvec, axB);
                    m_dragCurT = m_dragBaseT + toLocal(dW);
                }
                // Shift = grid snap: translate steps to the grid cell.
                if (shiftHeld && m_gridSize > 0.0f) {
                    const float inv = 1.0f / m_gridSize;
                    for (int k = 0; k < 3; ++k)
                        m_dragCurT[k] = std::round(m_dragCurT[k] * inv) / inv;
                }
                WriteLocalTRS(m_selected, m_dragCurT, m_dragCurR, m_dragCurS);
                ApplyMultiDragTranslate();
            }
        }
    } else if (m_gizmoMode == GizmoMode::Rotate) {
        // Rotation about the PIVOT: when the pivot differs from the node
        // origin, the translate compensates (t' = p + qTotal*(t - p)) so
        // the node rotates AROUND the pivot point (Q quick menu).
        auto applyPivotRotate = [&]() {
            if (!m_dragHasPivot)
                return;
            // The pivot is in the node's PARENT frame. Only the drag's
            // local rotation delta moves the translation. Using the
            // absolute rotation makes a pre-rotated node jump at drag
            // start and moves it incorrectly around the bounds center.
            const glm::quat delta = gizmo_rotation::LocalDelta(m_dragBaseR, m_dragCurR);
            m_dragCurT = gizmo_rotation::RotatePosition(m_dragBaseT, m_dragPivotL, delta);
        };
        if (axIdx == 6 || !useLocal) {
            // World-frame rotation (arcball or a WORLD-axis ring): the
            // delta is a world-axis quaternion; the node's local =
            // inv(qParentW) * dq * qParentW * qBase. Arcball maps the
            // mouse onto the unit sphere in camera space + accumulates;
            // a world ring accumulates the angle about the fixed axis.
            glm::quat dq = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
            if (axIdx == 6) {
                // Arcball: camera-space sphere delta -> world-axis dq.
                // The proj carries the VULKAN Y-FLIP: +clip-y IS
                // screen-DOWN, so invVP[1] is the world direction of
                // screen-down (invVP[0] is screen-right, unflipped).
                // The sphere frame is Y-UP/Z-toward-viewer: build the
                // TRUE screen frame — up = -down, toward-viewer =
                // cross(right, up) — or every drag rotates MIRRORED
                // (the pre-fix code mapped cr.y/cr.z through the
                // down/into-screen axes: free rotate ran in reverse).
                const glm::mat4 invVP = glm::inverse(viewProj);
                const glm::vec3 camRightW = glm::normalize(glm::vec3(invVP[0]));
                const glm::vec3 camUpW = -glm::normalize(glm::vec3(invVP[1]));
                const glm::vec3 camFrontW = glm::normalize(glm::cross(camRightW, camUpW));
                const glm::vec2 centerPx = ToScreen(O, viewProj, extent);
                const float radiusPx = glm::max(
                    glm::length(ToScreen(O + camRightW * s, viewProj, extent) - centerPx), 4.0f);
                auto toSphere = [&](float x, float y) {
                    glm::vec2 p((x - centerPx.x) / radiusPx, -(y - centerPx.y) / radiusPx);
                    const float l2 = glm::dot(p, p);
                    if (l2 <= 1.0f)
                        return glm::vec3(p.x, p.y, std::sqrt(1.0f - l2));
                    const float l = std::sqrt(l2);
                    return glm::vec3(p.x / l, p.y / l, 0.0f); // rim clamp
                };
                const glm::vec3 v0 = toSphere(m_dragLastX, m_dragLastY);
                const glm::vec3 v1 = toSphere(mx, my);
                m_dragLastX = mx;
                m_dragLastY = my;
                const glm::vec3 cr = glm::cross(v0, v1);
                if (glm::length(cr) > 1e-9f) {
                    const float ang = std::acos(std::clamp(glm::dot(v0, v1), -1.0f, 1.0f));
                    const glm::vec3 axisW =
                        glm::normalize(camRightW * cr.x + camUpW * cr.y + camFrontW * cr.z);
                    m_dragArcQ = glm::angleAxis(ang, axisW) * m_dragArcQ;
                }
                dq = m_dragArcQ;
            } else {
                // World-axis ring: the accumulated angle about the
                // (fixed) world axis.
                const float dx = mx - m_dragLastX;
                m_dragLastX = mx;
                m_dragBaseAngle += dx * 0.008f; // radians per pixel
                float angle = m_dragBaseAngle;  // already radians
                if (shiftHeld && m_snapRotateDeg > 0.0f)
                    angle = glm::radians(std::round(glm::degrees(angle) / m_snapRotateDeg) *
                                         m_snapRotateDeg);
                dq = glm::angleAxis(angle, axesW[axIdx]);
            }
            // Camera/world delta -> parent-local delta: the node's
            // world orientation is qParentWorld * qLocal.
            const int parent = m_world->m_hierarchy.hierarchy[m_selected].parent;
            const glm::mat4& pwM =
                (parent >= 0) ? m_world->m_hierarchy.globalTransform[parent] : glm::mat4(1.0f);
            glm::vec3 parentT, parentR, parentS;
            transform::ReadLocalTRS(pwM, parentT, parentR, parentS);
            const glm::quat qParentW = gizmo_rotation::Orientation(parentR);
            const glm::quat qLocal =
                gizmo_rotation::InFrame(dq, qParentW) * gizmo_rotation::Orientation(m_dragBaseR);
            // Back to the editor's euler storage (same order
            // fidelity as ReadLocalTRS: eulerAngles XYZ read,
            // Rz*Ry*Rx write — see LocalMatrixFromTRS).
            m_dragCurR = glm::degrees(glm::eulerAngles(qLocal));
            m_dragCurT = m_dragBaseT;
            m_dragCurS = m_dragBaseS;
            applyPivotRotate();
            WriteLocalTRS(m_selected, m_dragCurT, m_dragCurR, m_dragCurS);
            ApplyMultiDragRotate();
            return true;
        }
        const float dx = mx - m_dragLastX;
        m_dragLastX = mx;
        m_dragBaseAngle += dx * 0.008f; // radians per pixel
        float angleDeg = glm::degrees(m_dragBaseAngle);
        // Shift = angle snap (e.g. 15-degree steps).
        if (shiftHeld && m_snapRotateDeg > 0.0f)
            angleDeg = std::round(angleDeg / m_snapRotateDeg) * m_snapRotateDeg;
        m_dragCurR = m_dragBaseR;
        m_dragCurR[axIdx] += angleDeg;
        m_dragCurT = m_dragBaseT;
        applyPivotRotate();
        WriteLocalTRS(m_selected, m_dragCurT, m_dragCurR, m_dragCurS);
        ApplyMultiDragRotate();
    } else { // Scale
        glm::vec3 origin;
        const glm::vec3 ray = MouseRay(mx, my, extent, viewProj, origin);
        const float denom = glm::dot(ray, m_dragPlaneN);
        if (std::fabs(denom) > 1e-9f) {
            const float t = glm::dot(O - origin, m_dragPlaneN) / denom;
            if (t > 0.0f) {
                const glm::vec3 cur = origin + ray * t;
                m_dragCurS = m_dragBaseS;
                if (axIdx == 7) {
                    // Uniform cube: single factor from the screen-space
                    // radial distance (drag outward to grow).
                    const glm::vec2 centerPx = ToScreen(O, viewProj, extent);
                    const glm::vec2 grabPx = ToScreen(m_dragGrabPoint, viewProj, extent);
                    const float r0 = glm::max(glm::length(grabPx - centerPx), 8.0f);
                    const float r1 = glm::length(glm::vec2(mx, my) - centerPx);
                    float ratio = std::clamp(r1 / r0, 0.05f, 50.0f);
                    if (shiftHeld && m_snapScaleStep > 0.0f)
                        ratio = std::round(ratio / m_snapScaleStep) * m_snapScaleStep;
                    ratio = std::clamp(ratio, 0.05f, 50.0f);
                    m_dragCurS = m_dragBaseS * ratio;
                } else if (axIdx <= 2) {
                    float ratio = 1.0f;
                    const float d0 = glm::dot(m_dragGrabPoint - m_dragNodeOrigin, ax);
                    const float d1 = glm::dot(cur - m_dragNodeOrigin, ax);
                    if (std::fabs(d0) > 1e-6f)
                        ratio = std::clamp(d1 / d0, 0.05f, 50.0f);
                    else
                        ratio = std::clamp(1.0f + (d1 / m_dragStartDist), 0.05f, 50.0f);
                    // Shift = scale snap (e.g. 0.1 steps).
                    if (shiftHeld && m_snapScaleStep > 0.0f)
                        ratio = std::round(ratio / m_snapScaleStep) * m_snapScaleStep;
                    ratio = std::clamp(ratio, 0.05f, 50.0f);
                    m_dragCurS[axIdx] = m_dragBaseS[axIdx] * ratio;
                } else {
                    // Plane handle: per-tangent-axis ratios (local
                    // frame — scale planes are drawn local).
                    const int n = axIdx - 3;
                    const int comps[2] = {(n + 1) % 3, (n + 2) % 3};
                    for (int k = 0; k < 2; ++k) {
                        const int ci = comps[k];
                        const glm::vec3 axK = axesL[ci];
                        const float d0 = glm::dot(m_dragGrabPoint - m_dragNodeOrigin, axK);
                        const float d1 = glm::dot(cur - m_dragNodeOrigin, axK);
                        float ratio = 1.0f;
                        if (std::fabs(d0) > 1e-6f)
                            ratio = std::clamp(d1 / d0, 0.05f, 50.0f);
                        else
                            ratio = std::clamp(1.0f + (d1 / m_dragStartDist), 0.05f, 50.0f);
                        if (shiftHeld && m_snapScaleStep > 0.0f)
                            ratio = std::round(ratio / m_snapScaleStep) * m_snapScaleStep;
                        ratio = std::clamp(ratio, 0.05f, 50.0f);
                        m_dragCurS[ci] = m_dragBaseS[ci] * ratio;
                    }
                }
                // Pivot compensation (Q quick menu): scaling acts
                // ABOUT the pivot — t' = p + r*(t - p), r = per-axis
                // total ratios (exact for uniform + any rotation, and
                // for per-axis on unrotated nodes).
                if (m_dragHasPivot) {
                    glm::vec3 r(1.0f);
                    for (int k = 0; k < 3; ++k)
                        r[k] = (std::fabs(m_dragBaseS[k]) > 1e-9f) ? m_dragCurS[k] / m_dragBaseS[k]
                                                                   : 1.0f;
                    m_dragCurT = m_dragPivotL + r * (m_dragBaseT - m_dragPivotL);
                }
                WriteLocalTRS(m_selected, m_dragCurT, m_dragCurR, m_dragCurS);
                // Multi-select: only the uniform cube rides the
                // selection (per-axis is single-select; logged once at
                // the drag start).
                if (axIdx == 7 && !m_dragMulti.empty()) {
                    const float ratio =
                        (std::fabs(m_dragBaseS[0]) > 1e-9f) ? m_dragCurS[0] / m_dragBaseS[0] : 1.0f;
                    ApplyMultiDragScaleUniform(ratio);
                }
            }
        }
    }
    return true;
}

// Classic ZBrush-inspired action-line ergonomics for object transforms.
// Unlike sculpt Transpose this never writes vertex buffers or mesh assets.
// W/E/R continue to pick the existing Move/Rotate/Scale mode; the old gizmo
// is untouched when Transpose is off. Each transform gesture records one edit.
bool EditorApp::TransposeHandleInput() {
    if (!m_transposeEnabled || !m_world || m_selected == UINT32_MAX ||
        m_selected >= m_world->m_hierarchy.hierarchy.size())
        return false;
    const ViewportRect& vp = m_viewports[m_activeVp].rect;
    if (vp.w < 1.0f || vp.h < 1.0f)
        return false;
    const smvk::Extent2D extent{uint32_t(vp.w), uint32_t(vp.h)};
    const glm::mat4 viewProj = m_viewports[m_activeVp].viewProj;
    const glm::vec2 mouse(float(m_input.getMouseX()) - vp.x, float(m_input.getMouseY()) - vp.y);
    if (m_transposeOwner != m_selected) {
        m_transposeOwner = m_selected;
        m_transposeA = GizmoPivotPoint();
        glm::vec3 up = -glm::vec3(glm::inverse(viewProj)[1]);
        if (!std::isfinite(up.x) || glm::length(up) < 1e-5f)
            up = {0, 1, 0};
        else
            up = glm::normalize(up);
        m_transposeB =
            m_transposeA + up * std::max(glm::distance(EditorCamEye(ActiveCam()), m_transposeA) *
                                             m_gizmoScale * 2.0f,
                                         0.01f);
    }
    const glm::vec3 points[3] = {m_transposeA, (m_transposeA + m_transposeB) * 0.5f, m_transposeB};
    if (!m_transposeDrag) {
        if (!m_input.isMouseButtonPressed(::tour::input::TOUR_MOUSE_BUTTON_LEFT))
            return false;
        int picked = -1;
        float nearest = 15.0f;
        for (int i = 0; i < 3; ++i) {
            const float d = glm::distance(mouse, ToScreen(points[i], viewProj, extent));
            if (d < nearest) {
                nearest = d;
                picked = i;
            }
        }
        if (picked < 0)
            return false; // preserve ordinary click/box selection
        m_transposeHandle = picked;
        const bool ctrl =
            m_input.isKeyHeld(::tour::input::TOUR_KEY_LEFT_CONTROL) || m_input.isKeyHeld(::tour::input::TOUR_KEY_RIGHT_CONTROL);
        m_transposeDrag = picked == 0 ? 1 : (picked == 2 && ctrl ? 3 : 2);
        m_transposeMouseStart = mouse;
        m_transposeStartA = m_transposeA;
        m_transposeStartB = m_transposeB;
        m_transposeBaseMat = m_world->m_hierarchy.localTransform[m_selected];
        ReadLocalTRS(m_selected, m_transposeBaseT, m_transposeBaseR, m_transposeBaseS);
        return true;
    }
    if (!m_input.isMouseButtonHeld(::tour::input::TOUR_MOUSE_BUTTON_LEFT)) {
        if (m_transposeDrag == 2) {
            glm::vec3 t, r, s;
            ReadLocalTRS(m_selected, t, r, s);
            const glm::mat4 after = m_world->m_hierarchy.localTransform[m_selected];
            bool changed = false;
            for (int c = 0; c < 4; ++c)
                for (int row = 0; row < 4; ++row)
                    changed |= std::fabs(after[c][row] - m_transposeBaseMat[c][row]) > 1e-6f;
            if (changed) {
                EditCmd edit{};
                edit.node = m_selected;
                edit.beforeMat = m_transposeBaseMat;
                edit.verb = m_gizmoMode == GizmoMode::Translate ? EditVerb::Translate
                            : m_gizmoMode == GizmoMode::Rotate  ? EditVerb::Rotate
                                                                : EditVerb::Scale;
                edit.afterVec = m_gizmoMode == GizmoMode::Translate ? t
                                : m_gizmoMode == GizmoMode::Rotate  ? r
                                                                    : s;
                PushDone(edit);
            }
        }
        m_transposeDrag = 0;
        m_transposeHandle = -1;
        return true;
    }
    const glm::vec3 pivot = m_transposeStartA;
    const glm::vec3 eye = EditorCamEye(ActiveCam());
    glm::vec3 planeN = pivot - eye;
    if (glm::length(planeN) < 1e-5f)
        return true;
    planeN = glm::normalize(planeN);
    const auto onPlane = [&](glm::vec2 pos, glm::vec3& result) {
        glm::vec3 origin;
        const glm::vec3 ray = MouseRay(pos.x, pos.y, extent, viewProj, origin);
        const float denom = glm::dot(ray, planeN);
        if (std::fabs(denom) < 1e-7f)
            return false;
        const float t = glm::dot(pivot - origin, planeN) / denom;
        if (t <= 0.0f || !std::isfinite(t))
            return false;
        result = origin + ray * t;
        return true;
    };
    glm::vec3 a, b;
    if (!onPlane(m_transposeMouseStart, a) || !onPlane(mouse, b))
        return true;
    const glm::vec3 deltaW = b - a;
    if (m_transposeDrag == 1) {
        m_transposeA = m_transposeStartA + deltaW;
        m_transposeB = m_transposeStartB + deltaW;
        return true;
    }
    if (m_transposeDrag == 3) {
        if (glm::length(m_transposeStartB + deltaW - pivot) > 1e-5f)
            m_transposeB = m_transposeStartB + deltaW;
        return true;
    }
    const int parent = m_world->m_hierarchy.hierarchy[m_selected].parent;
    const glm::mat4 parentW =
        parent >= 0 ? m_world->m_hierarchy.globalTransform[size_t(parent)] : glm::mat4(1.0f);
    const glm::mat3 p3(parentW);
    if (std::fabs(glm::determinant(p3)) < 1e-12f)
        return true;
    const glm::mat4 invParent = glm::inverse(parentW);
    glm::vec3 t = m_transposeBaseT, r = m_transposeBaseR, s = m_transposeBaseS;
    const bool shift =
        m_input.isKeyHeld(::tour::input::TOUR_KEY_LEFT_SHIFT) || m_input.isKeyHeld(::tour::input::TOUR_KEY_RIGHT_SHIFT);
    if (m_gizmoMode == GizmoMode::Translate) {
        glm::vec3 movement = deltaW;
        if (m_transposeHandle == 2) {
            const glm::vec3 axis = glm::normalize(m_transposeStartB - pivot);
            movement = axis * glm::dot(movement, axis);
        }
        t += glm::vec3(invParent * glm::vec4(movement, 0.0f));
        if (shift && m_gridSize > 0.0f)
            for (int k = 0; k < 3; ++k)
                t[k] = std::round(t[k] / m_gridSize) * m_gridSize;
    } else if (m_gizmoMode == GizmoMode::Rotate) {
        const glm::vec2 center = ToScreen(pivot, viewProj, extent);
        const glm::vec2 p0 = m_transposeMouseStart - center, p1 = mouse - center;
        if (glm::length(p0) < 2.0f || glm::length(p1) < 2.0f)
            return true;
        float angle = std::atan2(p0.x * p1.y - p0.y * p1.x, glm::dot(p0, p1));
        if (shift && m_snapRotateDeg > 0.0f)
            angle =
                glm::radians(std::round(glm::degrees(angle) / m_snapRotateDeg) * m_snapRotateDeg);
        glm::vec3 axis =
            m_transposeHandle == 2 ? glm::normalize(m_transposeStartB - pivot) : planeN;
        const glm::quat worldDelta = glm::angleAxis(angle, axis);
        glm::vec3 pt, pr, ps;
        transform::ReadLocalTRS(parentW, pt, pr, ps);
        const glm::quat qParent = gizmo_rotation::Orientation(pr);
        const glm::quat localDelta = gizmo_rotation::InFrame(worldDelta, qParent);
        const glm::quat q = localDelta * gizmo_rotation::Orientation(m_transposeBaseR);
        r = glm::degrees(glm::eulerAngles(q));
        const glm::vec3 pivotP = glm::vec3(invParent * glm::vec4(pivot, 1.0f));
        t = gizmo_rotation::RotatePosition(m_transposeBaseT, pivotP, localDelta);
    } else {
        const glm::vec2 center = ToScreen(pivot, viewProj, extent);
        const float d0 = glm::length(m_transposeMouseStart - center);
        const float d1 = glm::length(mouse - center);
        if (d0 < 4.0f)
            return true;
        float ratio = std::clamp(d1 / d0, 0.05f, 50.0f);
        if (shift && m_snapScaleStep > 0.0f)
            ratio = std::clamp(std::round(ratio / m_snapScaleStep) * m_snapScaleStep, 0.05f, 50.0f);
        s *= ratio;
        const glm::vec3 pivotP = glm::vec3(invParent * glm::vec4(pivot, 1.0f));
        t = pivotP + ratio * (m_transposeBaseT - pivotP);
    }
    WriteLocalTRS(m_selected, t, r, s);
    return true;
}

} // namespace editor

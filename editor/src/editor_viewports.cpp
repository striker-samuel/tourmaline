// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Editor viewports: multisection state + rubber-band box select +
// viewport chrome (borders and box rectangle) drawn with
// ImGui over the rendered viewports.

#include "editor_app.h"
#include "editor_asset_browser_nav.h"
#include "editor_brush_outline.h"
#include "editor_change_ui.h"
#include "editor_project_box.h"
#include "editor_sculpt_preview.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <fstream>

#include <glm/gtc/type_ptr.hpp>

#include <Engine/Renderer/cubemap.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace editor {

namespace {

// ---------------------------------------------------------------------------
// Full clip-space clipping for the ImGui 3D-wire overlays
// ---------------------------------------------------------------------------
// The overlays draw 3D wires/fills through a 2D ImGui draw list, so the
// GPU's primitive clipper is NOT in play. These helpers are the CPU twin
// of that clipper: clipping happens in CLIP space, where every frustum
// plane is LINEAR in the endpoints, so crossings are exact (interpolate
// the clip coords, then divide).
//
// The FULL six-plane set (the old code clipped only against the eye
// plane w >= eps — approximate in two ways: geometry between the eye and
// the projection's NEAR plane still drew, and the ORTHO viewports were
// never clipped at all, since ortho's w is constant 1). Both editor
// viewport projections are reversed-Z ZO (the perspective
// tour::MakeReversedZProjRH: near -> NDC z = 1, far -> 0; the swapped-args
// ortho: same), so the clip volume for w > 0 is:
//   |x| <= w, |y| <= w, 0 <= z <= w     (z == w IS the near plane)
// ---------------------------------------------------------------------------
constexpr float kOverlayClipEps = 1e-3f; // keep-plane slack (~1 mm at 1 m)

// The six keep-planes d = dot(plane, clip) >= -eps (reversed-Z ZO).
inline std::array<glm::vec4, 6> OverlayClipPlanes() {
    return {
        glm::vec4{1.0f, 0.0f, 0.0f, 1.0f},  // x + w >= 0 (left)
        glm::vec4{-1.0f, 0.0f, 0.0f, 1.0f}, // w - x >= 0 (right)
        glm::vec4{0.0f, 1.0f, 0.0f, 1.0f},  // y + w >= 0 (bottom)
        glm::vec4{0.0f, -1.0f, 0.0f, 1.0f}, // w - y >= 0 (top)
        glm::vec4{0.0f, 0.0f, 1.0f, 0.0f},  // z >= 0 (reversed-Z far side)
        glm::vec4{0.0f, 0.0f, -1.0f, 1.0f}, // w - z >= 0 (the NEAR plane)
    };
}

// Clips one world-space segment to the FULL clip volume (six planes).
// False only when the whole segment is outside some plane. Each plane
// yields a parameter interval (the distance is linear in clip coords);
// the interval intersection is exact — the endpoints land ON the
// crossing planes, exactly like the GPU clipper's emitted vertices.
bool ClipSegmentToCamera(const glm::mat4& vpm,
                         const glm::vec3& w0,
                         const glm::vec3& w1,
                         glm::vec4& out0,
                         glm::vec4& out1) {
    const glm::vec4 c0 = vpm * glm::vec4(w0, 1.0f);
    const glm::vec4 c1 = vpm * glm::vec4(w1, 1.0f);
    float t0 = 0.0f, t1 = 1.0f;
    for (const glm::vec4& p : OverlayClipPlanes()) {
        const float d0 = glm::dot(p, c0);
        const float d1 = glm::dot(p, c1);
        if (d0 < -kOverlayClipEps && d1 < -kOverlayClipEps)
            return false; // whole segment outside this plane
        if (d0 >= -kOverlayClipEps && d1 >= -kOverlayClipEps)
            continue; // whole segment inside: plane is a no-op
        // One endpoint out: the crossing at d == -eps is the exact
        // boundary point (d1 - d0 is strictly nonzero here).
        const float t = (-kOverlayClipEps - d0) / (d1 - d0);
        if (d0 < -kOverlayClipEps)
            t0 = (std::max)(t0, t); // entering: move the start up to it
        else
            t1 = (std::min)(t1, t); // leaving: trim the end back to it
        if (t0 > t1)
            return false; // the interval closed: clipped away entirely
    }
    out0 = c0 + (c1 - c0) * t0;
    out1 = c0 + (c1 - c0) * t1;
    return true;
}

// Sutherland-Hodgman clip of a world-space CONVEX polygon against the
// full clip volume (one pass per plane; crossings are exact). Fills out
// (clip-space verts, >= 3 on true — fan-triangulate for fills). out must
// hold n + 12 entries (each of the six planes adds at most two crossings
// to a convex polygon).
bool ClipPolyToCamera(const glm::mat4& vpm,
                      const glm::vec3* poly,
                      size_t n,
                      glm::vec4* out,
                      size_t& outN) {
    outN = 0;
    if (n == 0)
        return false;
    // Ring 0: the world polygon in clip space.
    std::array<glm::vec4, 64> ring{};
    if (n > ring.size())
        return false; // absurd overlay polygon: refuse, never overrun
    for (size_t i = 0; i < n; ++i)
        ring[i] = vpm * glm::vec4(poly[i], 1.0f);
    size_t count = n;
    for (const glm::vec4& p : OverlayClipPlanes()) {
        size_t m = 0;
        glm::vec4 prev = ring[count - 1];
        bool prevIn = glm::dot(p, prev) >= -kOverlayClipEps;
        for (size_t k = 0; k < count; ++k) {
            const glm::vec4 cur = ring[k];
            const bool curIn = glm::dot(p, cur) >= -kOverlayClipEps;
            if (curIn != prevIn) {
                // d is linear in the clip coords: t lands the crossing
                // exactly on the boundary plane.
                const float dPrev = glm::dot(p, prev);
                const float dCur = glm::dot(p, cur);
                const float t = (-kOverlayClipEps - dPrev) / (dCur - dPrev);
                out[m++] = prev + (cur - prev) * t;
            }
            if (curIn)
                out[m++] = cur;
            prev = cur;
            prevIn = curIn;
        }
        if (m < 3)
            return false; // fully clipped away
        for (size_t i = 0; i < m; ++i)
            ring[i] = out[i];
        count = m;
    }
    for (size_t i = 0; i < count; ++i)
        out[i] = ring[i];
    outN = count;
    return outN >= 3;
}

// Point visibility for the overlay's labels/markers: the same six-plane
// keep test on one clip-space point (the near plane included — the old
// project() lambdas only tested the eye plane, so labels for geometry
// between the eye and near drew over the view).
inline bool OverlayPointVisible(const glm::vec4& clip) {
    for (const glm::vec4& p : OverlayClipPlanes())
        if (glm::dot(p, clip) < -kOverlayClipEps)
            return false;
    return true;
}

} // namespace

ImGuiViewport* EditorApp::StageHost() const {
    // Resolve the stable ID only while drawing. ImGui destroys platform
    // windows as tabs are closed, redocked or hidden.
    if (m_uiMode && m_dockStageDetached && m_stagePlatformId)
        if (auto* host = ImGui::FindViewportByID(m_stagePlatformId))
            return host;
    return ImGui::GetMainViewport();
}

// Clip-space point -> overlay pixels (caller guarantees the point passed
// the six-plane test: w >= eps).
// Convert only at the ImGui draw boundary; Vulkan and input stay local.
ImVec2 EditorApp::OverlayScreenPx(float x, float y) const {
    const ImVec2 origin = StageHost()->Pos;
    return ImVec2(origin.x + x, origin.y + y);
}

ImVec2 EditorApp::OverlayPx(const glm::vec4& c, const ViewportRect& rect) const {
    const float inv = 1.0f / c.w;
    return OverlayScreenPx(rect.x + (c.x * inv * 0.5f + 0.5f) * rect.w,
                           rect.y + (c.y * inv * 0.5f + 0.5f) * rect.h);
}

EditorApp::BrushPointerInput EditorApp::GetBrushPointerInput() const {
    BrushPointerInput out;
    const auto& pen = m_input.pen();
    out.ctrl =
        m_input.isKeyHeld(tour::Key::LeftControl) || m_input.isKeyHeld(tour::Key::RightControl);
    out.shift = m_input.isKeyHeld(tour::Key::LeftShift) || m_input.isKeyHeld(tour::Key::RightShift);
    out.pen = pen.inProximity;
    out.eraser = out.pen && pen.eraser;
    out.pressure = out.pen ? std::clamp(pen.pressure(), 0.0f, 1.0f) : 1.0f;
    out.pressed = out.pen ? m_input.isPenPressed()
                          : m_input.isMouseButtonPressed(::tour::TOUR_MOUSE_BUTTON_LEFT);
    out.held = out.pen ? pen.down : m_input.isMouseButtonHeld(::tour::TOUR_MOUSE_BUTTON_LEFT);
    out.released = m_input.isPenReleased() ||
                   (!out.pen && m_input.isMouseButtonReleased(::tour::TOUR_MOUSE_BUTTON_LEFT));
    out.screenX = out.pen ? pen.x : float(m_input.getMouseX());
    out.screenY = out.pen ? pen.y : float(m_input.getMouseY());

    LocateBrushPointer(out);
    return out;
}

void EditorApp::LocateBrushPointer(BrushPointerInput& out) const {
    if (out.pen) {
        // A stylus can paint in any visible viewport, even if the mouse
        // pointer is parked over a different panel or viewport.
        for (int i = 0; i < ViewportCount(); ++i) {
            const ViewportRect& rect = m_viewports[i].rect;
            if (rect.w <= 0.0f || rect.h <= 0.0f)
                continue;
            if (out.screenX >= rect.x && out.screenY >= rect.y && out.screenX < rect.x + rect.w &&
                out.screenY < rect.y + rect.h) {
                out.viewport = i;
                out.inViewport = true;
                break;
            }
        }
    } else {
        out.viewport = std::clamp(m_activeVp, 0, ViewportCount() - 1);
        const ViewportRect& rect = m_viewports[out.viewport].rect;
        out.inViewport = out.screenX >= rect.x && out.screenY >= rect.y &&
                         out.screenX < rect.x + rect.w && out.screenY < rect.y + rect.h;
    }
    const ViewportRect& rect = m_viewports[out.viewport].rect;
    out.x = out.screenX - rect.x;
    out.y = out.screenY - rect.y;
}

bool EditorApp::IsSelected(uint32_t node) const {
    return std::find(m_selection.begin(), m_selection.end(), node) != m_selection.end();
}

// Every route into the scene selection must retire the previous inspector
// target. Otherwise a marquee can change the gizmo while the inspector
// still edits the World or a material. Keep Back for material-to-material travel.
void EditorApp::ResetInspectorFocus(InspectorPage next) {
    m_worldSelected = next == InspectorPage::World;
    ClearNonDagSelection();
    ClearAssetBrowserSelection(m_assetsSel, m_assetsSelSet, m_assetsAnchor);
    if (next != InspectorPage::Material) {
        m_materialFocus = UINT32_MAX;
        m_materialTrail.clear();
    }
}

void EditorApp::SetSelection(uint32_t node) {
    if (node != UINT32_MAX && !m_editorCams.empty())
        ActiveCam().terrainFocus.reset();
    ResetInspectorFocus(InspectorPage::Node);
    m_selection.clear();
    if (node != UINT32_MAX) {
        m_selection.push_back(node);
        m_selected = node;
    } else {
        m_selected = UINT32_MAX;
    }
    // Node change invalidates sub-object highlights that pointed elsewhere.
    if (m_selFaceNode != node && m_selFaceNode != UINT32_MAX && m_selMode == SelMode::Face) {
        m_selFaceNode = UINT32_MAX;
        m_selFaceTri = UINT32_MAX;
    }
    if (m_selVertNode != node && m_selVertNode != UINT32_MAX && m_selMode == SelMode::Vertex) {
        m_selVertNode = UINT32_MAX;
        m_selVertIdx = UINT32_MAX;
    }
    if (node == UINT32_MAX)
        ClearSubSelection();
}

void EditorApp::ClearSubSelection() {
    m_selFaceNode = UINT32_MAX;
    m_selFaceTri = UINT32_MAX;
    m_selVertNode = UINT32_MAX;
    m_selVertIdx = UINT32_MAX;
}

void EditorApp::SelectPrevNode() {
    if (!m_world || m_world->m_hierarchy.hierarchy.empty())
        return;
    const uint32_t n = uint32_t(m_world->m_hierarchy.hierarchy.size());
    uint32_t cur = (m_selected == UINT32_MAX || m_selected >= n) ? 0 : m_selected;
    cur = (cur == 0) ? n - 1 : cur - 1;
    SetSelection(cur);
    m_revealNode = cur;
}

void EditorApp::SelectNextNode() {
    if (!m_world || m_world->m_hierarchy.hierarchy.empty())
        return;
    const uint32_t n = uint32_t(m_world->m_hierarchy.hierarchy.size());
    uint32_t cur = (m_selected == UINT32_MAX || m_selected >= n) ? 0 : m_selected;
    cur = (cur + 1 >= n) ? 0 : cur + 1;
    SetSelection(cur);
    m_revealNode = cur;
}

void EditorApp::QuickView(ViewMode mode, bool rays) {
    if (rays) {
        auto inspector = m_raySettings;
        inspector.view = RayInspection::index(RayInspection::views, "layers");
        m_activeVp = 0;
        SetRayInspection(&inspector);
        return;
    }
    if (m_rayPanel)
        SetRayInspection(nullptr);
#if defined(DS_DEBUG_VIZ)
    if (m_lightReport.active())
        SetLightingMode(lighting::Mode::Off);
#endif
    if (mode == ViewMode::Meshlets)
        ModalViewMeshlets();
    else if (mode == ViewMode::Baked)
        ModalViewBaked();
    else if (mode == ViewMode::MatCap || mode == ViewMode::Lods)
        m_viewports[0].viewMode = mode;
    else
        ActiveViewMode() = mode;
    if (mode == ViewMode::Lit)
        m_litView = 0;
}

void EditorApp::DrawSelectionRadial() {
    // Q hosts view sequences and selection tools. All accelerators are local to the popup.
    if (m_showSelRadial) {
        ImGui::OpenPopup("##selRadial");
        m_selRadialPos = ImGui::GetIO().MousePos;
        // Grow towards the viewport interior so the terrain controls
        // are reachable when Q is pressed at the bottom or right edge.
        const auto center = StageHost()->GetCenter();
        ImGui::SetNextWindowViewport(StageHost()->ID);
        ImGui::SetNextWindowPos(
            m_selRadialPos,
            ImGuiCond_Always,
            {m_selRadialPos.x > center.x ? 1.f : 0.f, m_selRadialPos.y > center.y ? 1.f : 0.f});
        m_showSelRadial = false;
    }
    const bool radialOpen = ImGui::BeginPopup("##selRadial");
    m_selRadialOpen = radialOpen; // modal keys pause while it owns 1/2/3
    if (!radialOpen)
        return;
    ImGui::TextDisabled("Quick views  (Q)");
    struct Choice {
        ImGuiKey key;
        const char* text;
        ViewMode mode;
        bool rays = false;
    };
    constexpr Choice views[] = {
        {ImGuiKey_A, "A   Lit", ViewMode::Lit},
        {ImGuiKey_S, "S   Unlit", ViewMode::Unlit},
        {ImGuiKey_D, "D   MatCap", ViewMode::MatCap},
        {ImGuiKey_R, "R   RT world", ViewMode::Lit, true},
        {ImGuiKey_F, "F   Baked GI", ViewMode::Baked},
        {ImGuiKey_G, "G   Meshlets", ViewMode::Meshlets},
        {ImGuiKey_Z, "Z   LODs", ViewMode::Lods},
        {ImGuiKey_X, "X   Cascades", ViewMode::Cascades},
    };
    const bool hotkeys =
        !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive() && ImGui::GetIO().KeyMods == 0;
    for (size_t i = 0; i < std::size(views); ++i) {
        const auto& item = views[i];
        if (i % 2)
            ImGui::SameLine();
        const bool active = ActiveViewMode() == item.mode && item.rays == m_rayPanel;
        if (ImGui::Selectable(item.text, active, 0, ImVec2(ImGui::GetFontSize() * 7.5f, 0)) ||
            (hotkeys && ImGui::IsKeyPressed(item.key, false))) {
            QuickView(item.mode, item.rays);
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::Separator();
    ImGui::TextDisabled("Select mode (Q)");
    ImGui::Separator();
    const SelMode modes[3] = {SelMode::Mesh, SelMode::Face, SelMode::Vertex};
    const char* hints[3] = {"object nodes", "one triangle", "one vertex"};
    for (int i = 0; i < 3; ++i) {
        char label[64];
        std::snprintf(label,
                      sizeof(label),
                      "%s  (%d)%s",
                      SelModeName(modes[i]),
                      i + 1,
                      m_selMode == modes[i] ? "  *" : "");
        if (ImGui::Selectable(label, m_selMode == modes[i])) {
            m_selMode = modes[i];
            ClearSubSelection();
            Log(std::string("Selection mode: ") + SelModeName(m_selMode) + " (" + hints[i] +
                ", highlight only).");
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s highlight; gizmo stays on the node.", hints[i]);
    }
    ImGui::Separator();
    ImGui::TextDisabled("Gizmo space");
    {
        // Handle orientation (World default): World = scene axes, Local =
        // the node's rotated axes (scale is always local — no TRS form).
        const GizmoSpace spaces[2] = {GizmoSpace::World, GizmoSpace::Local};
        for (int i = 0; i < 2; ++i) {
            char label[64];
            std::snprintf(label,
                          sizeof(label),
                          "%s%s",
                          GizmoSpaceName(spaces[i]),
                          m_gizmoSpace == spaces[i] ? "  *" : "");
            if (ImGui::Selectable(label, m_gizmoSpace == spaces[i])) {
                ChooseGizmoSpace(spaces[i]);
                ImGui::CloseCurrentPopup();
            }
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Translate/rotate align to the selected "
                              "axes. Scale is always local (per-axis world scaling of "
                              "a rotated node has no TRS form).");
    }
    ImGui::Separator();
    ImGui::TextDisabled("Gizmo pivot");
    {
        // Where the gizmo sits + the rotate/scale math origin (Node
        // default = as before; BoundsCenter = the selection's subtree
        // AABB center, rotate/scale act about it).
        const GizmoPivot pivots[2] = {GizmoPivot::Node, GizmoPivot::BoundsCenter};
        for (int i = 0; i < 2; ++i) {
            char label[64];
            std::snprintf(label,
                          sizeof(label),
                          "%s%s",
                          GizmoPivotName(pivots[i]),
                          m_gizmoPivot == pivots[i] ? "  *" : "");
            if (ImGui::Selectable(label, m_gizmoPivot == pivots[i])) {
                ChooseGizmoPivot(pivots[i]);
                ImGui::CloseCurrentPopup();
            }
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Bounds center: the gizmo sits at the "
                              "selection's subtree AABB center; rotate/scale act "
                              "ABOUT it (translate compensates). Falls back to the "
                              "node origin without mesh bounds.");
    }
    if (m_landscape.loaded() && m_tool == Tool::Select && m_selMode == SelMode::Mesh) {
        ImGui::Separator();
        ImGui::TextDisabled("Snap to terrain");
        ImGui::Checkbox("Raw heightfield", &m_snapRawField);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Off uses near terrain triangles and permanent surface bumps.\n"
                              "On samples the editable heights directly.");
        ImGui::SetNextItemWidth(92.f);
        ImGui::DragFloat("Offset (m)",
                         &m_terrainClearance,
                         .01f,
                         -4096.f,
                         4096.f,
                         "%.3f",
                         ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Use a negative offset to embed rocks or roots.");
        ImGui::SetNextItemWidth(92.f);
        ImGui::DragFloat("Embed (%)",
                         &m_terrainEmbedPercent,
                         .25f,
                         0.f,
                         100.f,
                         "%.2f",
                         ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Lower each anchor by this percentage of its subtree's world height, "
                              "then add the offset.");
        ImGui::BeginDisabled(m_selection.empty() || m_gizmoDragging || m_transposeDrag);
        const auto snap = [&](GroundAnchor anchor, const char* label, const char* help) {
            if (ImGui::Selectable(label)) {
                if (const auto error = SnapToTerrain(
                        {anchor, m_snapRawField}, m_terrainClearance, m_terrainEmbedPercent)) {
                    const std::string_view reason(error);
                    if (reason == "outside_map")
                        Log("Nothing moved. A selected anchor is outside the terrain.");
                    else if (reason == "contact_limit")
                        Log("Nothing moved. Select fewer props or use Snap bases for large "
                            "meshes.");
                    else if (reason == "no_static_geometry")
                        Log("Contact requires static mesh vertices. Use Snap origins for "
                            "locators.");
                    else if (reason == "scene_root")
                        Log("Select individual objects to snap instead of the scene root.");
                    else
                        Log("Nothing moved. Check the selection and terrain.");
                }
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", help);
        };
        snap(GroundAnchor::Origin,
             "Snap origins",
             "Set each selected root's origin on the terrain. Children move with their parent.");
        snap(GroundAnchor::Base,
             "Snap bases",
             "Set the bottom center of each selected subtree's bounds on the terrain.");
        snap(GroundAnchor::Contact,
             "Snap contacts",
             "Use the static mesh vertex with the smallest vertical gap to the terrain.\n"
             "Useful for tilted logs and stones. Keep the selection under 65,536 vertices.");
        ImGui::EndDisabled();
    }
    ImGui::Separator();
    ImGui::TextDisabled("Q reopens  |  1/2/3 picks while open");
    // Typing an offset such as -0.125 must not switch selection mode.
    const bool typing = ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive();
    for (int i = 0; !typing && i < 3; ++i) {
        if (ImGui::IsKeyPressed(ImGuiKey(ImGuiKey_1 + i))) {
            m_selMode = modes[i];
            ClearSubSelection();
            Log(std::string("Selection mode: ") + SelModeName(m_selMode));
            ImGui::CloseCurrentPopup();
            break;
        }
    }
    ImGui::EndPopup();
}

void EditorApp::AddToSelection(uint32_t node) {
    if (node == UINT32_MAX)
        return;
    ResetInspectorFocus(InspectorPage::Node);
    if (IsSelected(node))
        return;
    m_selection.push_back(node);
    m_selected = node; // newest = primary
}

void EditorApp::ToggleSelection(uint32_t node) {
    if (node == UINT32_MAX)
        return;
    ResetInspectorFocus(InspectorPage::Node);
    auto it = std::find(m_selection.begin(), m_selection.end(), node);
    if (it != m_selection.end()) {
        m_selection.erase(it);
        if (m_selected == node)
            m_selected = m_selection.empty() ? UINT32_MAX : m_selection.back();
    } else {
        m_selection.push_back(node);
        m_selected = node;
    }
}

void EditorApp::SelectRange(uint32_t node) {
    // Shift-click: contiguous VISIBLE range between the primary and the
    // clicked row (outliner order); falls back to single select when the
    // anchor is gone (deleted/collapsed away).
    ResetInspectorFocus(InspectorPage::Node);
    ClearSubSelection();
    if (node < m_world->m_hierarchy.hierarchy.size()) {
        const auto it = std::find(m_outliner.order.begin(), m_outliner.order.end(), node);
        const auto anchor = std::find(m_outliner.order.begin(), m_outliner.order.end(), m_selected);
        if (it != m_outliner.order.end() && anchor != m_outliner.order.end() &&
            m_selected != UINT32_MAX) {
            size_t a = size_t(anchor - m_outliner.order.begin());
            size_t b = size_t(it - m_outliner.order.begin());
            if (a > b)
                std::swap(a, b);
            m_selection.clear();
            for (size_t i = a; i <= b; ++i)
                m_selection.push_back(m_outliner.order[i]);
            m_selected = node;
            return;
        }
    }
    SetSelection(node);
}

void EditorApp::ClearSelection(InspectorPage next) {
    ResetInspectorFocus(next);
    m_selection.clear();
    m_selected = UINT32_MAX;
    ClearSubSelection();
}

void EditorApp::SelectWorldNode() {
    ClearSelection(InspectorPage::World);
}

uint32_t EditorApp::FindSunNode() const {
    if (!m_world)
        return UINT32_MAX;
    for (const ::tour::LightRow& _row : m_world->m_hierarchy.tables.lights) {
        const ::tour::NodeId node = _row.node;
        const auto& li = _row.light;
        (void)li;
        if (const ::tour::SceneLight* L = FindNodeLight(node))
            if (L->type == ::tour::SceneLight::Type::Directional)
                return node;
    }
    return UINT32_MAX;
}

void EditorApp::FinishBoxSelect() {
    if (!m_world)
        return;
    const EditorViewport& vp = m_viewports[std::clamp(m_vpBoxVp, 0, kMaxViewports - 1)];
    ApplyBoxSelect(vp, {m_vpBoxX0, m_vpBoxY0}, {m_vpBoxX1, m_vpBoxY1}, m_vpBoxAdditive);
}

std::span<const uint32_t> EditorApp::CollectBoxNodes(const EditorViewport& vp,
                                                     glm::vec2 start,
                                                     glm::vec2 end) const {
    const float x0 = std::min(start.x, end.x);
    const float x1 = std::max(start.x, end.x);
    const float y0 = std::min(start.y, end.y);
    const float y1 = std::max(start.y, end.y);
    const glm::uvec2 ext(uint32_t(vp.rect.w), uint32_t(vp.rect.h));
    const auto& world = *m_world;
    const auto& scene = world.m_hierarchy;
    const PickBounds::BoxQuery query{
        vp.viewProj, {x0, y0, x1, y1}, ext, scene.hierarchy.size(), HelperMain(vp)};
    return PickCandidates().BoxNodes(
        query, scene.hidden, [&](const PickBounds::Entry& item, bool inside) {
            if (!tour::IsVisibleNode(scene, int(item.node)))
                return false;
            if (inside)
                return true;
            const auto* mesh = world.GetMesh(item.mesh);
            if (!mesh)
                return false;
            const auto clip = vp.viewProj * scene.globalTransform[item.node];
            const auto box =
                picking::ProjectBox(clip, mesh->geometry.aabbMin, mesh->geometry.aabbMax);
            return box.intersects() && box.hi.x * ext.x >= x0 && box.lo.x * ext.x <= x1 &&
                   box.hi.y * ext.y >= y0 && box.lo.y * ext.y <= y1;
        });
}

void EditorApp::ApplyBoxSelect(const EditorViewport& vp,
                               glm::vec2 start,
                               glm::vec2 end,
                               bool additive) {
    if (vp.rect.w < 1 || vp.rect.h < 1)
        return;
    const auto hits = CollectBoxNodes(vp, start, end);
    if (!additive || !hits.empty())
        ResetInspectorFocus(InspectorPage::Node);
    if (!additive || m_selection.empty())
        m_selection.assign(hits.begin(), hits.end());
    else if (!hits.empty() &&
             !std::equal(m_selection.begin(), m_selection.end(), hits.begin(), hits.end())) {
        std::vector<uint8_t> selected(m_world->m_hierarchy.hierarchy.size());
        for (auto node : m_selection)
            if (node < selected.size())
                selected[node] = 1;
        for (auto node : hits)
            if (!selected[node])
                m_selection.push_back(node);
    }
    const bool keepPrimary = IsSelected(m_selected);
    // Primary: keep the previous primary when still selected, else last.
    if (!keepPrimary)
        m_selected = m_selection.empty() ? UINT32_MAX : m_selection.back();
    ClearSubSelection(); // box select is node-level (mesh mode)
    if (!m_selection.empty())
        Log("Box select: " + std::to_string(m_selection.size()) + " node(s) selected.");
}

void EditorApp::DrawLightViewControls() {
    bool dual = m_vpLayout == 2;
    if (ImGui::Checkbox("Look through light in clay", &dual))
        SetViewportLayout(dual ? 2 : 0);
    if (m_vpLayout != 2)
        return;
    const auto* l = FindNodeLight(m_selected);
    if (l && l->type == tour::SceneLight::Type::Point) {
        ImGui::SetNextItemWidth(86.f);
        ImGui::Combo("Point face", &m_lightFace, kLightFaces, 6);
    }
}

void EditorApp::DrawTerrainHelpers(ImDrawList* dl) {
    if (m_vpLayout == 2 || !m_landscape.loaded() || !m_world || ViewportCount() < 2)
        return;
    const auto& f = m_world->terrainSource.hfield;
    for (int i = 0; i < ViewportCount(); ++i) {
        if (i == LiveViewViewport())
            continue;
        const auto& vp = m_viewports[i];
        const auto& c = m_editorCams[vp.camIdx];
        const auto r = vp.rect;
        if (r.w < 2 || r.h < 2)
            continue;
        dl->PushClipRect(OverlayScreenPx(r.x, r.y), OverlayScreenPx(r.x + r.w, r.y + r.h), true);
        constexpr int count = 36;
        const float span = c.type == EditorCam::Type::Orthographic ? c.orthoHalfH : c.dist;
        const float step =
            std::min(f.meta.worldSize, 2.f * span * std::max(1.f, r.w / r.h)) / count;
        glm::vec3 lastRow[count + 1]{};
        auto line = [&](glm::vec3 a, glm::vec3 b) {
            glm::vec4 p, q;
            if (ClipSegmentToCamera(vp.viewProj, a, b, p, q))
                dl->AddLine(OverlayPx(p, r), OverlayPx(q, r), IM_COL32(105, 176, 160, 130));
        };
        for (int z = 0; z <= count; ++z) {
            glm::vec3 previous{};
            for (int x = 0; x <= count; ++x) {
                auto p = c.target + glm::vec3(x - count / 2, 0, z - count / 2) * step;
                p.x = std::clamp(p.x, f.meta.originX, f.meta.originX + f.meta.worldSize);
                p.z = std::clamp(p.z, f.meta.originZ, f.meta.originZ + f.meta.worldSize);
                p.y = smvk::terrain::SampleHeight(f, p.x, p.z);
                if (x)
                    line(previous, p);
                if (z)
                    line(lastRow[x], p);
                lastRow[x] = previous = p;
            }
        }
        dl->PopClipRect();
    }
}

void EditorApp::BindWorldNotes(bool reload) {
    auto path = m_world ? TourTarget() : std::string{};
    if (!path.empty())
        path += ".notes";
    if (reload || path != m_notes.path) {
        m_notes.bind(std::move(path), m_world ? ActiveCam().pivot() : glm::vec3{}, reload);
        for (auto& reading : m_noteReading)
            reading = {};
    }
}

tcp::Result EditorApp::TcpNotes(const tcp::Action& a) {
    using Op = tcp::NoteOp;
    static_assert(std::tuple_size_v<decltype(a.note.text)> == tour::notes::maxText + 1);
    BindWorldNotes();
    auto& doc = m_notes;
    if (doc.path.empty() || doc.loadError)
        return {"notes_unavailable"};
    const auto& c = a.note;
    if (c.op != Op::Status && c.revision != doc.revision)
        return {"stale_notes"};
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& info = result.data.emplace<tcp::NotesInfo>();
    if (c.op == Op::Get) {
        if (c.index < 0 || size_t(c.index) >= doc.list.size())
            return {"bad_note_index"};
        const auto& note = doc.list[size_t(c.index)];
        info.index = c.index;
        info.position = {note.point.x, note.point.y, note.point.z};
        info.kind = unsigned(note.kind);
        info.offset = c.offset;
        info.text = note.text;
    } else if (c.op != Op::Status) {
        if (a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if (!m_tcpConfig.projectWrites)
            return {"project_read_only"};
        if (!ProjectRelativePath(doc.path).starts_with("content/"))
            return {"outside_project"};
        if (doc.dirty())
            return {"notes_draft"};
        const tour::notes::Note draft{
            {a.points[0], a.points[1], a.points[2]}, int(c.kind), c.text.data()};
        if (const char* error =
                doc.commit(c.revision, c.index, c.op == Op::Delete ? nullptr : &draft))
            return {error};
        if (c.op != Op::Delete)
            m_presence.mark(m_tcpScene, a.session, draft.point);
        doc.select(-1, ActiveCam().pivot());
    }
    info.total = unsigned(doc.list.size());
    info.revision = doc.revision;
    info.dirty = doc.dirty();
    info.conflict = doc.conflict;
    return result;
}

void EditorApp::DrawWorldNotesPanel() {
    BindWorldNotes();
    auto& state = m_notes;
    const auto& path = state.path;
    if (!m_uiMode || !m_showNotes)
        return;
    ImGui::SetNextWindowSize({25 * ImGui::GetFontSize(), 29 * ImGui::GetFontSize()},
                             ImGuiCond_FirstUseEver);
    m_panelWindows.prepare("World notes");
    if (!ImGui::Begin("World notes", &m_showNotes)) {
        ImGui::End();
        return;
    }
    ImGui::Checkbox("Note markers", &m_showMarkers);
    ImGui::SameLine();
    ImGui::Checkbox("TCP pointers", &m_showPointers);
    if (path.empty() || state.loadError) {
        ImGui::TextWrapped("%s",
                           path.empty() ? "Open a scene to add notes."
                                        : "Cannot read notes. Repair the file and reload.");
        if (state.loadError && ImGui::Button("Reload"))
            BindWorldNotes(true);
        ImGui::End();
        return;
    }
    const auto filename = std::filesystem::path(path).filename().string();
    ImGui::TextWrapped("%s", filename.c_str());
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", path.c_str());
    const bool pending = state.dirty();
    if (state.conflict) {
        ImGui::PushStyleColor(ImGuiCol_Text, ui::changeColors.conflict);
        ImGui::TextWrapped("Notes changed on disk. Reload before saving.");
        ImGui::PopStyleColor();
    }
    if (pending) {
        if (ImGui::Button("Discard draft"))
            state.select(state.selected, ActiveCam().pivot());
    } else {
        if (ImGui::Button("Reload"))
            BindWorldNotes(true);
        if (state.loadError) {
            ImGui::End();
            return;
        }
        ImGui::SameLine();
        if (ImGui::Button("New at target"))
            state.select(-1, ActiveCam().pivot());
    }
    const auto& style = ImGui::GetStyle();
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + ImGui::CalcTextSize("Use pivot").x +
            2 * style.FramePadding.x <=
        ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
        ImGui::SameLine();
    const bool selected = tour::IsLiveSlot(m_world->m_hierarchy, m_selected);
    ImGui::BeginDisabled(!selected);
    if (ImGui::Button("Use pivot"))
        state.point = GizmoPivotPoint();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Copy the current selection pivot into World XYZ.");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(state.dirty());
    if (ImGui::BeginListBox("##notes", {-1, 5 * ImGui::GetTextLineHeightWithSpacing()})) {
        for (int i = 0; i < int(state.list.size()); ++i) {
            const auto& n = state.list[i];
            ImGui::PushID(i);
            ImGui::PushStyleColor(ImGuiCol_Text, tour::notes::colors[n.kind]);
            const auto label = std::to_string(i + 1) + "  " + tour::notes::labels[n.kind] + "  " +
                               n.text.substr(0, n.text.find('\n'));
            if (ImGui::Selectable(label.c_str(), state.selected == i))
                state.select(i, ActiveCam().pivot());
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
        ImGui::EndListBox();
    }
    ImGui::EndDisabled();
    ImGui::InputFloat3("World XYZ", &state.point.x);
    ui::PendingBar(state.point != state.initialPoint);
    ImGui::Combo("Category", &state.kind, tour::notes::labels, int(std::size(tour::notes::labels)));
    ui::PendingBar(state.kind != state.initialKind);
    ImGui::InputTextMultiline(
        "##body", state.text, sizeof(state.text), {-1, 4 * ImGui::GetTextLineHeightWithSpacing()});
    const bool editing = state.selected >= 0;
    const tour::notes::Note draft{state.point, state.kind, state.text};
    ui::PendingBar(editing ? draft.text != state.list[size_t(state.selected)].text
                           : !draft.text.empty());
    auto commit = [&](const tour::notes::Note* replacement) {
        state.error = state.commit(state.revision, state.selected, replacement);
        if (!state.error)
            state.select(-1, ActiveCam().pivot());
    };
    ImGui::BeginDisabled(state.conflict || !draft.valid() ||
                         (!editing && state.list.size() >= tour::notes::limit));
    if (ui::SaveChanges(state.dirty(), editing ? "Save changes" : "Add note"))
        commit(&draft);
    ImGui::EndDisabled();
    if (state.selected >= 0 && !state.dirty() && !state.conflict) {
        ImGui::SameLine();
        if (ImGui::Button("Delete..."))
            ImGui::OpenPopup("Delete note?");
        if (ImGui::BeginPopupModal("Delete note?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (ImGui::Button("Delete permanently")) {
                commit(nullptr);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }
    if (state.error && !state.conflict)
        ImGui::TextWrapped("Save failed. Check folder permissions and try again.");
    ImGui::End();
}

void EditorApp::DrawViewportChrome() {
    if (m_uiMode && !m_dockViewportVisible)
        return;
    auto* viewport = m_uiMode ? ImGui::FindWindowByName("Viewport") : nullptr;
    ImDrawList* dl = viewport ? viewport->DrawList : ImGui::GetBackgroundDrawList();
    DrawTerrainHelpers(dl);
    // Keep projected markers with the stage image, behind its tools, menus
    // and floating windows. This also covers detached and helper viewports
    // where the live renderer's debug pass may not be present.
    DrawGiVolumePreviewOverlay(dl);
    DrawCaptureBallOverlay(dl);
    DrawBakeDensityOverlay(dl);
    DrawOctreePreviewOverlay(dl);
    DrawPlacementOverlay(dl);
    if (m_world && ((m_showMarkers && !m_notes.list.empty()) ||
                    (m_showPointers && m_presence.scene == m_tcpScene))) {
        for (int i = 0; i < ViewportCount(); ++i) {
            const auto& vp = m_viewports[i];
            const auto& r = vp.rect;
            if (r.w < 2 || r.h < 2 || vp.viewMode == ViewMode::FlatUv0 ||
                vp.viewMode == ViewMode::FlatUv1)
                continue;
            const auto lo = OverlayScreenPx(r.x, r.y);
            const auto hi = OverlayScreenPx(r.x + r.w, r.y + r.h);
            const tour::notes::View view{vp.viewProj, lo, {hi.x - lo.x, hi.y - lo.y}};
            dl->PushClipRect(lo, hi, true);
            if (m_showPointers)
                m_presence.draw(*dl, view, m_tcpScene, glm::vec3(vp.frame.cameraPos));
            if (m_showMarkers) {
                const auto focus =
                    m_uiMode ? ImGui::GetMousePos() : ImVec2((lo.x + hi.x) / 2, (lo.y + hi.y) / 2);
                tour::notes::draw(*dl, view, m_notes.list, focus, m_noteReading[i]);
            }
            dl->PopClipRect();
        }
    }
    if (m_world && m_showSculptChanges && !m_landscape.before.empty()) {
        for (int i = 0; i < ViewportCount(); ++i) {
            const auto& vp = m_viewports[i];
            const auto& rect = vp.rect;
            if (rect.w < 2.f || rect.h < 2.f || vp.viewMode == ViewMode::FlatUv0 ||
                vp.viewMode == ViewMode::FlatUv1)
                continue;
            dl->PushClipRect(OverlayScreenPx(rect.x, rect.y),
                             OverlayScreenPx(rect.x + rect.w, rect.y + rect.h),
                             true);
            brush::DrawStrokeChanges(*dl,
                                     m_world->terrainSource.hfield,
                                     m_landscape,
                                     [&](glm::vec3 world) -> std::optional<ImVec2> {
                                         const auto clip = vp.viewProj * glm::vec4(world, 1);
                                         if (clip.w <= 0 || clip.z < 0 || clip.z > clip.w)
                                             return {};
                                         return OverlayPx(clip, rect);
                                     });
            dl->PopClipRect();
        }
    }
    // Scene viewport rectangles are host-window-local; ImGui draw lists
    // and SetNextWindowPos use desktop/global screen coordinates.
    const ImVec2 origin = StageHost()->Pos;
    const int count = ViewportCount();
    for (int i = 0; i < count; ++i) {
        const EditorViewport& vp = m_viewports[i];
        const bool active = (i == m_activeVp);
#if defined(DS_DEBUG_VIZ)
        if (m_lightReport.active() && i == LiveViewViewport())
            DrawLightingLegend(dl, vp.rect);
#endif
        if (m_vpLayout == 2 && i == 1) {
            auto a = OverlayScreenPx(vp.rect.x, vp.rect.y);
            auto b = OverlayScreenPx(vp.rect.x + vp.rect.w, vp.rect.y + vp.rect.h);
            dl->PushClipRect(a, b, true);
            BoundCameraPose pose{};
            const bool valid = BoundCameraPoseFor(1, pose);
            const auto* light = FindNodeLight(m_selected);
            char label[144];
            if (valid && light) {
                bool spot = light->type == tour::SceneLight::Type::Spot;
                std::snprintf(label,
                              sizeof(label),
                              "Clay   /   %s   /   %.1f deg   /   #%u",
                              spot ? "Spot" : kLightFaces[m_lightFace],
                              pose.fovYDeg,
                              m_selected);
                if (spot) {
                    const ImVec2 center{(a.x + b.x) * .5f, (a.y + b.y) * .5f};
                    const float radius = std::max(1.f, (b.y - a.y) * .5f - 1);
                    dl->AddCircle(center, radius, IM_COL32(255, 195, 103, 230), 96, 1.5f);
                    const float inner = std::clamp(std::tan(light->innerConeAngle) /
                                                       std::tan(.5f * glm::radians(pose.fovYDeg)),
                                                   0.f,
                                                   1.f);
                    if (inner > 0 && inner < 1)
                        dl->AddCircle(center, radius * inner, IM_COL32(255, 225, 182, 155), 96);
                }
            } else {
                dl->AddRectFilled(a, b, IM_COL32(28, 32, 36, 255));
                std::snprintf(label, sizeof(label), "Select a spot or point light");
            }
            dl->AddRectFilled(
                a, {b.x, a.y + ImGui::GetTextLineHeight() + 10}, IM_COL32(15, 18, 22, 220));
            dl->AddText({a.x + 7, a.y + 5}, IM_COL32(255, 214, 149, 255), label);
            dl->PopClipRect();
        }
        // Shared present cadence across all panes. ImGui averages the SDL
        // frame intervals, including throttling. This is not a GPU timer.
        const float fps = ImGui::GetIO().Framerate;
        if (m_uiMode && i == LiveViewViewport() && m_wysiwygValid && fps > 0 && vp.rect.w >= 196 &&
            vp.rect.h >= 80) {
            char label[180];
            BoundCameraPose pose{};
            if (!BoundCameraPoseFor(i, pose)) {
                const auto& cam = m_editorCams[vp.camIdx];
                pose.eye = EditorCamEye(cam);
                pose.fwd = glm::normalize(cam.target - pose.eye);
            }
            std::snprintf(label,
                          sizeof(label),
                          "%.0f FPS   %.1f ms\ncam  %.2f  %.2f  %.2f\nfwd  %.3f  %.3f  %.3f",
                          fps,
                          1000.f / fps,
                          pose.eye.x,
                          pose.eye.y,
                          pose.eye.z,
                          pose.fwd.x,
                          pose.fwd.y,
                          pose.fwd.z);
            const auto size = ImGui::CalcTextSize(label);
            const auto p = OverlayScreenPx(vp.rect.x + 10, vp.rect.y + 10);
            const auto end = OverlayScreenPx(vp.rect.x + vp.rect.w, vp.rect.y + vp.rect.h);
            dl->PushClipRect(p, end, true);
            dl->AddRectFilled(
                p, {p.x + size.x + 16, p.y + size.y + 8}, IM_COL32(17, 20, 24, 202), 4);
            dl->AddText({p.x + 8, p.y + 4}, IM_COL32_WHITE, label);
            const auto& pick = m_focusPick;
            if (pick.armed || pick.dragging || pick.pending ||
                (pick.miss && ImGui::GetTime() < pick.missUntil)) {
                char hint[112];
                if (pick.armed)
                    std::snprintf(
                        hint, sizeof(hint), "Click to focus   Drag to adjust blur   Esc cancel");
                else if (pick.miss)
                    std::snprintf(hint, sizeof(hint), "No surface here");
                else if (pick.pending)
                    std::snprintf(hint, sizeof(hint), "Picking focus...");
                else
                    std::snprintf(hint,
                                  sizeof(hint),
                                  "Focus %.2f m   Blur %.1f px",
                                  m_renderQuality.dofFocusDistance,
                                  pick.radius);
                const auto sz = ImGui::CalcTextSize(hint);
                const float y = p.y + size.y + 12;
                dl->AddRectFilled(
                    {p.x, y}, {p.x + sz.x + 16, y + sz.y + 8}, IM_COL32(17, 20, 24, 220), 4);
                dl->AddText({p.x + 8, y + 4}, IM_COL32_WHITE, hint);
                if (pick.dragging || pick.pending) {
                    const auto at = OverlayScreenPx(vp.rect.x + pick.uv.x * vp.rect.w,
                                                    vp.rect.y + pick.uv.y * vp.rect.h);
                    dl->AddCircle(at, 11, IM_COL32(0, 0, 0, 205), 32, 4);
                    dl->AddCircle(at, 11, IM_COL32_WHITE, 32, 2);
                }
            }
            dl->PopClipRect();
        }
        if (HelperMain(vp) && vp.rect.w >= 165 && vp.rect.h >= 65)
            dl->AddText({origin.x + vp.rect.x + 8,
                         origin.y + vp.rect.y + vp.rect.h - ImGui::GetTextLineHeight() - 6},
                        IM_COL32(241, 195, 115, 245),
                        "Main frustum only");
        dl->AddRect(ImVec2(origin.x + vp.rect.x, origin.y + vp.rect.y),
                    ImVec2(origin.x + vp.rect.x + vp.rect.w, origin.y + vp.rect.y + vp.rect.h),
                    active ? IM_COL32(120, 200, 255, 220) : IM_COL32(70, 70, 76, 180),
                    0.0f,
                    0,
                    active ? 2.0f : 1.0f);
    }
    // ASSET DROP TARGETS: while an asset drag is in flight (the browser's
    // mesh/material tiles), a transparent window covers each visible
    // viewport — drop a MESH asset to add a scene reference, a MATERIAL
    // asset to assign it to the selection. The overlay exists ONLY
    // during the drag (no clicks consumed otherwise; the highlight tint
    // shows the drop zone).
    if (const ImGuiPayload* payload = ImGui::GetDragDropPayload()) {
        const bool isMesh = payload->IsDataType("VT_ASSET_MESH");
        const bool isMat = payload->IsDataType("VT_ASSET_MAT");
        if (isMesh || isMat) {
            for (int i = 0; i < count; ++i) {
                if (m_vpLayout == 2 && i == 1)
                    continue; // read-only light lens
                const EditorViewport& vp = m_viewports[i];
                ImGui::SetNextWindowViewport(StageHost()->ID);
                ImGui::SetNextWindowPos(ImVec2(origin.x + vp.rect.x, origin.y + vp.rect.y),
                                        ImGuiCond_Always);
                ImGui::SetNextWindowSize(ImVec2(vp.rect.w, vp.rect.h), ImGuiCond_Always);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
                ImGui::PushStyleColor(ImGuiCol_WindowBg,
                                      (i == m_activeVp) ? ImVec4(0.25f, 0.45f, 0.7f, 0.25f)
                                                        : ImVec4(0.2f, 0.2f, 0.25f, 0.2f));
                char wname[48];
                std::snprintf(wname, sizeof(wname), "##assetdrop%d", i);
                if (ImGui::Begin(wname,
                                 nullptr,
                                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                     ImGuiWindowFlags_NoSavedSettings |
                                     ImGuiWindowFlags_NoBringToFrontOnFocus)) {
                    ImGui::InvisibleButton("##drop", ImVec2(vp.rect.w, vp.rect.h));
                    if (ImGui::BeginDragDropTarget()) {
                        if (const ImGuiPayload* accepted = ImGui::AcceptDragDropPayload(
                                isMesh ? "VT_ASSET_MESH" : "VT_ASSET_MAT")) {
                            const char* p = static_cast<const char*>(accepted->Data);
                            const std::string asset(p, p + accepted->DataSize - 1);
                            if (isMesh) {
                                Log("Assets: dropping geometry asset '" + asset +
                                    "' - placing its content "
                                    "(asset bind).");
                                AddSceneReference(asset, {}, true);
                            } else {
                                AssignMaterialAsset(asset);
                            }
                        }
                        ImGui::EndDragDropTarget();
                    }
                }
                ImGui::End();
                ImGui::PopStyleColor();
                ImGui::PopStyleVar();
            }
        }
    }
    // Brush preview: clipped three-dimensional wire box in the viewport,
    // using the same full-frustum clipper as other editor overlays.
    if (m_tool == Tool::Volume && m_world && m_volumeBrushVp >= 0 &&
        m_volumeBrushVp < kMaxViewports) {
        const EditorViewport& brushVp = m_viewports[m_volumeBrushVp];
        const ViewportRect& rect = brushVp.rect;
        const glm::vec3 a = m_volumeBrushStart;
        const glm::vec3 b = m_volumeBrushEnd;
        const float x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x);
        const float z0 = std::min(a.z, b.z), z1 = std::max(a.z, b.z);
        const float y0 = std::min(a.y, a.y + m_volumeBrushHeight);
        const float y1 = std::max(a.y, a.y + m_volumeBrushHeight);
        const glm::vec3 corners[8] = {{x0, y0, z0},
                                      {x1, y0, z0},
                                      {x0, y0, z1},
                                      {x1, y0, z1},
                                      {x0, y1, z0},
                                      {x1, y1, z0},
                                      {x0, y1, z1},
                                      {x1, y1, z1}};
        dl->PushClipRect(OverlayScreenPx(rect.x, rect.y),
                         OverlayScreenPx(rect.x + rect.w, rect.y + rect.h),
                         true);
        for (int i = 0; i < 8; ++i)
            for (int axis = 0; axis < 3; ++axis) {
                const int j = i ^ (1 << axis);
                if (i >= j)
                    continue;
                glm::vec4 p, q;
                if (ClipSegmentToCamera(brushVp.viewProj, corners[i], corners[j], p, q))
                    dl->AddLine(
                        OverlayPx(p, rect), OverlayPx(q, rect), IM_COL32(80, 230, 170, 240), 2.0f);
            }
        const char* hint = m_volumeBrushStage == 0   ? "Drag width (X)"
                           : m_volumeBrushStage == 1 ? "Drag depth (Z)"
                                                     : "Drag height (Y)";
        dl->AddText(
            OverlayScreenPx(rect.x + 14.0f, rect.y + 30.0f), IM_COL32(80, 230, 170, 255), hint);
        dl->PopClipRect();
    }
    // World-space brush footprint for terrain and scatter painting. Use
    // the same scene raycast as stamping, not a fixed pixel-size cursor.
    if (m_world && BrushActive()) {
        const BrushPointerInput pointer =
            m_viewRadiusDrag.active ? m_sizingPointer : GetBrushPointerInput();
        if (m_viewRadiusDrag.active && pointer.inViewport) {
            const auto& r = m_viewports[pointer.viewport].rect;
            const auto lo = OverlayScreenPx(r.x, r.y);
            const auto hi = OverlayScreenPx(r.x + r.w, r.y + r.h);
            const auto p = OverlayScreenPx(pointer.screenX + 16, pointer.screenY + 18);
            char size[48];
            std::snprintf(size, sizeof(size), "Radius %.2f m", BrushRadius(1.f));
            const auto dims = ImGui::CalcTextSize(size);
            dl->PushClipRect(lo, hi, true);
            dl->AddRectFilled({p.x - 6, p.y - 4},
                              {p.x + dims.x + 6, p.y + dims.y + 4},
                              IM_COL32(17, 20, 24, 215),
                              4.f);
            dl->AddText(p, IM_COL32_WHITE, size);
            dl->PopClipRect();
        }
        const int index = pointer.viewport;
        const EditorViewport& brushVp = m_viewports[index];
        const ViewportRect& rect = brushVp.rect;
        const bool inspect = m_tool == Tool::Scatter && pointer.shift && !m_brushPressed;
        if (pointer.inViewport && !inspect) {
            glm::vec3 center{};
            bool found = BrushHit(index, pointer.x, pointer.y, center);
            const auto [pressureStrength, pressureRadius] =
                TipPressure(pointer.pen ? pointer.pressure : 1.f);
            const bool scatter = m_tool == Tool::Scatter;
            const bool channels = m_tool == Tool::Channels;
            const bool sampling =
                channels &&
                (m_ecotopes.pickingSample() ||
                 (ImGui::GetIO().KeyAlt && !m_brushPressed && !m_viewRadiusDrag.active));
            if (sampling && found && (!m_uiMode || m_dockViewportHovered)) {
                const auto p = OverlayScreenPx(pointer.screenX, pointer.screenY);
                dl->AddCircle(p, 6.f, IM_COL32_WHITE, 16, 2);
                dl->AddLine(p, {p.x + 14, p.y - 14}, IM_COL32(255, 201, 87, 255), 3);
                ImGui::SetTooltip("Sample channels   Alt + click");
            }
            if (channels && found && (!m_uiMode || m_dockViewportHovered))
                m_landscape.samplePoint = {center.x, center.z};
            const auto group = m_terrainGroups.find(TerrainGroupOf(m_selected));
            const auto& pv = m_placement.preview;
            const bool sceneField = BrushOnLandscape();
            const auto* field =
                scatter
                    ? (pv.domainKind == tour::DomainKind::Heightfield ? &pv.terrainField : nullptr)
                    : (group != m_terrainGroups.end() ? &group->second.data.heights : nullptr);
            if (found) {
                dl->PushClipRect(OverlayScreenPx(rect.x, rect.y),
                                 OverlayScreenPx(rect.x + rect.w, rect.y + rect.h),
                                 true);
                const BrushContact cursor{center,
                                          pressureStrength,
                                          pressureRadius,
                                          pointer.eraser || (!channels && ImGui::GetIO().KeyAlt)};
                const auto dab =
                    m_brushPressed ? m_gesture.preview(cursor, m_gestureRadius) : cursor;
                center = dab.hit;
                const float radius = BrushRadius(dab.radius);
                // Reuse each height sample for both incident segments. Dense
                // outlines stay legible on slopes and over mixed light/dark ground.
                const ImU32 color = channels  ? IM_COL32(48, 202, 247, 255)
                                    : scatter ? IM_COL32(96, 235, 168, 235)
                                              : IM_COL32(255, 190, 80, 235);
                constexpr int segments = 96;
                const auto surface = [&](glm::vec2 offset) {
                    auto p = center + glm::vec3(offset.x * radius, 0, offset.y * radius);
                    if (sceneField)
                        p.y = smvk::terrain::SampleHeight(m_world->terrainSource.hfield, p.x, p.z);
                    else if (field && field->width > 1)
                        p.y = field->sampleHeight(p.x, p.z);
                    return p;
                };
                const auto edge = [&](int k) {
                    const float a = float(k) * (6.283185307f / segments);
                    return surface({std::cos(a), std::sin(a)});
                };
                const auto line = [&](glm::vec3 p, glm::vec3 q, float width) {
                    glm::vec4 clipP, clipQ;
                    if (ClipSegmentToCamera(brushVp.viewProj, p, q, clipP, clipQ)) {
                        const auto a = OverlayPx(clipP, rect), b = OverlayPx(clipQ, rect);
                        dl->AddLine(a, b, IM_COL32(0, 0, 0, 145), width + 2.f);
                        dl->AddLine(a, b, color, width);
                    }
                };
                auto first = edge(0), p = first;
                for (int k = 1; k <= segments; ++k) {
                    const auto q = k == segments ? first : edge(k);
                    line(p, q, 2.f);
                    p = q;
                }
                auto last = m_brushPressed ? (scatter ? m_scatterPaintLast : m_paintLast)
                                           : glm::vec2(-1e9f);
                if (m_brushPressed && m_gesture.anchor && m_gesture.mode != brush::Stroke::Dot) {
                    const auto anchor = m_gesture.anchor->hit;
                    line(anchor, cursor.hit, 1.5f);
                    if (m_gesture.mode == brush::Stroke::Line)
                        last = {anchor.x, anchor.z};
                }
                const auto guide = [&] {
                    if (channels) {
                        auto* doc = m_ecotopes.bound(m_landscape.directory);
                        const auto d =
                            doc && m_brushPressed ? doc->strokeDirection() : glm::vec2(0);
                        return m_ecotopes.liveBrush().tip.oriented(d.x, d.y);
                    }
                    return brush::CursorTip(scatter ? m_scatterTip : m_terrainTip,
                                            {center.x, center.z},
                                            last,
                                            m_brushDirection);
                }();
                if (!sampling)
                    brush::AlphaOutline(
                        guide,
                        m_tool == Tool::Sculpt && m_paintOp == 4,
                        [&](glm::vec2 a, glm::vec2 b) { line(surface(a), surface(b), 1.5f); });
                if (sceneField && m_tool == Tool::Sculpt && m_showSculptSamples) {
                    const float strength = m_paintStrength * dab.strength;
                    brush::DrawSamples(*dl,
                                       m_world->terrainSource.hfield,
                                       {center,
                                        radius,
                                        strength,
                                        m_paintOp,
                                        dab.eraser,
                                        m_landscape.flatten,
                                        guide},
                                       last,
                                       [&](glm::vec3 world) -> std::optional<ImVec2> {
                                           const auto clip = brushVp.viewProj * glm::vec4(world, 1);
                                           if (clip.w <= 0 || clip.z < 0 || clip.z > clip.w)
                                               return {};
                                           return OverlayPx(clip, rect);
                                       });
                }
                float statusY = rect.y + rect.h - 36;
                const auto status = [&](const auto& sample, ImU32 tint) {
                    char label[96];
                    sample.label(label, sizeof(label));
                    const auto size = ImGui::CalcTextSize(label);
                    const auto pos = OverlayScreenPx(rect.x + 12, statusY);
                    statusY -= size.y + 8;
                    dl->AddRectFilled({pos.x - 5, pos.y - 3},
                                      {pos.x + size.x + 5, pos.y + size.y + 3},
                                      IM_COL32(0, 0, 0, 165),
                                      3.f);
                    dl->AddText(pos, tint, label);
                };
                if (scatter && sceneField && m_placement.showOverlay) {
                    if (const auto sample = m_placement.scatterAt({center.x, center.z}))
                        status(*sample, color);
                } else if (channels && sceneField && !sampling) {
                    const auto& b = m_ecotopes.liveBrush();
                    const auto* doc = m_ecotopes.bound(m_landscape.directory);
                    if (doc && m_ecotopes.showDab && !doc->drawing() && !pointer.held &&
                        !pointer.released) {
                        const auto applied = b.applied(doc->pitch(),
                                                       pressureRadius,
                                                       pressureStrength,
                                                       pointer.shift,
                                                       pointer.eraser || pointer.ctrl);
                        const auto preview = doc->footprint(
                            {center.x, center.z}, applied, &m_world->terrainSource.hfield);
                        status(preview, preview.holes ? IM_COL32(255, 190, 80, 255) : color);
                    }
                    if (doc && (b.filterHeight || b.filterSlope)) {
                        if (const auto cell = doc->filterAt(
                                {center.x, center.z}, b, &m_world->terrainSource.hfield))
                            status(*cell, cell->blocked() ? IM_COL32(255, 190, 80, 255) : color);
                    }
                }
                if (pointer.pen) {
                    const ImVec2 cursor = ImVec2(pointer.screenX + 14.0f, pointer.screenY + 10.0f);
                    char pressure[32];
                    std::snprintf(pressure, sizeof(pressure), "%.0f%%", pointer.pressure * 100.0f);
                    dl->AddText(cursor, IM_COL32(238, 241, 245, 230), pressure);
                }
                dl->PopClipRect();
            }
        }
    }
    // Rubber-band box (window pixels), clipped to its viewport: a drag
    // past the viewport edge used to paint the selection tint over the
    // neighboring panels (same foreground-layer defect as the borders
    // above — now background + clipped).
    if (m_vpBoxDragging && m_vpBoxVp >= 0 && m_vpBoxVp < kMaxViewports) {
        const ViewportRect& vp = m_viewports[m_vpBoxVp].rect;
        dl->PushClipRect(
            OverlayScreenPx(vp.x, vp.y), OverlayScreenPx(vp.x + vp.w, vp.y + vp.h), true);
        const float bx0 = vp.x + std::min(m_vpBoxX0, m_vpBoxX1);
        const float by0 = vp.y + std::min(m_vpBoxY0, m_vpBoxY1);
        const float bx1 = vp.x + std::max(m_vpBoxX0, m_vpBoxX1);
        const float by1 = vp.y + std::max(m_vpBoxY0, m_vpBoxY1);
        dl->AddRectFilled(
            OverlayScreenPx(bx0, by0), OverlayScreenPx(bx1, by1), IM_COL32(120, 200, 255, 28));
        dl->AddRect(OverlayScreenPx(bx0, by0),
                    OverlayScreenPx(bx1, by1),
                    IM_COL32(120, 200, 255, 200),
                    0.0f,
                    0,
                    1.5f);
        dl->PopClipRect();
    }
}

// X-ray preview of the convex GI volumes (probes-only pivot): each
// volume's hull (bake AABB clipped by its plane set, built in
// TryLoadGiVolumes) drawn in each viewport window —
// wireframe at mode 1, + translucent priority-coded fill at mode 2,
// and the dense bake-lattice sample at mode 3 (green dots = nonzero
// radiance, red = zero/invalid voxels — the coverage answer; the hull
// rides along as a faint wire for spatial context).
// No depth test, so the volumes read through geometry (the
// point of the view: authoring shapes against walls/roofs).
// Authored GI volume nodes label here too (their boxes ride the 3D
// gizmo batches instead — depth-tested scene objects, all view
// modes): name + priority at the box center, same priority hue.
void EditorApp::DrawGiVolumePreviewOverlay(ImDrawList* dl) {
    // MODAL: GI authoring previews belong to LIGHTING mode.
    if (m_mode != EditorMode::Lighting)
        return;
    const bool showBaked = m_giVolumePreviewMode != 0 && !m_giVolumePreviews.empty();
    const bool showAuthored =
        m_showGiVolumeGizmos && m_world && !m_world->m_hierarchy.tables.giVolumes.empty();
    if (!showBaked && !showAuthored)
        return;
    // Priority -> stable hue (stacked override volumes read at a glance).
    const auto priorityColor = [](uint32_t priority, int alpha) {
        const float hue = std::fmod(float(priority) * 0.13f, 1.0f);
        ImColor c = ImColor::HSV(hue, 0.7f, 1.0f);
        c.Value.w = float(alpha) / 255.0f;
        return (ImU32)c;
    };
    for (int i = 0; i < ViewportCount(); ++i) {
        if (m_vpLayout == 2 && i == 1)
            continue;
        const EditorViewport& vp = m_viewports[i];
        const glm::mat4 vpm = vp.viewProj;
        const auto project = [&](const glm::vec3& w, ImVec2& out) {
            const glm::vec4 c = vpm * glm::vec4(w, 1.0f);
            if (c.w <= 1e-6f)
                return false; // behind the camera (perspective)
            if (!OverlayPointVisible(c))
                return false; // outside the projection's clip volume
            out.x = StageHost()->Pos.x + vp.rect.x + (c.x / c.w * 0.5f + 0.5f) * float(vp.rect.w);
            out.y = StageHost()->Pos.y + vp.rect.y + (c.y / c.w * 0.5f + 0.5f) * float(vp.rect.h);
            return true;
        };
        dl->PushClipRect(OverlayScreenPx(vp.rect.x, vp.rect.y),
                         OverlayScreenPx(vp.rect.x + vp.rect.w, vp.rect.y + vp.rect.h),
                         true);
        if (showBaked)
            for (const GiVolumePreview& cv : m_giVolumePreviews) {
                const ImU32 wire = priorityColor(cv.priority, 220);
                const ImU32 fill = priorityColor(cv.priority, 42);
                for (const auto& poly : cv.polys) {
                    if (poly.size() < 3)
                        continue;
                    // Wire edges: NEAR-CLIPPED per segment (ClipSegmentToCamera)
                    // - the old both-endpoints-projected test dropped whole
                    // edges crossing the camera plane, cutting the hull apart
                    // whenever a corner went behind the eye.
                    for (size_t k = 0; k < poly.size(); ++k) {
                        glm::vec4 c0, c1;
                        if (ClipSegmentToCamera(vpm, poly[k], poly[(k + 1) % poly.size()], c0, c1))
                            dl->AddLine(OverlayPx(c0, vp.rect), OverlayPx(c1, vp.rect), wire, 1.5f);
                    }
                    // Fill (mode 2): clip the whole polygon against the FULL clip
                    // volume (six planes, exact crossings), then fan - per-triangle
                    // projection dropped straddling faces whole. cp sized for the
                    // six-plane worst case: poly + 2 crossings per plane.
                    if (m_giVolumePreviewMode == 2 && poly.size() <= 38) {
                        glm::vec4 cp[64]; // 38 + 12 crossing headroom
                        size_t cn = 0;
                        if (ClipPolyToCamera(vpm, poly.data(), poly.size(), cp, cn)) {
                            const ImVec2 p0 = OverlayPx(cp[0], vp.rect);
                            for (size_t k = 1; k + 1 < cn; ++k)
                                dl->AddTriangleFilled(p0,
                                                      OverlayPx(cp[k], vp.rect),
                                                      OverlayPx(cp[k + 1], vp.rect),
                                                      fill);
                        }
                    }
                }
                ImVec2 c;
                if (project(cv.center, c)) {
                    char label[96];
                    std::snprintf(label, sizeof(label), "%s  p%u", cv.name.c_str(), cv.priority);
                    dl->AddText(ImVec2(c.x + 4.0f, c.y - 8.0f), wire, label);
                }
                // Probe mode: the dense bake-lattice sample as SMALL
                // OCTAHEDRA colored by the SG value (the probe's baked
                // radiance — Σ of the 9 lobe luminances, the same scalar
                // the [CV] coeffs readout prints). Zero/invalid probes go
                // dark red (the coverage answer); bright octahedra in
                // solid regions = visibility leaks (the Laplacian/dilation
                // pulling bright across walls — the thing this mode exists
                // to inspect at a glance). Strided to stay ImGui-cheap;
                // the counts ride a per-volume caption.
                if (m_giVolumePreviewMode == 3 && !cv.sampleState.empty()) {
                    auto lumRamp = [](float t) {
                        // t in [0,1] -> dark red -> orange -> yellow ->
                        // white (a heat ramp; t=0 zero radiance).
                        const int r = 90 + int(165 * t);
                        const int g = int(230 * t * t);
                        const int b = int(255 * t * t * t);
                        return IM_COL32(std::min(r, 255), std::min(g, 255), std::min(b, 255), 230);
                    };
                    const float invMax = 1.0f / cv.sampleLumMax;
                    const glm::vec3 st(
                        float(cv.sampleStep[0]), float(cv.sampleStep[1]), float(cv.sampleStep[2]));
                    size_t si = 0;
                    for (uint32_t z = 0; z < cv.sampleCount[2]; ++z)
                        for (uint32_t y = 0; y < cv.sampleCount[1]; ++y)
                            for (uint32_t x = 0; x < cv.sampleCount[0]; ++x, ++si) {
                                const glm::vec3 p =
                                    cv.gridMin +
                                    glm::vec3(float(x), float(y), float(z)) * st * cv.probeSpacing;
                                ImVec2 pt;
                                if (!project(p, pt))
                                    continue;
                                const float t = cv.sampleLum[si] * invMax;
                                DrawProbeOctahedron(dl,
                                                    pt,
                                                    m_probeMarkerSize,
                                                    cv.sampleState[si] ? lumRamp(std::sqrt(t))
                                                                       : IM_COL32(70, 20, 20, 160));
                            }
                    if (si > 0) {
                        char cov[128];
                        std::snprintf(cov,
                                      sizeof(cov),
                                      "%s: %llu/%llu voxels nonzero (step %ux%ux%u "
                                      "octahedra, color = SG radiance)",
                                      cv.name.c_str(),
                                      (unsigned long long)cv.voxNonzero,
                                      (unsigned long long)cv.voxTotal,
                                      cv.sampleStep[0],
                                      cv.sampleStep[1],
                                      cv.sampleStep[2]);
                        const float capY = 52.0f + 16.0f * (&cv - m_giVolumePreviews.data());
                        dl->AddText(OverlayScreenPx(vp.rect.x + 8.0f, vp.rect.y + capY + 1.0f),
                                    IM_COL32(0, 0, 0, 200),
                                    cov);
                        dl->AddText(OverlayScreenPx(vp.rect.x + 8.0f, vp.rect.y + capY),
                                    IM_COL32_WHITE,
                                    cov);
                    }
                }
            }
        if (showAuthored && m_world) {
            // Authored boxes already draw as 3D gizmo wires; the
            // overlay contributes the name/priority tag at the box
            // center (same priority hue both places).
            const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
            for (const ::tour::GiVolumeRow& _row : scene.tables.giVolumes) {
                const ::tour::NodeId node = _row.node;
                const auto& def = _row.volume;
                glm::vec3 mn, mx;
                if (!GiVolumeBox(node, mn, mx))
                    continue;
                ImVec2 c;
                if (project((mn + mx) * 0.5f, c)) {
                    char label[128];
                    std::snprintf(label,
                                  sizeof(label),
                                  "%s  p%u",
                                  ::tour::getNodeName(scene, int(node)).c_str(),
                                  def.priority);
                    dl->AddText(
                        ImVec2(c.x + 4.0f, c.y - 8.0f), priorityColor(def.priority, 220), label);
                }
            }
        }
        dl->PopClipRect();
    }
}

// ---- octree PRECOOK visualization --------------------------------------
// In-process authored overlay (no baker subprocess): tiles the live
// scene AABB at the root-brick size, colors dirty tiles (need rebake)
// apart from clean ones, and draws cubemap captures as BLACK balls so
// the precook layout reads apart from the chrome bake preview.
// Partial-update model: UpdateOctreePreview() rebuilds the grid,
// MarkOctreeDirty() dirties every tile (called on scene edits + cooks).
void EditorApp::MarkOctreeDirty() {
    for (OctreeTile& t : m_octreeTiles)
        t.dirty = true;
}

void EditorApp::UpdateOctreePreview() {
    m_octreeTiles.clear();
    if (!m_world)
        return;
    // Scene AABB: node translations + authored GI volume boxes (so empty
    // scenes still frame their volumes).
    glm::vec3 mn(FLT_MAX), mx(-FLT_MAX);
    bool any = false;
    const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    if (scene.globalTransform.size() == scene.hierarchy.size()) {
        for (size_t n = 0; n < scene.globalTransform.size(); ++n) {
            const glm::vec3 p(scene.globalTransform[n][3]);
            if (!std::isfinite(p.x + p.y + p.z))
                continue;
            mn = glm::min(mn, p);
            mx = glm::max(mx, p);
            any = true;
        }
    }
    for (const ::tour::GiVolumeRow& _row : scene.tables.giVolumes) {
        const ::tour::NodeId node = _row.node;
        const auto& def = _row.volume;
        glm::vec3 bmn, bmx;
        if (!GiVolumeBox(node, bmn, bmx))
            continue;
        mn = glm::min(mn, bmn);
        mx = glm::max(mx, bmx);
        any = true;
        (void)def;
    }
    if (!any) {
        mn = glm::vec3(-8.0f);
        mx = glm::vec3(8.0f);
    }
    // Pad one tile so captures on the boundary stay inside.
    const float pad = std::max(m_octreeTileSize, 1.0f);
    mn -= glm::vec3(pad);
    mx += glm::vec3(pad);
    m_octreeMn = mn;
    m_octreeMx = mx;
    const float ts = std::max(m_octreeTileSize, 0.5f);
    const int nx = std::clamp(int((mx.x - mn.x) / ts) + 1, 1, 32);
    const int ny = std::clamp(int((mx.y - mn.y) / ts) + 1, 1, 32);
    const int nz = std::clamp(int((mx.z - mn.z) / ts) + 1, 1, 32);
    if (nx * ny * nz > 4096) {
        // Scene too large for a per-tile overlay at this size: keep
        // the bounds box only (the GI panel says so).
        Log("Octree preview: grid capped (" + std::to_string(nx * ny * nz) +
            " tiles) — bounds only.");
        return;
    }
    m_octreeTiles.reserve(size_t(nx * ny * nz));
    for (int ix = 0; ix < nx; ++ix)
        for (int iy = 0; iy < ny; ++iy)
            for (int iz = 0; iz < nz; ++iz) {
                OctreeTile t;
                t.mn = mn + glm::vec3(ix * ts, iy * ts, iz * ts);
                t.mx = glm::min(t.mn + glm::vec3(ts), mx);
                t.dirty = true; // fresh grid needs its bake
                m_octreeTiles.push_back(t);
            }
    Log("Octree preview: " + std::to_string(m_octreeTiles.size()) + " tiles (" +
        std::to_string(nx) + "x" + std::to_string(ny) + "x" + std::to_string(nz) + " @ " +
        std::to_string(ts) + "m) — all dirty.");
}

void EditorApp::DrawOctreePreviewOverlay(ImDrawList* dl) {
    // MODAL: GI authoring previews belong to LIGHTING mode.
    if (m_mode != EditorMode::Lighting)
        return;
    if (!m_octreePreviewOn || !m_world)
        return;
    for (int i = 0; i < ViewportCount(); ++i) {
        if (m_vpLayout == 2 && i == 1)
            continue;
        const EditorViewport& vp = m_viewports[i];
        const glm::mat4 vpm = vp.viewProj;
        dl->PushClipRect(OverlayScreenPx(vp.rect.x, vp.rect.y),
                         OverlayScreenPx(vp.rect.x + vp.rect.w, vp.rect.y + vp.rect.h),
                         true);
        // Tiles: dirty = orange-red wire, clean = teal wire.
        for (const OctreeTile& t : m_octreeTiles) {
            const ImU32 col = t.dirty ? IM_COL32(255, 120, 40, 160) : IM_COL32(60, 220, 200, 120);
            const glm::vec3 c[8] = {
                {t.mn.x, t.mn.y, t.mn.z},
                {t.mx.x, t.mn.y, t.mn.z},
                {t.mx.x, t.mx.y, t.mn.z},
                {t.mn.x, t.mx.y, t.mn.z},
                {t.mn.x, t.mn.y, t.mx.z},
                {t.mx.x, t.mn.y, t.mx.z},
                {t.mx.x, t.mx.y, t.mx.z},
                {t.mn.x, t.mx.y, t.mx.z},
            };
            static const int kE[12][2] = {{0, 1},
                                          {1, 2},
                                          {2, 3},
                                          {3, 0},
                                          {4, 5},
                                          {5, 6},
                                          {6, 7},
                                          {7, 4},
                                          {0, 4},
                                          {1, 5},
                                          {2, 6},
                                          {3, 7}};
            for (const auto& e : kE) {
                glm::vec4 c0, c1;
                if (ClipSegmentToCamera(vpm, c[e[0]], c[e[1]], c0, c1))
                    dl->AddLine(OverlayPx(c0, vp.rect), OverlayPx(c1, vp.rect), col, 1.0f);
            }
        }
        // World bounds: white wire.
        {
            const glm::vec3 mn = m_octreeMn, mx = m_octreeMx;
            const glm::vec3 c[8] = {
                {mn.x, mn.y, mn.z},
                {mx.x, mn.y, mn.z},
                {mx.x, mx.y, mn.z},
                {mn.x, mx.y, mn.z},
                {mn.x, mn.y, mx.z},
                {mx.x, mn.y, mx.z},
                {mx.x, mx.y, mx.z},
                {mn.x, mx.y, mx.z},
            };
            static const int kE[12][2] = {{0, 1},
                                          {1, 2},
                                          {2, 3},
                                          {3, 0},
                                          {4, 5},
                                          {5, 6},
                                          {6, 7},
                                          {7, 4},
                                          {0, 4},
                                          {1, 5},
                                          {2, 6},
                                          {3, 7}};
            for (const auto& e : kE) {
                glm::vec4 c0, c1;
                if (ClipSegmentToCamera(vpm, c[e[0]], c[e[1]], c0, c1))
                    dl->AddLine(OverlayPx(c0, vp.rect),
                                OverlayPx(c1, vp.rect),
                                IM_COL32(255, 255, 255, 200),
                                2.0f);
            }
        }
        // Captures read through DrawCaptureBallOverlay (baked-aware balls,
        // always on with the cubemap gizmos) — the precook grid draws
        // tiles + bounds only so the two never double up.
        dl->PopClipRect();
    }
}

// Loaded cubemap probe rows parsed straight from the scene's bake
// manifest (see the header): the same rows the renderer loads at runtime.
bool EditorApp::CubemapProbeRowsFromFile(std::vector<CubemapProbeRow>& out) const {
    out.clear();
    if (m_gltfPath.empty() && m_gltfHostPath.empty())
        return false;
    namespace fs = std::filesystem;
    const std::string rel = smvk::CubemapManifestVfsPath(SceneIdForHost());
    std::vector<std::string> roots;
    if (!m_projectRoot.empty())
        roots.push_back(m_projectRoot);
    roots.push_back(m_runConfig.LooseContentRoot());
    for (const auto& root : roots) {
        const fs::path host = fs::path(root) / fs::path(rel);
        std::ifstream f(host, std::ios::binary | std::ios::ate);
        if (!f)
            continue;
        const auto end = f.tellg();
        if (end == std::ifstream::pos_type(-1) || end <= 0)
            return false;
        f.seekg(0);
        std::string text(static_cast<size_t>(end), '\0');
        if (!f.read(text.data(), static_cast<std::streamsize>(text.size())))
            return false;
        std::string mErr;
        std::vector<smvk::CubemapManifestEntry> rows;
        if (!smvk::CubemapManifestParse(text, rows, mErr))
            return false;
        out.reserve(rows.size());
        for (const auto& row : rows) {
            CubemapProbeRow r;
            r.center = row.position;
            r.influence = row.influenceRadius;
            r.fade = row.fadeRadius;
            out.push_back(r);
        }
        return !out.empty();
    }
    return false;
}

// Baked/unbaked census over the authored pins (overlay + cook dialog
// share it so the readout and the balls can never disagree).
void EditorApp::CaptureBakeState(size_t& bakedOut, size_t& totalOut) {
    bakedOut = 0;
    totalOut = 0;
    if (!m_world)
        return;
    totalOut = m_world->m_hierarchy.tables.cubemaps.size();
    if (totalOut == 0)
        return;
    std::vector<CubemapProbeRow> rows;
    if (!CubemapProbeRowsFromFile(rows))
        return;
    for (const CubemapRow& _row : m_world->m_hierarchy.tables.cubemaps) {
        const ::tour::NodeId node = _row.node;
        const auto& def = _row.cubemap;
        (void)def;
        if (node >= m_world->m_hierarchy.globalTransform.size())
            continue;
        const glm::vec3 p(m_world->m_hierarchy.globalTransform[node][3]);
        for (const auto& r : rows) {
            if (glm::distance(p, r.center) < kCaptureBakeMatchM) {
                ++bakedOut;
                break;
            }
        }
    }
}

// Capture balls + App-parity probe overlay (LIGHTING mode only). Two
// halves sharing one viewport walk:
//   1. LOADED probes (the bake manifest rows - see
//      CubemapProbeRowsFromFile): center dot + C<idx> +
//      influence ring (solid) + fade ring (dim), camera-distance colored
//      (green = inside influence, yellow = in fade, gray = out of range),
//      capped at 64 within the overlay max distance. Answers "is there a
//      cubemap near X?" exactly like the App.
//   2. AUTHORED pins with no loaded probe behind them: black balls (the
//      editor-only half — "nothing rendered here yet"; bake to promote
//      them into half 1).
// The click twin lives in PickGizmoMarker.
// The shared GI probe marker (declared in editor_app.h): a regular
// octahedron ortho-projected from a fixed 3/4 view — the gem read keeps
// individual probes distinct where a same-color cluster of dots would
// smear together. 6 axis vertices (+-X/+-Y/+-Z), 8 faces; a regular
// octahedron's face outward normal is exactly normalize(a+b+c), so
// shading needs no cross products. Painter's order (farthest along the
// view vector first) + a fixed up-left key light carry the 3D read at
// the ~7 px marker size, where a wireframe would collapse into noise.
// Same color table as the caller's dot (col passed through, only
// shaded per face).
void DrawProbeOctahedron(ImDrawList* dl, const ImVec2& cpt, float r, ImU32 col) {
    // Fixed view basis: camera on the +Z/+X/+Y side, looking at the
    // origin (view = camera->origin; right/up span the screen).
    const glm::vec3 view = glm::normalize(glm::vec3(0.55f, 0.35f, 0.75f));
    const glm::vec3 worldUp(0.0f, 1.0f, 0.0f);
    const glm::vec3 right = glm::normalize(glm::cross(worldUp, view));
    const glm::vec3 up = glm::cross(view, right);
    const glm::vec3 v[6] = {
        worldUp,
        -worldUp, // +Y -Y
        glm::vec3(1.0f, 0.0f, 0.0f),
        glm::vec3(-1.0f, 0.0f, 0.0f), // +X -X
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec3(0.0f, 0.0f, -1.0f), // +Z -Z
    };
    ImVec2 p[6];
    for (int k = 0; k < 6; ++k)
        p[k] = ImVec2(cpt.x + glm::dot(v[k], right) * r,
                      cpt.y - glm::dot(v[k], up) * r); // screen Y grows down
    // The 8 faces as vertex-index triples (mutually adjacent — no
    // opposite pair in a triple): 4 around +Y, 4 around -Y.
    static const int faces[8][3] = {
        {0, 2, 4},
        {0, 4, 3},
        {0, 3, 5},
        {0, 5, 2},
        {1, 4, 2},
        {1, 3, 4},
        {1, 5, 3},
        {1, 2, 5},
    };
    const glm::vec3 L = glm::normalize(glm::vec3(-0.35f, 0.75f, 0.55f));
    int order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    std::sort(order, order + 8, [&](int a, int b) {
        const glm::vec3 ca = v[faces[a][0]] + v[faces[a][1]] + v[faces[a][2]];
        const glm::vec3 cb = v[faces[b][0]] + v[faces[b][1]] + v[faces[b][2]];
        return glm::dot(ca, view) > glm::dot(cb, view); // farthest first
    });
    // Face fill = the marker color scaled by the Lambert term (floor
    // 0.4 so back faces stay a visible dark tint of the same hue).
    const auto shade = [&](float k) {
        return IM_COL32(int(float((col >> IM_COL32_R_SHIFT) & 0xFF) * k),
                        int(float((col >> IM_COL32_G_SHIFT) & 0xFF) * k),
                        int(float((col >> IM_COL32_B_SHIFT) & 0xFF) * k),
                        int((col >> IM_COL32_A_SHIFT) & 0xFF));
    };
    for (int oi = 0; oi < 8; ++oi) {
        const int* f = faces[order[oi]];
        const glm::vec3 n = glm::normalize(v[f[0]] + v[f[1]] + v[f[2]]);
        const float b = 0.4f + 0.6f * std::max(0.0f, glm::dot(n, L));
        dl->AddTriangleFilled(p[f[0]], p[f[1]], p[f[2]], shade(b));
    }
}

void EditorApp::DrawCaptureBallOverlay(ImDrawList* dl) {
    if (!ProbeToolsVisible())
        return;
    if (!m_world)
        return;
    // Loaded probe rows (empty when no bake manifest - pins all read
    // unbaked, probes draw nothing).
    std::vector<CubemapProbeRow> rows;
    CubemapProbeRowsFromFile(rows);
    const bool showPins = m_showCubemapGizmos && !m_world->m_hierarchy.tables.cubemaps.empty();
    if (!m_showProbeOverlay && !showPins && m_tool != Tool::Probe)
        return;
    const auto pinBaked = [&](const glm::vec3& p) {
        for (const auto& r : rows)
            if (glm::distance(p, r.center) < kCaptureBakeMatchM)
                return true;
        return false;
    };
    const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    const float maxDist = std::max(m_probeOverlayMaxDist, 1.0f);
    const float maxDist2 = maxDist * maxDist;
    // In-view witness (the viz window's legend): the busiest viewport's
    // marker count — reset per frame, kept as a max so multi-viewport
    // layouts report the fullest view, not whichever drew last.
    m_probeDrawnLast = 0;
    for (int i = 0; i < ViewportCount(); ++i) {
        if (m_vpLayout == 2 && i == 1)
            continue;
        const EditorViewport& vp = m_viewports[i];
        const glm::mat4 vpm = vp.viewProj;
        glm::vec3 eye(0.0f);
        if (vp.camIdx >= 0 && size_t(vp.camIdx) < m_editorCams.size())
            eye = EditorCamEye(m_editorCams[size_t(vp.camIdx)]);
        const auto project = [&](const glm::vec3& w, ImVec2& out) {
            const glm::vec4 c = vpm * glm::vec4(w, 1.0f);
            if (c.w <= 1e-6f)
                return false; // behind the camera
            const glm::vec3 ndc = glm::vec3(c) / c.w;
            // The projection's near plane (reversed-Z ZO: ndc z = 1) and
            // the far side (z = 0): the old eye-plane-only test let
            // between-eye-and-near markers draw over the view.
            if (ndc.z < 0.0f || ndc.z > 1.0f)
                return false;
            out.x = StageHost()->Pos.x + vp.rect.x + (c.x / c.w * 0.5f + 0.5f) * float(vp.rect.w);
            out.y = StageHost()->Pos.y + vp.rect.y + (c.y / c.w * 0.5f + 0.5f) * float(vp.rect.h);
            return true;
        };
        const auto projectInView = [&](const glm::vec3& w, ImVec2& out) {
            const glm::vec4 c = vpm * glm::vec4(w, 1.0f);
            if (c.w <= 1e-6f)
                return false;
            const glm::vec3 ndc = glm::vec3(c) / c.w;
            if (std::abs(ndc.x) > 1.0f || std::abs(ndc.y) > 1.0f)
                return false; // off-screen (the App culls the same way)
            if (ndc.z < 0.0f || ndc.z > 1.0f)
                return false; // outside the depth range (see project above)
            out.x = StageHost()->Pos.x + vp.rect.x + (ndc.x * 0.5f + 0.5f) * float(vp.rect.w);
            out.y = StageHost()->Pos.y + vp.rect.y + (ndc.y * 0.5f + 0.5f) * float(vp.rect.h);
            return true;
        };
        dl->PushClipRect(OverlayScreenPx(vp.rect.x, vp.rect.y),
                         OverlayScreenPx(vp.rect.x + vp.rect.w, vp.rect.y + vp.rect.h),
                         true);
        if (m_tool == Tool::Probe && m_probeContact && i == m_activeVp) {
            ImVec2 foot, center;
            if (projectInView(*m_probeContact, foot)) {
                const auto color = IM_COL32(97, 234, 213, 245);
                dl->AddCircleFilled(foot, 3.0f, color);
                if (project(*m_probeContact + glm::vec3(0, m_probeLift, 0), center)) {
                    dl->AddLine(foot, center, color, 2.0f);
                    dl->AddCircle(center, 7.0f, color, 16, 2.0f);
                    char text[96];
                    std::snprintf(text,
                                  sizeof(text),
                                  "Probe   +%.2f m   R %.1f m",
                                  m_probeLift,
                                  m_probeRadius);
                    dl->AddText({center.x + 12, center.y - 7}, color, text);
                }
            }
        }
        // The live Lit view draws baked probes as real, depth-tested mirror
        // spheres in WorldRenderer. Do not paint 2D dots over those spheres;
        // fallback/non-Lit viewports retain compact location markers.
        const bool liveMirrorView =
            i == LiveViewViewport() && m_wysiwygValid && m_wysiwygLayerRenderable;
        // ---- half 1: baked probe locations (fallback views only) ----
        uint32_t drawn = 0;
        if (m_showProbeOverlay && !liveMirrorView) {
            uint32_t ci = 0;
            for (const auto& pr : rows) {
                const uint32_t idx = ci++;
                if (drawn >= 64)
                    break;
                const glm::vec3 dc = pr.center - eye;
                if (glm::dot(dc, dc) > maxDist2)
                    continue;
                ImVec2 cpt;
                if (!projectInView(pr.center, cpt))
                    continue;
                const float cdist = std::sqrt(glm::dot(dc, dc));
                ImU32 col;
                if (cdist <= pr.influence)
                    col = IM_COL32(80, 255, 120, 230);
                else if (pr.fade > 0.0f && cdist <= pr.influence + pr.fade)
                    col = IM_COL32(255, 220, 80, 230);
                else
                    col = IM_COL32(120, 140, 160, 160);
                // Influence is a world-space volume, not a screen-space
                // circle; the selected authored probe's 3D guide lives in
                // RecordGizmoPass instead.
                if (m_showProbeOctahedra) {
                    DrawProbeOctahedron(dl, cpt, m_probeMarkerSize, col);
                } else {
                    dl->AddCircleFilled(cpt, m_probeMarkerSize, col);
                }
                if (m_probeLabels) {
                    char clab[16];
                    std::snprintf(clab, sizeof(clab), "C%u", idx);
                    dl->AddText(ImVec2(cpt.x + 6.0f, cpt.y - 7.0f), col, clab);
                }
                ++drawn;
            }
            m_probeDrawnLast = std::max(m_probeDrawnLast, drawn);
            // Caption (the App draws it top-left of the full display;
            // per viewport here so quads stay readable). The in-LEVEL
            // total rides along — "how many am I authoring" is the
            // legend question, answered right where the eye already is.
            char ccap[96];
            std::snprintf(ccap,
                          sizeof(ccap),
                          "Cubemap probes: %u in view / %zu in level",
                          drawn,
                          rows.size());
            dl->AddText(
                OverlayScreenPx(vp.rect.x + 9.0f, vp.rect.y + 37.0f), IM_COL32(0, 0, 0, 200), ccap);
            dl->AddText(OverlayScreenPx(vp.rect.x + 8.0f, vp.rect.y + 36.0f), IM_COL32_WHITE, ccap);
        }
        // ---- half 2: authored pins with no loaded probe: black balls ----
        if (showPins) {
            for (const CubemapRow& _row : scene.tables.cubemaps) {
                const ::tour::NodeId node = _row.node;
                const auto& def = _row.cubemap;
                (void)def;
                if (node >= scene.globalTransform.size())
                    continue;
                const glm::vec3 p(scene.globalTransform[node][3]);
                if (pinBaked(p))
                    continue; // the loaded-probe marker above owns it
                ImVec2 s;
                if (!project(p, s))
                    continue;
                const bool selected = (node == m_selected);
                // Unbaked capture pins should be distinct from real baked
                // reflection spheres and should not obscure the scene.
                const ImU32 pinColor =
                    selected ? IM_COL32(255, 220, 80, 255) : IM_COL32(180, 140, 200, 220);
                DrawProbeOctahedron(dl, s, selected ? 8.0f : 6.0f, pinColor);
            }
        }
        dl->PopClipRect();
    }
}

// the canvas era — solid backgrounds everywhere now)

} // namespace editor

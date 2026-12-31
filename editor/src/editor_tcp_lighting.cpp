// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
namespace editor {
tcp::Result EditorApp::TcpLighting(const tcp::Action& a) {
    using L = tcp::Lighting;
    const auto op = a.lighting;
    if (!m_world)
        return {"no_scene"};
    const bool query = op == L::Status || op == L::Tile || op == L::Lens || op == L::Paths ||
                       (op == L::Performance && !a.panelOpen);
    if (!query && a.mode != tcp::WorkMode::Active)
        return {"active_required"};
    if (!query && (m_dragVp >= 0 || m_pending.active || m_gizmoDragging || m_transposeDrag))
        return {"busy"};
    if (op == L::Point || op == L::Spot) {
        const auto count = m_world->m_hierarchy.tables.lights.size();
        DraftCreateLight(op == L::Spot);
        if (m_world->m_hierarchy.tables.lights.size() != count + 1)
            return {"create_failed"};
    }
    const auto* light = FindNodeLight(m_selected);
    const bool local = light && light->type != tour::SceneLight::Type::Directional;
    const bool spot = local && light->type == tour::SceneLight::Type::Spot;
    if (op == L::Point || op == L::Spot) {
        if (!local)
            return {"create_failed"};
    }
    if (op == L::Bounce) {
        if (!local)
            return {"invalid_light"};
        EditCmd c{};
        c.verb = EditVerb::SetLightAttr;
        c.node = m_selected;
        c.lightAttr = "ddgiBounce";
        c.beforeFlag = (light->flags & tour::SceneLight::kSceneLightFlag_DdgiBounce) != 0;
        c.afterFlag = a.points[0] != 0;
        if (c.beforeFlag != c.afterFlag)
            Do(c);
    }
    if (op == L::ShadowFaces) {
        if (!local || spot)
            return {"point_required"};
        EditCmd c{};
        c.verb = EditVerb::SetLightAttr;
        c.node = m_selected;
        c.lightAttr = "shadowFaces";
        c.beforeNum = light->ShadowFaces();
        c.number = a.points[0];
        if (c.number != c.beforeNum)
            Do(c);
    }
    if (op == L::Range || op == L::Inner || op == L::Outer) {
        if (!local || (op != L::Range && !spot))
            return {"invalid_light"};
        EditCmd c{};
        c.verb = EditVerb::SetLightAttr;
        c.node = m_selected;
        c.lightAttr = op == L::Range ? "range" : op == L::Inner ? "inner" : "outer";
        if (!ReadNodeLightAttr(
                c.node, c.lightAttr, c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText))
            return {"invalid_light"};
        c.number = a.points[0];
        if (c.number != c.beforeNum)
            Do(c);
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& r = result.data.emplace<tcp::LightingInfo>();
    r.op = op;
    if (local) {
        r.node = m_selected;
        r.type = spot ? "spot" : "point";
        r.range = light->range;
        r.shadowFaces = spot ? 0u : light->ShadowFaces();
        r.ddgiBounce = (light->flags & tour::SceneLight::kSceneLightFlag_DdgiBounce) != 0;
        r.inner = glm::degrees(light->innerConeAngle);
        r.outer = glm::degrees(light->outerConeAngle);
    }
#if defined(DS_DEBUG_VIZ)
    r.readback = m_lightReport.readback;
#endif
    if (op == L::Lens || op == L::Face) {
        if (op == L::Face) {
            if (m_vpLayout != 2 || !local || spot)
                return {"point_view_required"};
            m_lightFace = int(a.points[0]);
        }
        r.dual = m_vpLayout == 2;
        r.face = uint32_t(m_lightFace);
        BoundCameraPose pose{};
        r.valid = r.dual && BoundCameraPoseFor(1, pose);
        if (r.valid) {
            r.eye = {pose.eye.x, pose.eye.y, pose.eye.z};
            r.forward = {pose.fwd.x, pose.fwd.y, pose.fwd.z};
            r.fov = pose.fovYDeg;
        }
        return result;
    }
#if defined(DS_DEBUG_VIZ)
    using lighting::Mode;
    auto& d = m_lightReport;
    auto& s = d.session;
    const auto& t = s.live.token;
    const bool same = t.frame && t.view.scene == m_tcpScene &&
                      t.revision == m_sceneChangeRevision + m_lightRevision &&
                      t.view.node == (light ? m_selected : UINT32_MAX);
    switch (op) {
    case L::Off:
        SetLightingMode(Mode::Off);
        break;
    case L::Cost:
        SetLightingMode(Mode::Cost);
        break;
    case L::Affected:
        SetLightingMode(Mode::Affected);
        break;
    case L::Visibility:
        SetLightingMode(Mode::Visibility);
        break;
    case L::Compare:
        if (!s.pinned() || !same)
            return {"baseline_unavailable"};
        SetLightingMode(Mode::Compare);
        break;
    case L::Pin:
        if (!same || !s.pin())
            return {"sample_unavailable"};
        break;
    case L::Clear:
        s.clear();
        if (d.mode == Mode::Compare)
            SetLightingMode(Mode::Affected);
        break;
    case L::Readback:
        d.setReadback(bool(a.points[0]));
        r.readback = d.readback;
        break;
    case L::Overlay:
        d.overlay = bool(a.points[0]);
        break;
    case L::Glyphs:
        d.glyphs = bool(a.points[0]);
        break;
    case L::Ceiling:
        d.ceiling = int(a.points[0]);
        break;
    case L::Tile: {
        if (!same || d.words.size() != s.live.stats.tiles)
            return {"sample_unavailable"};
        if (a.tileX >= t.view.columns() || a.tileY >= (t.view.height + 7) / 8)
            return {"out_of_bounds"};
        const auto tile = lighting::unpack(d.words[a.tileY * t.view.columns() + a.tileX]);
        r.approximate = tile.approximate;
        r.accurate = tile.accurate;
        r.final = tile.final;
        r.member = tile.member;
        break;
    }
    case L::Paths:
        if (d.active() && d.performance && s.current.view.scene == m_tcpScene &&
            s.current.revision == m_sceneChangeRevision + m_lightRevision) {
            r.frame = d.history.newest;
            r.paths = d.paths;
        }
        break;
    case L::Performance: {
        if (a.panelOpen && d.performance != *a.panelOpen) {
            d.performance = *a.panelOpen;
            d.resetTimings();
        }
        r.detailed = d.active() && d.performance;
        r.passTiming = a.term[0] != 0;
        const char* label = r.passTiming ? a.term.data() : "Frame";
        if (auto it = d.history.rows.find(label); it != d.history.rows.end()) {
            const auto stats = it->second.stats(d.history.newest);
            r.samples = stats.count;
            r.frame = stats.latest;
            r.gpuMedian = stats.median;
            r.gpuP95 = stats.p95;
        }
        break;
    }
    default:
        break;
    }
    constexpr const char* names[] = {"off", "cost", "affected", "compare", "visibility"};
    r.view = names[int(d.mode)];
    if (op != L::Paths && op != L::Performance && same && d.active() && d.readback &&
        s.live.stats.tiles) {
        const auto& p = s.live.stats;
        r.frame = t.frame;
        r.sorted = t.sorted;
        r.width = t.view.width;
        r.height = t.view.height;
        r.tiles = p.tiles;
        r.pairs = p.pairs;
        r.affected = p.affected;
        r.overlap = p.overlap;
        r.p95 = p.p95;
        r.peak = p.peak;
        r.baseline = s.base.token.frame;
        r.added = s.delta.added;
        r.removed = s.delta.removed;
        r.retained = s.delta.retained;
    }
#else
    if (op >= L::Off && op != L::Off)
        return {"diagnostics_disabled"};
#endif
    return result;
}
} // namespace editor

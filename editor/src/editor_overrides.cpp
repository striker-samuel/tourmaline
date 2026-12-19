// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Editor Clarisse-style overrides: wide regex rules over node names.
//
// Layering (documented in the Overrides tab + .tour):
//   source asset < wide rules (ordered, later wins) < per-node local edits.
// A rule never touches a node that carries a local override for the same
// attribute (history scan), so locals always win in the editor and at cook
// replay. Rule writes are NOT history entries; deleting/disabling a rule
// restores captured before-values only where the scene still holds the
// rule's value (later locals are never clobbered).

#include "editor_app.h"
#include "editor_controls.h"
#include "editor_scene_graph_layout.h"

#include <algorithm>
#include <cfloat>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <regex>

#include <imgui.h>

namespace editor {
namespace {

bool SameAttr(editor::EditVerb verb, tour::OverrideAttr attr) {
    using tour::OverrideAttr;
    switch (verb) {
    case editor::EditVerb::SetVisibility:
        return attr == OverrideAttr::Visibility;
    case editor::EditVerb::AssignMaterial:
        return attr == OverrideAttr::Material;
    case editor::EditVerb::SetNoLightmap:
        return attr == OverrideAttr::NoLightmap;
    case editor::EditVerb::SetLightmap:
        return attr == OverrideAttr::Lightmap;
    case editor::EditVerb::SetDitherCloseup:
        return attr == OverrideAttr::DitherCloseup;
    case editor::EditVerb::SetStatic:
        return attr == OverrideAttr::Static;
    case editor::EditVerb::SetCastsVolumetricShadow:
        return attr == OverrideAttr::VolumetricShadow;
    case editor::EditVerb::SetIgnoreSdfBake:
        return attr == OverrideAttr::IgnoreSdfBake;
    default:
        return false;
    }
}

// Photoshop-style layer eyeball drawn with raw draw-list primitives (the
// editor ships no icon font): open eye + pupil = rule ON, droopy closed
// lid + slash = OFF. Returns true on click.
#ifndef EDITOR_NATIVE_TOOLS
bool EyeToggle(const char* str_id, bool on) {
    const ImVec2 size(26.0f, 18.0f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(str_id, size);
    const bool clicked = ImGui::IsItemClicked();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + size.x * 0.5f, p.y + size.y * 0.5f);
    const float w = size.x * 0.38f;
    const float h = size.y * 0.38f;
    const ImU32 col = on ? IM_COL32(235, 190, 90, 255) : IM_COL32(110, 110, 110, 160);
    if (on) {
        dl->AddBezierQuadratic(
            ImVec2(c.x - w, c.y), ImVec2(c.x, c.y - h - 1.0f), ImVec2(c.x + w, c.y), col, 1.6f);
        dl->AddBezierQuadratic(
            ImVec2(c.x - w, c.y), ImVec2(c.x, c.y + h + 1.0f), ImVec2(c.x + w, c.y), col, 1.6f);
        dl->AddCircleFilled(c, 2.8f, col, 10);
    } else {
        dl->AddBezierQuadratic(ImVec2(c.x - w, c.y + 2.0f),
                               ImVec2(c.x, c.y - h + 3.0f),
                               ImVec2(c.x + w, c.y + 2.0f),
                               col,
                               1.6f);
        dl->AddLine(ImVec2(p.x + 4.0f, p.y + size.y - 3.0f),
                    ImVec2(p.x + size.x - 4.0f, p.y + 3.0f),
                    IM_COL32(200, 90, 90, 190),
                    1.6f);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s",
                          on ? "Rule ON — click to disable (matches revert)"
                             : "Rule OFF — click to enable (definition kept)");
    return clicked;
}

#endif
} // namespace

bool EditorApp::HasLocalOverride(uint32_t node, tour::OverrideAttr attr) const {
    for (size_t i = 0; i < m_historyCursor && i < m_history.size(); ++i) {
        const EditCmd& c = m_history[i];
        if (c.node == node && SameAttr(c.verb, attr))
            return true;
    }
    return false;
}

bool EditorApp::HasLocalPlugOverride(uint32_t node, const std::string& plug) const {
    for (size_t i = 0; i < m_historyCursor && i < m_history.size(); ++i) {
        const EditCmd& c = m_history[i];
        if (c.node != node)
            continue;
        using EV = EditVerb;
        if ((plug == "node.visibility" && c.verb == EV::SetVisibility) ||
            (plug == "node.static" && c.verb == EV::SetStatic) ||
            (plug == "node.material" && c.verb == EV::AssignMaterial) ||
            (plug == "node.lightmap" && c.verb == EV::SetLightmap) ||
            (plug == "node.noLightmap" && c.verb == EV::SetNoLightmap) ||
            (plug == "node.ditherCloseup" && c.verb == EV::SetDitherCloseup) ||
            (plug == "node.volumetricShadow" && c.verb == EV::SetCastsVolumetricShadow) ||
            (plug == "node.ignoreSdfBake" && c.verb == EV::SetIgnoreSdfBake))
            return true;
        if (c.verb == EV::SetGiVolumeAttr &&
            ((plug == "gi.spacing" && c.giVolumeAttr == "spacing") ||
             (plug == "gi.priority" && c.giVolumeAttr == "priority") ||
             (plug == "gi.insideFade" && c.giVolumeAttr == "inside") ||
             (plug == "gi.outsideFade" && c.giVolumeAttr == "outside")))
            return true;
        if (c.verb == EV::SetCubemapAttr && plug == "cubemap.radius" && c.cubemapAttr == "radius")
            return true;
        if (c.verb == EV::SetAudioAttr && plug.rfind("audio.", 0) == 0 &&
            (plug.substr(6) == c.audioAttr || (plug == "audio.gain" && c.audioAttr == "volume")))
            return true;
        if (c.verb == EV::SetAudioRoomAttr && plug.rfind("audioRoom.", 0) == 0 &&
            plug.substr(10) == c.roomAttr)
            return true;
        if (c.verb == EV::SetPhysicsBodyAttr && plug.rfind("physics.", 0) == 0 &&
            plug.substr(8) == c.physicsAttr)
            return true;
        if (c.verb == EV::SetTriggerVolumeAttr && plug.rfind("trigger.", 0) == 0 &&
            plug.substr(8) == c.triggerVolumeAttr)
            return true;
    }
    return false;
}

bool EditorApp::AddPlugOverrideRule(const std::string& pattern,
                                    const std::string& plug,
                                    const tour::plugs::Value& value) {
    if (!m_world || pattern.empty() || !tour::plugs::ValidValue(plug, value))
        return false;
    try {
        std::regex rx(pattern, std::regex::ECMAScript | std::regex::optimize);
        (void)rx;
    } catch (...) {
        Log("Override: invalid regex.");
        return false;
    }
    OverrideRule rule{};
    rule.id = m_nextOverrideId++;
    rule.attr = tour::OverrideAttr::Plug;
    rule.pattern = pattern;
    rule.plug = plug;
    rule.value = value;
    m_overrideRules.push_back(std::move(rule));
    ApplyOverrideRule(m_overrideRules.back());
    AutosaveTour();
    return true;
}

std::vector<uint32_t> EditorApp::MatchOverrideNodes(const std::string& pattern,
                                                    std::string& errOut) const {
    std::vector<uint32_t> out;
    errOut.clear();
    if (!m_world || pattern.empty())
        return out;
    std::regex rx;
    try {
        rx.assign(pattern, std::regex::ECMAScript | std::regex::optimize);
    } catch (const std::exception& e) {
        errOut = e.what();
        return out;
    }
    const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    for (uint32_t n = 0; n < uint32_t(scene.hierarchy.size()); ++n) {
        const std::string nm = ::tour::getNodeName(scene, int(n));
        if (nm.empty())
            continue;
        try {
            if (std::regex_search(nm, rx))
                out.push_back(n);
        } catch (...) {
        }
    }
    return out;
}

int EditorApp::CountOverrideMatches(const std::string& pattern) const {
    std::string err;
    bool bad = false;
    std::vector<uint32_t> out;
    if (!m_world || pattern.empty())
        return 0;
    try {
        std::regex rx(pattern, std::regex::ECMAScript | std::regex::optimize);
        const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
        int count = 0;
        for (uint32_t n = 0; n < uint32_t(scene.hierarchy.size()); ++n) {
            const std::string nm = ::tour::getNodeName(scene, int(n));
            if (!nm.empty() && std::regex_search(nm, rx))
                ++count;
        }
        return count;
    } catch (...) {
        (void)err;
        (void)bad;
        return -1;
    }
}

void EditorApp::ApplyOverrideRule(OverrideRule& r) {
    r.applied.clear();
    r.lastError.clear();
    r.lastMatches = 0;
    if (!m_world || !r.enabled || r.pattern.empty())
        return;
    if (r.attr == tour::OverrideAttr::Material &&
        (r.materialWorld == UINT32_MAX || r.materialWorld >= m_world->materialLocations.size())) {
        r.lastError = "bad material";
        return;
    }
    std::string err;
    const std::vector<uint32_t> hits = MatchOverrideNodes(r.pattern, err);
    if (!err.empty()) {
        r.lastError = err;
        return;
    }
    ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    int touched = 0;
    for (uint32_t n : hits) {
        if (r.attr == tour::OverrideAttr::Plug ? HasLocalPlugOverride(n, r.plug)
                                               : HasLocalOverride(n, r.attr))
            continue; // local wins: never touch
        OverrideApplied a{};
        a.node = n;
        switch (r.attr) {
        case tour::OverrideAttr::Plug: {
            tour::plugs::Value before;
            if (!tour::plugs::Read(scene, n, r.plug, before) || before == r.value ||
                !tour::plugs::Write(scene, n, r.plug, r.value))
                break;
            a.beforeValue = std::move(before);
            r.applied.push_back(a);
            ++touched;
            RefreshNodeDrawState(n);
            break;
        }
        case tour::OverrideAttr::Visibility: {
            if (scene.hidden.size() != scene.hierarchy.size())
                scene.hidden.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.hidden[n] != 0;
            if (a.beforeFlag == r.flag)
                break; // already at value: no write, no record
            if (r.flag)
                ::tour::MarkHidden(scene, int(n));
            else
                ::tour::ClearHidden(scene, int(n));
            r.applied.push_back(a);
            ++touched;
            break;
        }
        case tour::OverrideAttr::Material: {
            const ::tour::MaterialRow* row = FindMaterial(scene, n);
            a.beforeMaterial = row ? row->material : UINT32_MAX;
            if (a.beforeMaterial == r.materialWorld)
                break;
            SetMaterial(scene, n, r.materialWorld);
            RefreshNodeDrawState(n);
            r.applied.push_back(a);
            ++touched;
            break;
        }
        case tour::OverrideAttr::NoLightmap: {
            if (scene.noLightmap.size() != scene.hierarchy.size())
                scene.noLightmap.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.noLightmap[n] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkNoLightmap(scene, int(n));
            else
                ::tour::ClearNoLightmap(scene, int(n));
            r.applied.push_back(a);
            ++touched;
            break;
        }
        case tour::OverrideAttr::Lightmap: {
            if (scene.lightmap.size() != scene.hierarchy.size())
                scene.lightmap.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.lightmap[n] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkLightmap(scene, int(n));
            else
                ::tour::ClearLightmap(scene, int(n));
            r.applied.push_back(a);
            ++touched;
            break;
        }
        case tour::OverrideAttr::DitherCloseup: {
            if (scene.ditherCloseup.size() != scene.hierarchy.size())
                scene.ditherCloseup.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.ditherCloseup[n] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkDitherCloseup(scene, int(n));
            else
                ::tour::ClearDitherCloseup(scene, int(n));
            r.applied.push_back(a);
            ++touched;
            break;
        }
        case tour::OverrideAttr::Static: {
            a.beforeFlag = n < scene.staticRoot.size() && scene.staticRoot[n] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkSubtreeStatic(scene, int(n));
            else
                ::tour::ClearSubtreeStatic(scene, int(n));
            r.applied.push_back(a);
            ++touched;
            break;
        }
        case tour::OverrideAttr::VolumetricShadow: {
            a.beforeFlag = ::tour::IsCastsVolumetricShadowNode(scene, int(n));
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkCastsVolumetricShadow(scene, int(n));
            else
                ::tour::ClearCastsVolumetricShadow(scene, int(n));
            RefreshNodeDrawState(n);
            r.applied.push_back(a);
            ++touched;
            break;
        }
        case tour::OverrideAttr::IgnoreSdfBake: {
            a.beforeFlag = ::tour::IsIgnoreSdfBakeNode(scene, int(n));
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkIgnoreSdfBake(scene, int(n));
            else
                ::tour::ClearIgnoreSdfBake(scene, int(n));
            r.applied.push_back(a);
            ++touched;
            break;
        }
        }
    }
    r.lastMatches = int(hits.size());
    (void)touched;
}

void EditorApp::UnapplyOverrideRule(OverrideRule& r) {
    if (!m_world || r.applied.empty()) {
        r.applied.clear();
        return;
    }
    ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    for (auto it = r.applied.rbegin(); it != r.applied.rend(); ++it) {
        const uint32_t n = it->node;
        if (n >= scene.hierarchy.size())
            continue;
        if (r.attr == tour::OverrideAttr::Plug ? HasLocalPlugOverride(n, r.plug)
                                               : HasLocalOverride(n, r.attr))
            continue; // a local owns this node now: never clobber
        switch (r.attr) {
        case tour::OverrideAttr::Plug: {
            tour::plugs::Value current;
            if (tour::plugs::Read(scene, n, r.plug, current) && current == r.value &&
                tour::plugs::Write(scene, n, r.plug, it->beforeValue))
                RefreshNodeDrawState(n);
            break;
        }
        case tour::OverrideAttr::Visibility: {
            if (scene.hidden.size() != scene.hierarchy.size())
                continue;
            if ((scene.hidden[n] != 0) != r.flag)
                continue; // later rule/local changed it: keep
            if (r.flag)
                ::tour::ClearHidden(scene, int(n));
            // Restore the captured before (hidden==false default); when
            // before was hidden, re-mark.
            if (it->beforeFlag)
                ::tour::MarkHidden(scene, int(n));
            break;
        }
        case tour::OverrideAttr::Material: {
            const ::tour::MaterialRow* row = FindMaterial(scene, n);
            const uint32_t cur = row ? row->material : UINT32_MAX;
            if (cur != r.materialWorld)
                continue; // overwritten since: keep
            if (it->beforeMaterial == UINT32_MAX)
                RemoveMaterial(scene, n);
            else
                SetMaterial(scene, n, it->beforeMaterial);
            RefreshNodeDrawState(n);
            break;
        }
        case tour::OverrideAttr::NoLightmap: {
            if (scene.noLightmap.size() != scene.hierarchy.size())
                continue;
            if ((scene.noLightmap[n] != 0) != r.flag)
                continue;
            if (it->beforeFlag)
                ::tour::MarkNoLightmap(scene, int(n));
            else
                ::tour::ClearNoLightmap(scene, int(n));
            break;
        }
        case tour::OverrideAttr::Lightmap: {
            if (scene.lightmap.size() != scene.hierarchy.size())
                continue;
            if ((scene.lightmap[n] != 0) != r.flag)
                continue;
            if (it->beforeFlag)
                ::tour::MarkLightmap(scene, int(n));
            else
                ::tour::ClearLightmap(scene, int(n));
            break;
        }
        case tour::OverrideAttr::DitherCloseup: {
            if (scene.ditherCloseup.size() != scene.hierarchy.size())
                continue;
            if ((scene.ditherCloseup[n] != 0) != r.flag)
                continue;
            if (it->beforeFlag)
                ::tour::MarkDitherCloseup(scene, int(n));
            else
                ::tour::ClearDitherCloseup(scene, int(n));
            break;
        }
        case tour::OverrideAttr::Static: {
            const bool current = n < scene.staticRoot.size() && scene.staticRoot[n] != 0;
            if (current != r.flag)
                continue;
            if (it->beforeFlag)
                ::tour::MarkSubtreeStatic(scene, int(n));
            else
                ::tour::ClearSubtreeStatic(scene, int(n));
            break;
        }
        case tour::OverrideAttr::VolumetricShadow: {
            if (::tour::IsCastsVolumetricShadowNode(scene, int(n)) != r.flag)
                continue;
            if (it->beforeFlag)
                ::tour::MarkCastsVolumetricShadow(scene, int(n));
            else
                ::tour::ClearCastsVolumetricShadow(scene, int(n));
            RefreshNodeDrawState(n);
            break;
        }
        case tour::OverrideAttr::IgnoreSdfBake: {
            if (::tour::IsIgnoreSdfBakeNode(scene, int(n)) != r.flag)
                continue;
            if (it->beforeFlag)
                ::tour::MarkIgnoreSdfBake(scene, int(n));
            else
                ::tour::ClearIgnoreSdfBake(scene, int(n));
            break;
        }
        }
    }
    r.applied.clear();
    r.lastMatches = 0;
}

void EditorApp::ReapplyAllOverrides() {
    for (auto it = m_overrideRules.rbegin(); it != m_overrideRules.rend(); ++it)
        UnapplyOverrideRule(*it);
    for (auto& r : m_overrideRules)
        if (r.enabled)
            ApplyOverrideRule(r);
    if (m_world && !m_plugGraph.Evaluate(m_world->m_hierarchy))
        Log("tour: some connectAttr sources or destinations are unavailable.");
}

bool EditorApp::AddOverrideRule(tour::OverrideAttr attr,
                                const std::string& pattern,
                                bool flag,
                                uint32_t materialWorld) {
    if (!m_world || pattern.empty()) {
        Log("Override: empty pattern (nothing added).");
        return false;
    }
    try {
        std::regex rx(pattern, std::regex::ECMAScript | std::regex::optimize);
        (void)rx;
    } catch (const std::exception& e) {
        Log(std::string("Override: bad regex '") + pattern + "' (" + e.what() + ")");
        return false;
    }
    if (attr == tour::OverrideAttr::Material &&
        (materialWorld == UINT32_MAX || materialWorld >= m_world->materialLocations.size())) {
        Log("Override: bad material for rule.");
        return false;
    }
    OverrideRule r{};
    r.id = m_nextOverrideId++;
    r.enabled = true;
    r.attr = attr;
    r.pattern = pattern;
    r.flag = flag;
    r.materialWorld = materialWorld;
    m_overrideRules.push_back(std::move(r));
    ApplyOverrideRule(m_overrideRules.back());
    const OverrideRule& back = m_overrideRules.back();
    Log("Override #" + std::to_string(back.id) + " added (" +
        tour::DescribeOverride(tour::OverrideRule{.attr = back.attr,
                                                  .pattern = back.pattern,
                                                  .flag = back.flag,
                                                  .material = 0,
                                                  .enabled = back.enabled}) +
        ", matched " + std::to_string(back.lastMatches) + " nodes, wrote " +
        std::to_string(back.applied.size()) + ").");
    AutosaveTour();
    return true;
}

bool EditorApp::DeleteOverrideRule(uint32_t id) {
    for (auto it = m_overrideRules.begin(); it != m_overrideRules.end(); ++it) {
        if (it->id != id)
            continue;
        UnapplyOverrideRule(*it);
        m_overrideRules.erase(it);
        Log("Override #" + std::to_string(id) + " deleted.");
        AutosaveTour();
        return true;
    }
    return false;
}

bool EditorApp::SetOverrideEnabled(uint32_t id, bool enabled) {
    for (auto& r : m_overrideRules) {
        if (r.id != id)
            continue;
        if (r.enabled == enabled)
            return true;
        if (enabled) {
            r.enabled = true;
            ApplyOverrideRule(r);
        } else {
            UnapplyOverrideRule(r);
            r.enabled = false;
        }
        Log("Override #" + std::to_string(id) + (enabled ? " enabled." : " disabled."));
        AutosaveTour();
        return true;
    }
    return false;
}

bool EditorApp::SetOverrideFlag(uint32_t id, bool flag) {
    for (auto& r : m_overrideRules) {
        if (r.id != id)
            continue;
        if (r.attr == tour::OverrideAttr::Material || r.flag == flag)
            return true;
        UnapplyOverrideRule(r);
        r.flag = flag;
        if (r.enabled)
            ApplyOverrideRule(r);
        Log("Override #" + std::to_string(id) + " value -> " + (flag ? "on" : "off") + ".");
        AutosaveTour();
        return true;
    }
    return false;
}

bool EditorApp::MoveOverrideRule(uint32_t id, int dir) {
    if (dir == 0 || m_overrideRules.size() < 2)
        return false;
    for (size_t i = 0; i < m_overrideRules.size(); ++i) {
        if (m_overrideRules[i].id != id)
            continue;
        const int j = int(i) + (dir < 0 ? -1 : 1);
        if (j < 0 || j >= int(m_overrideRules.size()))
            return false;
        // Order matters (later wins): reapply the whole stack so scene
        // values follow the new precedence.
        std::swap(m_overrideRules[i], m_overrideRules[size_t(j)]);
        ReapplyAllOverrides();
        Log("Override #" + std::to_string(id) + " moved.");
        AutosaveTour();
        return true;
    }
    return false;
}

bool EditorApp::RetargetOverrideRule(uint32_t id, const std::string& pattern) {
    if (pattern.empty())
        return false;
    try {
        std::regex rx(pattern, std::regex::ECMAScript | std::regex::optimize);
        (void)rx;
    } catch (...) {
        return false;
    }
    for (auto& r : m_overrideRules) {
        if (r.id != id)
            continue;
        UnapplyOverrideRule(r);
        r.pattern = pattern;
        r.lastError.clear();
        if (r.enabled)
            ApplyOverrideRule(r);
        AutosaveTour();
        return true;
    }
    return false;
}

void EditorApp::ClearOverrideRules() {
    for (auto it = m_overrideRules.rbegin(); it != m_overrideRules.rend(); ++it)
        UnapplyOverrideRule(*it);
    m_overrideRules.clear();
    m_nextOverrideId = 1;
    m_overridePatternBuf[0] = '\0';
}

void EditorApp::SaveOverridesToDoc(tour::Doc& doc) const {
    doc.connections = m_plugGraph.Connections();
    graphui::SaveLayout(doc, "plugs.layout", m_plugCanvas);
    for (const OverrideRule& r : m_overrideRules) {
        tour::OverrideRule tr{};
        tr.attr = r.attr;
        tr.pattern = r.pattern;
        tr.enabled = r.enabled;
        if (r.attr == tour::OverrideAttr::Plug) {
            tr.plug = r.plug;
            tr.value = r.value;
        } else if (r.attr == tour::OverrideAttr::Material) {
            const int pool = WorldMatToCluster(r.materialWorld);
            if (pool < 0)
                continue; // stale material: skip, keep the tour loadable
            tr.material = uint32_t(pool);
        } else {
            tr.flag = r.flag;
        }
        doc.overrides.push_back(std::move(tr));
    }
}

void EditorApp::LoadOverridesFromDoc(const tour::Doc& doc) {
    graphui::LoadLayout(doc, "plugs.layout", m_plugCanvas);
    m_plugGraph = tour::plugs::Graph{};
    for (const auto& link : doc.connections)
        if (!m_plugGraph.Connect(link))
            Log("tour: rejected cyclic or incompatible connectAttr");
    m_overrideRules.clear();
    m_nextOverrideId = 1;
    for (const tour::OverrideRule& tr : doc.overrides) {
        OverrideRule r{};
        r.id = m_nextOverrideId++;
        r.enabled = tr.enabled;
        r.attr = tr.attr;
        r.pattern = tr.pattern;
        if (tr.attr == tour::OverrideAttr::Plug) {
            if (!tour::plugs::ValidValue(tr.plug, tr.value)) {
                --m_nextOverrideId;
                continue;
            }
            r.plug = tr.plug;
            r.value = tr.value;
        } else if (tr.attr == tour::OverrideAttr::Material) {
            const int wm = PageMatToWorld(tr.material);
            if (wm < 0) {
                Log("tour: override material out of range: " + std::to_string(tr.material) +
                    " (rule skipped)");
                --m_nextOverrideId;
                continue;
            }
            r.materialWorld = uint32_t(wm);
        } else {
            r.flag = tr.flag;
        }
        m_overrideRules.push_back(std::move(r));
    }
    for (auto& r : m_overrideRules)
        if (r.enabled)
            ApplyOverrideRule(r);
    if (!m_overrideRules.empty())
        Log("tour: applied " + std::to_string(m_overrideRules.size()) + " wide override rules.");
}

void EditorApp::NoteLocalOverrideWritten(uint32_t node, tour::OverrideAttr attr) {
    for (auto& r : m_overrideRules) {
        if (r.attr != attr || r.applied.empty())
            continue;
        r.applied.erase(std::remove_if(r.applied.begin(),
                                       r.applied.end(),
                                       [node](const OverrideApplied& a) { return a.node == node; }),
                        r.applied.end());
    }
}
void EditorApp::ReassertWideOverrides(uint32_t node) {
    if (!m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return;
    const std::string nm = ::tour::getNodeName(m_world->m_hierarchy, int(node));
    if (nm.empty())
        return;
    for (auto& r : m_overrideRules) {
        if (!r.enabled || r.pattern.empty())
            continue;
        if (r.attr == tour::OverrideAttr::Plug ? HasLocalPlugOverride(node, r.plug)
                                               : HasLocalOverride(node, r.attr))
            continue; // a local still owns it
        bool already = false;
        for (const auto& a : r.applied)
            if (a.node == node) {
                already = true;
                break;
            }
        if (already)
            continue;
        bool hit = false;
        try {
            std::regex rx(r.pattern, std::regex::ECMAScript | std::regex::optimize);
            hit = std::regex_search(nm, rx);
        } catch (...) {
            continue;
        }
        if (!hit)
            continue;
        // Capture before + write (same guards as ApplyOverrideRule).
        ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
        OverrideApplied a{};
        a.node = node;
        switch (r.attr) {
        case tour::OverrideAttr::Plug: {
            tour::plugs::Value before;
            if (!tour::plugs::Read(scene, node, r.plug, before) || before == r.value ||
                !tour::plugs::Write(scene, node, r.plug, r.value))
                break;
            a.beforeValue = std::move(before);
            r.applied.push_back(a);
            RefreshNodeDrawState(node);
            break;
        }
        case tour::OverrideAttr::Visibility: {
            if (scene.hidden.size() != scene.hierarchy.size())
                scene.hidden.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.hidden[node] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkHidden(scene, int(node));
            else
                ::tour::ClearHidden(scene, int(node));
            r.applied.push_back(a);
            break;
        }
        case tour::OverrideAttr::Material: {
            if (r.materialWorld == UINT32_MAX ||
                r.materialWorld >= m_world->materialLocations.size())
                break;
            const ::tour::MaterialRow* row = FindMaterial(scene, node);
            a.beforeMaterial = row ? row->material : UINT32_MAX;
            if (a.beforeMaterial == r.materialWorld)
                break;
            SetMaterial(scene, node, r.materialWorld);
            RefreshNodeDrawState(node);
            r.applied.push_back(a);
            break;
        }
        case tour::OverrideAttr::NoLightmap: {
            if (scene.noLightmap.size() != scene.hierarchy.size())
                scene.noLightmap.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.noLightmap[node] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkNoLightmap(scene, int(node));
            else
                ::tour::ClearNoLightmap(scene, int(node));
            r.applied.push_back(a);
            break;
        }
        case tour::OverrideAttr::Lightmap: {
            if (scene.lightmap.size() != scene.hierarchy.size())
                scene.lightmap.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.lightmap[node] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkLightmap(scene, int(node));
            else
                ::tour::ClearLightmap(scene, int(node));
            r.applied.push_back(a);
            break;
        }
        case tour::OverrideAttr::DitherCloseup: {
            if (scene.ditherCloseup.size() != scene.hierarchy.size())
                scene.ditherCloseup.assign(scene.hierarchy.size(), 0);
            a.beforeFlag = scene.ditherCloseup[node] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkDitherCloseup(scene, int(node));
            else
                ::tour::ClearDitherCloseup(scene, int(node));
            r.applied.push_back(a);
            break;
        }
        case tour::OverrideAttr::Static: {
            a.beforeFlag = node < scene.staticRoot.size() && scene.staticRoot[node] != 0;
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkSubtreeStatic(scene, int(node));
            else
                ::tour::ClearSubtreeStatic(scene, int(node));
            r.applied.push_back(a);
            break;
        }
        case tour::OverrideAttr::VolumetricShadow: {
            a.beforeFlag = ::tour::IsCastsVolumetricShadowNode(scene, int(node));
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkCastsVolumetricShadow(scene, int(node));
            else
                ::tour::ClearCastsVolumetricShadow(scene, int(node));
            RefreshNodeDrawState(node);
            r.applied.push_back(a);
            break;
        }
        case tour::OverrideAttr::IgnoreSdfBake: {
            a.beforeFlag = ::tour::IsIgnoreSdfBakeNode(scene, int(node));
            if (a.beforeFlag == r.flag)
                break;
            if (r.flag)
                ::tour::MarkIgnoreSdfBake(scene, int(node));
            else
                ::tour::ClearIgnoreSdfBake(scene, int(node));
            r.applied.push_back(a);
            break;
        }
        }
    }
}

bool EditorApp::ClearLocalOverrides(uint32_t node, tour::OverrideAttr attr) {
    std::vector<size_t> idx;
    for (size_t i = 0; i < m_historyCursor && i < m_history.size(); ++i)
        if (m_history[i].node == node && SameAttr(m_history[i].verb, attr))
            idx.push_back(i);
    if (idx.empty()) {
        Log("Override: node " + std::to_string(node) + " has no local " +
            tour::OverrideAttrName(attr) + " override.");
        return false;
    }
    // Undo chained entries newest-first: the earliest before-state is the
    // source value, so the node lands back on inherited (or rule) state.
    for (auto it = idx.rbegin(); it != idx.rend(); ++it)
        ExecCmd(m_history[*it], false);
    std::sort(idx.begin(), idx.end(), std::greater<size_t>());
    for (size_t i : idx)
        m_history.erase(m_history.begin() + ptrdiff_t(i));
    m_historyCursor -= idx.size();
    ReassertWideOverrides(node); // a matching wide rule resumes, if any
    AutosaveTour();
    Log("Override: cleared " + std::to_string(idx.size()) + " local " +
        tour::OverrideAttrName(attr) + " command(s) on node " + std::to_string(node) +
        " (now inherited).");
    return true;
}

// Last enabled rule of an attr matching a node name (later wins). Null
// when nothing wide applies — the inspector uses this to explain the
// evaluated value (source vs wide vs local).
const EditorApp::OverrideRule* EditorApp::LastWideRuleFor(tour::OverrideAttr attr,
                                                          const std::string& nodeName) const {
    const OverrideRule* hit = nullptr;
    if (nodeName.empty())
        return hit;
    for (const auto& r : m_overrideRules) {
        if (!r.enabled || r.attr != attr || r.pattern.empty())
            continue;
        try {
            std::regex rx(r.pattern, std::regex::ECMAScript | std::regex::optimize);
            if (std::regex_search(nodeName, rx))
                hit = &r;
        } catch (...) {
        }
    }
    return hit;
}

#ifndef EDITOR_NATIVE_TOOLS
void EditorApp::DrawInspectorOverrides(uint32_t node) {
    using tour::OverrideAttr;
    if (!m_world || node >= m_world->m_hierarchy.hierarchy.size())
        return;
    ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    const std::string nm = ::tour::getNodeName(scene, int(node));
    ImGui::Separator();
    ImGui::Text("Overrides (Clarisse-style)");
    // ---- VISIBILITY: the attribute is VISIBILITY with two states
    // (on = visible, off = hidden) — a FLAG CHIP like the material's
    // DS/Shadow row, never a negation-named checkbox ("Hidden" named
    // the negation of the attribute; on/off reads cleaner). The
    // effective state + the provenance ride the text below; the
    // semantics (hierarchical effective visibility) on hover.
    {
        const bool local = HasLocalOverride(node, OverrideAttr::Visibility);
        const OverrideRule* wide = LastWideRuleFor(OverrideAttr::Visibility, nm);
        const bool visible = !::tour::IsHiddenNode(scene, int(node));
        {
            if (visible) {
                ImGui::PushStyleColor(ImGuiCol_Button,
                                      ImGui::GetStyleColorVec4(ImGuiCol_TabSelected));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                      ImGui::GetStyleColorVec4(ImGuiCol_TabHovered));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                                      ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            }
            const bool clicked = ImGui::Button("Visibility", ImVec2(0.0f, 0.0f));
            if (visible)
                ImGui::PopStyleColor(3);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("VISIBILITY — on: this node renders; off: hidden.\n"
                                  "Effective visibility is hierarchical: a hidden\n"
                                  "ancestor hides this node too. Overrides stack:\n"
                                  "local beats wide (regex) beats inherited.");
            if (clicked) {
                // The command's flag is the HIDDEN state (the verb's
                // legacy semantics) — the chip is visibility, so the
                // write inverts: toggling OFF (hide) sets the flag.
                EditCmd c{};
                c.verb = EditVerb::SetVisibility;
                c.node = node;
                c.afterFlag = visible ? 1 : 0; // was hidden?
                c.beforeFlag = visible ? 0 : 1;
                Do(c);
            }
        }
        ImGui::SameLine();
        if (local)
            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "[local]");
        else if (wide)
            ImGui::TextColored(ImVec4(0.5f, 0.85f, 1.0f, 1.0f), "[wide #%u]", wide->id);
        else
            ImGui::TextDisabled("[inherited]");
        if (local) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear##vis"))
                ClearLocalOverrides(node, OverrideAttr::Visibility);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Drop the local visibility override (revert to inherited).");
        }
    }
    // ---- per-attr status rows (edits live in their legacy controls and
    // in the Overrides tab; this section explains the evaluated value) ----
    auto statusRow = [&](const char* label, OverrideAttr attr, const char* effText) {
        const bool local = HasLocalOverride(node, attr);
        const OverrideRule* wide = LastWideRuleFor(attr, nm);
        ImGui::Text("%s: %s", label, effText);
        ImGui::SameLine();
        if (local)
            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "[local]");
        else if (wide)
            ImGui::TextColored(ImVec4(0.5f, 0.85f, 1.0f, 1.0f), "[wide #%u]", wide->id);
        else
            ImGui::TextDisabled("[inherited]");
        if (local) {
            ImGui::SameLine();
            char btn[64];
            std::snprintf(btn, sizeof(btn), "Clear##%s", label);
            if (ImGui::SmallButton(btn))
                ClearLocalOverrides(node, attr);
        }
    };
    {
        char buf[64];
        if (const ::tour::MaterialRow* row = FindMaterial(scene, node))
            std::snprintf(buf, sizeof(buf), "mat.%u", row->material);
        else
            std::snprintf(buf, sizeof(buf), "(none)");
        statusRow("Material", OverrideAttr::Material, buf);
    }
    {
        const bool eff = ::tour::IsNoLightmapNode(scene, int(node));
        statusRow("Lightmap", OverrideAttr::NoLightmap, eff ? "excluded" : "baked");
    }
    {
        const bool eff = ::tour::IsDitherCloseupNode(scene, int(node));
        statusRow("Dither", OverrideAttr::DitherCloseup, eff ? "on" : "off");
    }
    {
        const bool eff = ::tour::IsIgnoreSdfBakeNode(scene, int(node));
        statusRow("SDF", OverrideAttr::IgnoreSdfBake, eff ? "excluded" : "baked");
    }
    // ---- which wide rules touch this node (evaluated-state debugging) ----
    {
        bool any = false;
        for (const auto& r : m_overrideRules) {
            if (!r.enabled || r.pattern.empty() || nm.empty())
                continue;
            bool hit = false;
            try {
                std::regex rx(r.pattern, std::regex::ECMAScript | std::regex::optimize);
                hit = std::regex_search(nm, rx);
            } catch (...) {
            }
            if (!hit)
                continue;
            if (!any) {
                ImGui::TextDisabled("wide rules matching this node:");
                any = true;
            }
            if (r.attr == OverrideAttr::Material)
                ImGui::BulletText(
                    "#%u %s -> mat.%u", r.id, tour::OverrideAttrName(r.attr), r.materialWorld);
            else
                ImGui::BulletText(
                    "#%u %s = %d", r.id, tour::OverrideAttrName(r.attr), r.flag ? 1 : 0);
        }
    }
}

#endif
void EditorApp::DrawOverridesPanel() {
    using tour::OverrideAttr;
    if (!m_world) {
        return;
    }
    // ---- add form: one compact row ----
    controls::Push("ovrAdd");
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SetNextItemWidth(240.0f);
#endif
    controls::Edit("regex (e.g. Building_.*)", m_overridePatternBuf, sizeof(m_overridePatternBuf));
    controls::Hint("ECMAScript regex over node names (regex_search). One rule "
                   "matches many nodes — the point of wide overrides.");
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SetNextItemWidth(130.0f);
#endif
    const char* kAttrs = "Visibility\0Material\0NoLightmap\0DitherCloseup\0Static\0Volumetric "
                         "shadow\0Bake lightmaps\0Ignore SDF bake\0Typed plug...\0";
    controls::Choice("Attribute##attr", &m_overrideAttrSel, kAttrs);
    if (m_overrideAttrSel == 1) {
        // Material value picker (world slots, like the Inspector combo).
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SetNextItemWidth(160.0f);
#endif
        std::string preview = "mat." + std::to_string(m_overrideMatSel);
        if (controls::Menu("Material##mat", preview.c_str())) {
            const uint32_t count = uint32_t(m_world->materialLocations.size());
            for (uint32_t i = 0; i < count; ++i) {
                const auto& loc = m_world->materialLocations[i];
                std::string uri =
                    loc.cluster ? std::string(loc.cluster->GetMaterialUri(loc.handle).Str()) : "";
                char item[320];
                std::snprintf(
                    item, sizeof(item), "%u: %s", i, uri.empty() ? "(unnamed)" : uri.c_str());
                const bool sel = (int(i) == m_overrideMatSel);
                if (controls::MenuItem(item, sel))
                    m_overrideMatSel = int(i);
            }
            controls::EndMenu();
        }
    } else if (m_overrideAttrSel == 8) {
        using namespace tour::plugs;
        m_overridePlugSel = std::clamp(m_overridePlugSel, 0, int(std::size(kDescriptors)) - 1);
        const Descriptor& selected = kDescriptors[m_overridePlugSel];
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SetNextItemWidth(175.0f);
#endif
        if (controls::Menu("##plug", selected.path.data())) {
            for (size_t k = 0; k < std::size(kDescriptors); ++k) {
                const Descriptor& d = kDescriptors[k];
                const std::string label = std::string(d.nodeType) + ": " + std::string(d.path);
                if (controls::MenuItem(label.c_str(), int(k) == m_overridePlugSel))
                    m_overridePlugSel = int(k);
            }
            controls::EndMenu();
        }
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SetNextItemWidth(130.0f);
#endif
        const Descriptor& active = kDescriptors[m_overridePlugSel];
        switch (active.kind) {
        case Kind::Boolean:
            controls::Check("Value##plugBool", &m_overridePlugBool);
            break;
        case Kind::Number:
            controls::Float("Plug value", &m_overridePlugNumber);
            break;
        case Kind::String:
            controls::Edit("Value##plugString", m_overridePlugString, sizeof(m_overridePlugString));
            break;
        }
    } else {
        // The bool value as the attribute's OWN two states ("on/off"
        // — never a negation-named flag: visibility rules read
        // "on = visible", stored inverted (the rule flag is the
        // legacy hidden bit) at the Add below.
        const char* flagLabel = "On";
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        controls::Check(flagLabel, &m_overrideFlagVal);
        {
            if (m_overrideAttrSel == 0)
                controls::Hint("VISIBILITY on: matched nodes "
                               "render. Off: matched nodes hide.");
            else if (m_overrideAttrSel == 2)
                controls::Hint("NoLightmap on: matched nodes "
                               "bake probe/sky-lit (excluded from the atlas).");
            else
                controls::Hint("On: matched nodes enable the selected flag.");
        }
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    {
        // Live match preview (before local-skip).
        const int n = CountOverrideMatches(m_overridePatternBuf);
        if (m_overridePatternBuf[0] == '\0')
            controls::Note("no pattern");
        else if (n < 0)
            controls::Note("bad regex");
        else
            controls::Note("%d match(es)", n);
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Add rule")) {
        const OverrideAttr attrs[] = {OverrideAttr::Visibility,
                                      OverrideAttr::Material,
                                      OverrideAttr::NoLightmap,
                                      OverrideAttr::DitherCloseup,
                                      OverrideAttr::Static,
                                      OverrideAttr::VolumetricShadow,
                                      OverrideAttr::Lightmap,
                                      OverrideAttr::IgnoreSdfBake,
                                      OverrideAttr::Plug};
        const OverrideAttr attr = attrs[std::clamp(m_overrideAttrSel, 0, 8)];
        const uint32_t mat = (m_overrideAttrSel == 1) ? uint32_t(m_overrideMatSel) : UINT32_MAX;
        // VISIBILITY inverts here: the form's checkbox is the
        // attribute's OWN state ("On" = visible), the stored rule
        // flag is the legacy hidden bit.
        const bool flag = m_overrideAttrSel == 0 ? !m_overrideFlagVal : m_overrideFlagVal;
        bool added = false;
        if (attr == OverrideAttr::Plug) {
            using namespace tour::plugs;
            const Descriptor& d =
                kDescriptors[std::clamp(m_overridePlugSel, 0, int(std::size(kDescriptors)) - 1)];
            Value value;
            switch (d.kind) {
            case Kind::Boolean:
                value = Value::Bool(m_overridePlugBool);
                break;
            case Kind::Number:
                value = Value::Number(m_overridePlugNumber);
                break;
            case Kind::String:
                value = Value::String(m_overridePlugString);
                break;
            }
            added = AddPlugOverrideRule(m_overridePatternBuf, std::string(d.path), value);
        } else
            added = AddOverrideRule(attr, m_overridePatternBuf, flag, mat);
        if (added)
            m_overridePatternBuf[0] = '\0';
    }
    controls::Pop();

    // Typed source -> destination scene plug wiring (Maya-style
    // connectAttr). The graph rejects mismatched types and cycles.
    controls::Heading("Plug connections");
    if (controls::Button("Edit scene plug graph..."))
        m_showPlugGraph = true;
    if (controls::Fold("Connect attributes")) {
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SetNextItemWidth(90.0f);
#endif
        controls::Integer("Source node", &m_connectSourceNode);
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SetNextItemWidth(90.0f);
#endif
        controls::Integer("Destination node", &m_connectDestNode);
        const auto choose = [](const char* id, int& selected) {
            using namespace tour::plugs;
            selected = std::clamp(selected, 0, int(std::size(kDescriptors)) - 1);
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::SetNextItemWidth(250.0f);
#endif
            if (controls::Menu(id, kDescriptors[selected].path.data())) {
                for (size_t i = 0; i < std::size(kDescriptors); ++i)
                    if (controls::MenuItem(kDescriptors[i].path.data(), int(i) == selected))
                        selected = int(i);
                controls::EndMenu();
            }
        };
        choose("Source plug", m_connectSourcePlug);
        choose("Destination plug", m_connectDestPlug);
        if (controls::Button("Connect")) {
            using namespace tour::plugs;
            if (m_connectSourceNode < 0 || m_connectDestNode < 0 || !m_world ||
                uint32_t(m_connectSourceNode) >= m_world->m_hierarchy.hierarchy.size() ||
                uint32_t(m_connectDestNode) >= m_world->m_hierarchy.hierarchy.size()) {
                Log("connectAttr: node ID out of range");
            } else {
                Connection e{};
                e.source = {uint32_t(m_connectSourceNode),
                            std::string(kDescriptors[m_connectSourcePlug].path)};
                e.destination = {uint32_t(m_connectDestNode),
                                 std::string(kDescriptors[m_connectDestPlug].path)};
                ConnectScenePlugs(e);
            }
        }
    }
    int connectionIndex = 0;
    for (const auto& link : m_plugGraph.Connections()) {
        controls::Push(connectionIndex++);
        controls::Note("%u.%s -> %u.%s",
                       link.source.node,
                       link.source.plug.c_str(),
                       link.destination.node,
                       link.destination.plug.c_str());
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Disconnect")) {
            const auto destination = link.destination;
            m_plugGraph.Disconnect(destination);
            m_plugCanvas.selectedLink = -1;
            AutosaveTour();
            controls::Pop();
            break;
        }
        controls::Pop();
    }

    if (m_overrideRules.empty()) {
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        controls::Note("No wide rules. Example: pattern \"Tree.*\" + Visibility/Hide "
                       "hides every tree in this shot without touching the source.");
        controls::Note("Precedence: source asset < rules top-to-bottom (later wins) < "
                       "per-node local edits (Inspector).");
        return;
    }

#ifdef EDITOR_NATIVE_TOOLS
    auto& f = controls::Form();
    std::vector<native::Row> rules;
    for (auto& rule : m_overrideRules) {
        rules.push_back(
            {std::to_string(rule.id),
             {rule.enabled ? "On" : "Off",
              rule.attr == OverrideAttr::Plug ? rule.plug
                                              : std::string(tour::OverrideAttrName(rule.attr)),
              rule.pattern,
              std::to_string(rule.lastMatches),
              std::to_string(rule.applied.size())}});
    }
    static uint32_t selected = 0;
    auto e =
        f.List("Rules",
               {{"Use", 36}, {"Attribute", 106}, {"Pattern", 140}, {"Match", 55}, {"Wrote", 55}},
               std::move(rules),
               6,
               false,
               std::to_string(selected));
    if (e.changed)
        selected = uint32_t(std::stoul(e.key));
    auto it = std::find_if(m_overrideRules.begin(), m_overrideRules.end(), [&](const auto& r) {
        return selected == r.id;
    });
    if (it != m_overrideRules.end()) {
        auto& r = *it;
        f.Push(std::to_string(r.id));
        bool en = r.enabled;
        if (f.Check("Enabled", &en, nullptr))
            SetOverrideEnabled(r.id, en);
        char pattern[256]{};
        std::snprintf(pattern, sizeof pattern, "%s", r.pattern.c_str());
        if (f.Edit("Pattern", pattern, sizeof pattern, nullptr))
            RetargetOverrideRule(r.id, pattern);
        if (!r.lastError.empty())
            f.Note("%s", r.lastError.c_str());
        if (r.attr == OverrideAttr::Plug) {
            using tour::plugs::Kind;
            if (r.value.kind == Kind::Number)
                f.Note("Value %.6g", r.value.number);
            else
                f.Note("Value %s",
                       r.value.kind == Kind::Boolean ? (r.value.boolean ? "on" : "off")
                                                     : r.value.text.c_str());
        } else if (r.attr == OverrideAttr::Material)
            f.Note("Material %u", r.materialWorld);
        else {
            bool value = r.attr == OverrideAttr::Visibility ? !r.flag : r.flag;
            if (f.Check("Value", &value, nullptr))
                SetOverrideFlag(r.id, !r.flag);
        }
        if (it != m_overrideRules.begin() && f.Action("Move up"))
            MoveOverrideRule(selected, -1);
        else if (std::next(it) != m_overrideRules.end() && f.Action("Move down"))
            MoveOverrideRule(selected, 1);
        else if (f.Action("Delete rule"))
            DeleteOverrideRule(selected);
        f.Pop();
    }
#else
    // ---- rule table (precedence order: later rows win) ----
    const float footerH = 30.0f;
    const float tableH = std::max(ImGui::GetContentRegionAvail().y - footerH, 60.0f);
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_NoSavedSettings;
    if (ImGui::BeginTable("##ovrTable", 7, flags, ImVec2(0.0f, tableH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 36.0f);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 28.0f);
        ImGui::TableSetupColumn("Attribute", ImGuiTableColumnFlags_WidthFixed, 100.0f);
        ImGui::TableSetupColumn("Pattern (regex)", ImGuiTableColumnFlags_WidthStretch, -1.0f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 96.0f);
        ImGui::TableSetupColumn("Match/Wrote", ImGuiTableColumnFlags_WidthFixed, 92.0f);
        ImGui::TableSetupColumn("Order", ImGuiTableColumnFlags_WidthFixed, 160.0f);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < m_overrideRules.size(); ++i) {
            OverrideRule& r = m_overrideRules[i];
            ImGui::PushID(int(r.id));
            ImGui::TableNextRow();
            // Eye: rule on/off (layer toggle).
            ImGui::TableNextColumn();
            if (EyeToggle("##eye", r.enabled))
                SetOverrideEnabled(r.id, !r.enabled);
            // Id.
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%u", r.id);
            // Attribute.
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.attr == OverrideAttr::Plug ? r.plug.c_str()
                                                                : tour::OverrideAttrName(r.attr));
            // Pattern (in-place retarget, Enter to re-apply).
            ImGui::TableNextColumn();
            {
                const bool bad = !r.lastError.empty();
                if (bad)
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                char patBuf[256];
                std::snprintf(patBuf, sizeof(patBuf), "%s", r.pattern.c_str());
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::InputText(
                        "##pat", patBuf, sizeof(patBuf), ImGuiInputTextFlags_EnterReturnsTrue))
                    RetargetOverrideRule(r.id, patBuf);
                if (bad) {
                    ImGui::PopStyleColor();
                    ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", r.lastError.c_str());
                } else if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Edit regex, Enter to re-apply.");
            }
            // Value (bool attrs flip in place; material is fixed).
            ImGui::TableNextColumn();
            if (r.attr == OverrideAttr::Plug) {
                using tour::plugs::Kind;
                switch (r.value.kind) {
                case Kind::Boolean:
                    ImGui::TextUnformatted(r.value.boolean ? "on" : "off");
                    break;
                case Kind::Number:
                    ImGui::Text("%.6g", r.value.number);
                    break;
                case Kind::String:
                    ImGui::TextUnformatted(r.value.text.c_str());
                    break;
                }
            } else if (r.attr == OverrideAttr::Material) {
                ImGui::Text("mat.%u", r.materialWorld);
                if (ImGui::IsItemHovered()) {
                    const auto& loc = r.materialWorld < m_world->materialLocations.size()
                                          ? m_world->materialLocations[r.materialWorld]
                                          : tour::World::MaterialLocation{};
                    if (loc.cluster)
                        ImGui::SetTooltip("%s",
                                          loc.cluster->GetMaterialUri(loc.handle).Str().c_str());
                }
            } else {
                // The rule's VALUE cell: the attribute's own two
                // states ("on"/"off"), never the negation-named
                // pair — a visibility rule reads "on = visible"
                // (the stored flag is the legacy hidden bit, the
                // display inverts).
                const bool valueOn = r.attr == OverrideAttr::Visibility ? !r.flag : r.flag;
                const char* lbl = valueOn ? "on" : "off";
                if (ImGui::SmallButton(lbl))
                    SetOverrideFlag(r.id, !r.flag);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Click to flip the rule's %s "
                                      "value (on = %s).",
                                      tour::OverrideAttrName(r.attr),
                                      r.attr == OverrideAttr::Visibility ? "visible" : "active");
            }
            // Matched / wrote.
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%d / %zu", r.lastMatches, r.applied.size());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%d node(s) matched the regex; %zu were written (nodes "
                                  "with a local override are skipped).",
                                  r.lastMatches,
                                  r.applied.size());
            // Order + delete.
            ImGui::TableNextColumn();
            {
                if (i > 0 && ImGui::SmallButton("^ Up"))
                    MoveOverrideRule(r.id, -1);
                ImGui::SameLine();
                if (i + 1 < m_overrideRules.size() && ImGui::SmallButton("v Dn"))
                    MoveOverrideRule(r.id, +1);
                ImGui::SameLine();
                if (ImGui::SmallButton("Del"))
                    DeleteOverrideRule(r.id);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    // Footer.
#endif
    if (controls::Button("Reapply all"))
        ReapplyAllOverrides();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    controls::Note("%zu rule(s) — later rows win over earlier ones; local edits "
                   "(Inspector) win over rules; deleting restores captured values.",
                   m_overrideRules.size());
}

} // namespace editor

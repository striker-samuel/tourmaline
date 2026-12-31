// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Editor UI: menu bar, outliner (hierarchy), inspector (transform /
// material / flags), cook panel, console, viewport overlay.
//
// Every edit goes through the CRUD command stack (Do/Undo/Redo); drags
// coalesce into one command per gesture via m_pending.

#include "editor_app.h"
#include "editor_asset_browser_nav.h" // collection folders belong at root
#include "editor_asset_creation.h"
#include "editor_asset_dcc.h"     // DCC source link + export build stage
#include "editor_asset_inspect.h" // generic file/directory inspector
#include "editor_attr_ui.h"       // the attribute-widget stubs (attr::Bool/...)
#include "editor_brush_cursor.h"
#include "editor_brush_presets.h"
#include "editor_brush_tip_ui.h"
#include "editor_brush_trace.h"
#include "editor_change_ui.h"
#include "editor_map_path.h"
#include "editor_sculpt_preview.h"
#include "editor_secondary_view.h"
#include "editor_tcp_names.h"
#include "modal_bindings.h"
#include "ui/commands.h"
#include "ui/dialogs/system_modal.h"
#include "ui/panel_registry.h"
#include "ui/toolbar_icons.h"
#include "ui/workspace.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <unordered_map>

#include <glm/gtc/type_ptr.hpp>

#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/shape_asset.h>
#include <Engine/ImGui/world_map_zones.h>
#include <Engine/Profile/profile.h>
#include <Engine/Rendergraph/terrain_quadtree.h>

#include <Engine/Asset/spriteset.h>
#include <SDL3/SDL_filesystem.h> // SDL_GetBasePath (staged export scripts)
#include <SDL3/SDL_misc.h>       // SDL_OpenURL: launch the local asset history UI
#include <imgui.h>
#include <imgui_impl_vulkan.h> // ImGui_ImplVulkan_AddTexture (TextureThumb)
#include <imgui_internal.h>    // DockBuilder: initial workspace graph + user reset
#include <stb_image.h>         // stbi_load (AssetSidecarThumb; impl in editor_branding)

#include <ktx.h>

#include <cmath>
#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shellapi.h> // ShellExecuteA (reveal-in-explorer)
#include <windows.h>
#endif

namespace editor {
using ui::PaletteAction;

// Dock windows own their placement and tabs. RenderFrame consumes the
// last completed "Viewport" client rectangle for its GPU scene pass.

bool EditorApp::ApplyBrushPreset(const brush::Preset& p) {
    if (p.kind == brush::Kind::WorldChannels)
        return m_ecotopes.applyPreset(p);
    if (!brush::Valid(p))
        return false;
    const bool scatter = p.kind == brush::Kind::Scatter;
    auto& menu = scatter ? m_scatterPresets : m_terrainPresets;
    std::snprintf(menu.name, sizeof(menu.name), "%s", p.name.c_str());
    (scatter ? m_scatterTip : m_terrainTip) = p.tip;
    (scatter ? m_scatterPen : m_sculptPen) = {p.pressureStrength, p.pressureRadius};
    if (!scatter) {
        m_paintRadius = p.radius;
        m_paintStrength = p.strength;
        m_paintStrokeSpacing = p.spacing;
        m_paintOp = p.operation;
    } else {
        m_scatterBrushRadius = p.radius;
        m_scatterBrushStrength = std::clamp(p.strength, 0.0f, 1.0f);
        m_scatterBrushSpacing = p.spacing;
        if (auto* graph = m_placement.current()) {
            bool changed = false;
            for (auto& [id, node] : graph->nodes) {
                using placement::NodeKind;
                const auto set = [&](const char* key, float value) {
                    if (float(placement::GetAttr(node, key)) == value)
                        return;
                    if (!changed)
                        m_placement.pushUndo();
                    changed = true;
                    placement::SetAttr(node, key, value);
                };
                if (node.kind == NodeKind::Density)
                    set("value", p.density);
                else if (node.kind == NodeKind::Transform) {
                    set("minScale", p.minScale);
                    set("maxScale", p.maxScale);
                } else if (node.kind == NodeKind::Spacing)
                    set("minSpacing", p.minDistance);
            }
            if (changed)
                MarkPlacementDirty();
        }
    }
    Log("Loaded brush preset: " + p.name);
    return true;
}

void EditorApp::DrawBrushPresetControls(bool scatter) {
    using namespace brush;
    ImGui::PushID(scatter ? "scatter_preset" : "terrain_preset");
    auto& menu = scatter ? m_scatterPresets : m_terrainPresets;
    auto& pen = scatter ? m_scatterPen : m_sculptPen;
    DrawPresetAsset(
        menu,
        scatter ? Kind::Scatter : Kind::Terrain,
        scatter ? m_scatterTip : m_terrainTip,
        scatter ? m_scatterBrushRadius : m_paintRadius,
        !scatter && m_paintOp == 4,
        !scatter && m_paintOp < 2,
        0.f,
        [&](const Preset& p) { ApplyBrushPreset(p); },
        [&] {
            Preset p;
            p.radius = scatter ? m_scatterBrushRadius : m_paintRadius;
            p.strength = scatter ? m_scatterBrushStrength : m_paintStrength;
            p.spacing = scatter ? m_scatterBrushSpacing : m_paintStrokeSpacing;
            p.operation = scatter ? 0 : m_paintOp;
            p.tip = scatter ? m_scatterTip : m_terrainTip;
            p.pressureStrength = pen.strength;
            p.pressureRadius = pen.radius;
            if (scatter) {
                if (const auto* graph = m_placement.current()) {
                    for (const auto& [id, node] : graph->nodes) {
                        using placement::NodeKind;
                        if (node.kind == NodeKind::Density)
                            p.density = float(placement::GetAttr(node, "value"));
                        else if (node.kind == NodeKind::Transform) {
                            p.minScale = float(placement::GetAttr(node, "minScale"));
                            p.maxScale = float(placement::GetAttr(node, "maxScale"));
                        } else if (node.kind == NodeKind::Spacing)
                            p.minDistance = float(placement::GetAttr(node, "minSpacing"));
                    }
                }
            }
            return p;
        });
    brush::DrawStrokePicker(scatter ? m_scatterStroke : m_sculptStroke);
    if (ImGui::TreeNode("Pen pressure")) {
        ImGui::Checkbox("Pressure affects strength", &pen.strength);
        ImGui::Checkbox("Pressure affects radius", &pen.radius);
        ImGui::TreePop();
    }
    ImGui::PopID();
}

void EditorApp::FinalizePending() {
    if (!m_pending.active)
        return;
    EditCmd& c = m_pending.cmd;
    switch (c.verb) {
    case EditVerb::Translate:
    case EditVerb::Rotate:
    case EditVerb::Scale: {
        glm::vec3 t, r, s;
        ReadLocalTRS(c.node, t, r, s);
        if (c.verb == EditVerb::Translate)
            c.afterVec = t;
        else if (c.verb == EditVerb::Rotate)
            c.afterVec = r;
        else
            c.afterVec = s;
        break;
    }
    case EditVerb::SetMatAttr: {
        glm::vec4 v4;
        double num = 0.0;
        ReadSharedMatAttr(c.matWorld, c.attr, v4, num);
        c.vec4 = v4;
        c.number = num;
        break;
    }
    default:
        break;
    }
    PushDone(c);
    m_pending.active = false;
    m_pending.cmd = EditCmd{};
}

bool EditorApp::TrackDrag(EditVerb verb,
                          uint32_t node,
                          const glm::mat4& beforeMat,
                          bool activated) {
    if (activated) {
        if (m_pending.active && (m_pending.cmd.verb != verb || m_pending.cmd.node != node))
            FinalizePending(); // switching controls mid-gesture
        m_pending.active = true;
        m_pending.cmd = EditCmd{};
        m_pending.cmd.verb = verb;
        m_pending.cmd.node = node;
        m_pending.cmd.beforeMat = beforeMat;
        return true;
    }
    return m_pending.active && m_pending.cmd.verb == verb && m_pending.cmd.node == node;
}

void EditorApp::FinishDrag() {
    PushDone(m_pending.cmd);
    m_pending.active = false;
    m_pending.cmd = EditCmd{};
}

void EditorApp::FinishMapStroke() {
    if (!m_mapPainting)
        return;
    brush_trace::Span commit(&brush_trace::Sample::commit);
    EndBrush(tour::brush::StrokeEnd::Commit);
}

static void DrawWindowPacing(tour::App& app, smvk::PresentMode active) {
    ImGui::SeparatorText("Editor window");
    ImGui::PushItemWidth(125.f);
    constexpr const char* modes[] = {"FIFO", "Mailbox", "Immediate", "Relaxed FIFO"};
    int selected = int(app.GetPresentMode());
    if (ImGui::Combo("Presentation", &selected, modes, int(std::size(modes))))
        app.SetPresentMode(smvk::PresentMode(selected));
    ImGui::SetItemTooltip("Mailbox presents the latest frame without tearing.\n"
                          "Immediate and relaxed FIFO can tear. Changes apply next frame.");
    if (active != app.GetPresentMode())
        ImGui::TextDisabled("Active: %s", modes[int(active)]);

    const auto limit = app.GetMaxFps();
    const auto label = limit ? std::to_string(limit) : std::string("No cap");
    if (ImGui::BeginCombo("FPS limit", label.c_str())) {
        for (const auto fps : {0u, 30u, 60u, 90u, 120u, 144u, 165u, 240u})
            if (ImGui::Selectable(fps ? std::to_string(fps).c_str() : "No cap", fps == limit))
                app.SetMaxFps(fps);
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Limit CPU frame rate while editing. Benchmarks bypass this cap.");
    ImGui::PopItemWidth();
}

void EditorApp::DrawPreviewSettings() {
    auto& mode = m_viewports[0].viewMode;
    if (ImGui::RadioButton("Lit", mode == ViewMode::Lit)) {
        mode = ViewMode::Lit;
        m_litView = 0;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Unlit editing", mode == ViewMode::Unlit))
        mode = ViewMode::Unlit;
    if (ImGui::RadioButton("MatCap", mode == ViewMode::MatCap))
        ModalViewMatCap();
    ImGui::SameLine();
    if (ImGui::RadioButton("LODs", mode == ViewMode::Lods))
        mode = ViewMode::Lods;
    ImGui::SetItemTooltip("F5   Show mesh LODs and terrain grid spacing.");
    if (mode == ViewMode::Lods && m_world && m_landscape.loaded()) {
        if (LiveViewViewport() == 0) {
            namespace lod = tour::terrain_lod;
            // Match LodPaletteColor in gpu_scene_palette.hlsli. These are
            // nominal triangle grid steps, independent of source resolution.
            constexpr ImVec4 colors[] = {{.20f, .90f, .30f, 1},
                                         {.95f, .85f, .20f, 1},
                                         {1, .55f, .15f, 1},
                                         {1, .20f, .20f, 1},
                                         {1, .20f, 1, 1}};
            static_assert(std::size(colors) == lod::Depth + 2);
            const float finest = m_world->terrainSource.hfield.meta.gBlock / (lod::Side - 1);
            ImGui::SeparatorText("Terrain grid");
            for (unsigned i = 0; i < std::size(colors); ++i) {
                const float step = i == 0 ? finest / lod::Quads : finest * (1u << (i - 1));
                ImGui::TextColored(colors[i], "LOD %u", i);
                ImGui::SameLine();
                ImGui::Text("%.3g m", step);
            }
        } else
            ImGui::TextDisabled("Baked view has the live terrain.");
    }
    if (mode == ViewMode::MatCap) {
        ImGui::PushItemWidth(125.f);
        int finish = int(m_matCap.finish);
        if (ImGui::Combo("Finish", &finish, "Clay\0Silver\0Terracotta\0"))
            m_matCap.finish = tour::TerrainMatCap::Finish(finish);
        ImGui::SliderFloat("Light angle",
                           &m_matCap.angle,
                           -180.f,
                           180.f,
                           "%.0f deg",
                           ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(
            "Relief", &m_matCap.relief, .5f, 4.f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("Exaggerate slopes in the preview. Heights stay unchanged.");
        ImGui::Checkbox("Water mesh", &m_matCap.water);
        ImGui::SetItemTooltip(
            "Show the authored water level and river meshes without enabling grass.");
        if (ImGui::SmallButton("Reset MatCap"))
            m_matCap = {};
        if (m_tool == Tool::Channels && m_ecotopes.showOverlay)
            ImGui::TextDisabled("Channel overlay takes priority.");
        ImGui::PopItemWidth();
    }
    DrawViewportQuality();
    ImGui::SeparatorText("Unlit editing");
    ImGui::Checkbox("Procedural detail", &m_unlitDetail);
    ImGui::SetItemTooltip("Show streamed vegetation, surface scatter and water. Brush marks stay "
                          "visible either way.");
    ImGui::TextUnformatted("Render scale");
    for (float scale : {.5f, .75f, 1.f}) {
        if (scale > .5f)
            ImGui::SameLine();
        if (ImGui::RadioButton(scale == .5f    ? "50%"
                               : scale == .75f ? "75%"
                                               : "100%",
                               m_unlitScale == scale))
            m_unlitScale = scale;
    }
    ImGui::TextDisabled("Primary view. F1 restores light.");

    DrawWindowPacing(*this, m_swapchain ? m_swapchain->GetActivePresentMode() : GetPresentMode());
}

static void DrawScatterMap(const tour::worldmap::Canvas& canvas,
                           const tour::worldmap::Bounds& bounds,
                           placement::PreviewCache& preview) {
    namespace wm = tour::worldmap;
    if (!preview.ok)
        return;
    auto* draw = canvas.dl;
    const auto view = canvas.visible();
    draw->PushClipRect(canvas.project(bounds.lo), canvas.project(bounds.hi), true);
    const auto sample = preview.mapSample(canvas.state.view.scale);
    if (preview.useScatterCells) {
        const auto& mask = preview.scatter.overview(view.lo, view.hi);
        const auto grid = [&](glm::vec2 p) {
            return glm::clamp((p - mask.origin) / mask.spacing, 0.f, float(mask.width - 1));
        };
        const glm::ivec2 lo(grid(view.lo)), hi(glm::ceil(grid(view.hi)));
        auto tint = [](float weight) { return IM_COL32(255, 175, 48, int(160 * weight + .5f)); };
        for (int z = lo.y; z < hi.y; ++z) {
            for (int x = lo.x; x < hi.x; ++x) {
                const auto* a = mask.weights.data() + z * mask.width + x;
                const auto* b = a + mask.width;
                if (a[0] + a[1] + b[0] + b[1] == 0.f)
                    continue;
                const auto at = mask.origin + glm::vec2(x, z) * mask.spacing;
                draw->AddRectFilledMultiColor(canvas.project(at),
                                              canvas.project(at + mask.spacing),
                                              tint(a[0]),
                                              tint(a[1]),
                                              tint(b[1]),
                                              tint(b[0]));
            }
        }
    }
    for (const auto& instance : preview.accepted) {
        const auto at = wm::xz(instance.p);
        if (view.contains(at) && sample.includes(instance.id))
            draw->AddCircleFilled(canvas.project(at), 1.45f, IM_COL32(255, 238, 166, 218), 6);
    }
    if (const auto* pin = preview.traced()) {
        const auto at = canvas.project(wm::xz(pin->p));
        draw->AddCircle(at, 6, wm::ink, 16, 4.f);
        draw->AddCircle(at, 6, wm::paper, 16, 2.f);
    }
    draw->PopClipRect();
    if (!preview.useScatterCells || canvas.size.y < 160)
        return;
    const auto start = canvas.pos + glm::vec2(7, canvas.size.y - 53 - ImGui::GetFontSize());
    const auto legend = [&](glm::vec2 at, const char* text, bool density) {
        const auto size = wm::xy(ImGui::CalcTextSize(text)) + glm::vec2(25, 6);
        if (at.x + size.x > canvas.pos.x + canvas.size.x - 7)
            return size.x;
        draw->AddRectFilled(wm::pixel(at), wm::pixel(at + size), wm::ink, 3);
        const auto center = at + glm::vec2(10, .5f * size.y);
        if (density)
            draw->AddRectFilled(
                wm::pixel(center - 4.f), wm::pixel(center + 4.f), IM_COL32(255, 175, 48, 230), 1);
        else
            draw->AddCircleFilled(wm::pixel(center), 2.5f, IM_COL32(255, 238, 166, 255), 8);
        draw->AddText(wm::pixel(at + glm::vec2(19, 3)), wm::paper, text);
        return size.x;
    };
    const float width = legend(start, "Density", true);
    legend(start + glm::vec2(width + 4, 0),
           sample.fraction < 1.f ? "Nearby placements (sample)" : "Nearby placements",
           false);
}

// Editor world-map top view: world X is right, +Z is down. The base grid
// uses the viewport grid at close range and metric divisions at world scale.
void EditorApp::DrawWorldMapPanel() {
    const auto stylus = ImGui::GetIO().MouseSource == ImGuiMouseSource_Pen
                            ? tour::ui::CurrentPen().value_or(tour::ui::PenSample{})
                            : tour::ui::PenSample{};
    const auto command = std::exchange(m_mapCommand, tour::worldmap::Command::None);
    if (m_ecotopes.layerPicker(m_world.get(), m_landscape.directory))
        SelectMapSource(true);
    auto mapTarget = ActiveCam().pivot();
    if (m_ecotopes.draw(mapTarget,
                        command,
                        m_mapReadout,
                        stylus,
                        true,
                        true,
                        m_landscape.directory,
                        m_world && m_landscape.loaded() ? &m_world->terrainSource.hfield : nullptr,
                        m_landscape.heightRevision,
                        m_world.get(),
                        &m_atmosphere)) {
        if (mapTarget != ActiveCam().pivot()) {
            ActiveCam().terrainFocus.reset();
            ActiveCam().target = mapTarget;
        }
        FinishMapStroke();
        m_mapHasTerrain = m_ecotopes.document() != nullptr;
        return;
    }
    m_mapSceneFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    const bool landscape = m_world && m_landscape.loaded();
    std::vector<uint32_t> ids;
    if (m_world) {
        for (const auto& [id, g] : m_terrainGroups)
            if (!g.deleted && g.data.heights.width > 1 && g.data.heights.height > 1 &&
                g.data.params.size > 0.0f)
                ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    const uint32_t selected = m_world ? TerrainGroupOf(m_selected) : UINT32_MAX;
    if (selected != UINT32_MAX && selected != m_worldMapGroup &&
        std::binary_search(ids.begin(), ids.end(), selected)) {
        m_worldMapGroup = selected;
        m_map.view.scale = 0.f;
    }
    if (landscape)
        ids.push_back(UINT32_MAX);
    const bool hasTerrain = !ids.empty();
    m_mapHasTerrain = hasTerrain;
    uint32_t group = hasTerrain ? m_worldMapGroup : UINT32_MAX;
    if (hasTerrain && !std::binary_search(ids.begin(), ids.end(), group)) {
        group = ids.front();
        m_map.view.scale = 0.f;
    }
    if (hasTerrain) {
        const auto label = [&](uint32_t id) {
            return id == UINT32_MAX ? m_landscape.name : std::to_string(id);
        };
        if (ids.size() > 1 || !landscape) {
            if (ImGui::BeginCombo("Terrain group", label(group).c_str())) {
                for (uint32_t id : ids)
                    if (ImGui::Selectable(label(id).c_str(), id == group))
                        group = id;
                ImGui::EndCombo();
            }
        }
        if (group != m_worldMapGroup) {
            FinishMapStroke();
            m_worldMapGroup = group;
            m_map.view.scale = 0.f;
            SetSelection(group);
        }
    } else if (m_worldMapGroup != UINT32_MAX) {
        m_worldMapGroup = UINT32_MAX;
        m_map.view.scale = 0.f;
    }

    const auto* field = landscape && group == UINT32_MAX ? &m_world->terrainSource.hfield : nullptr;
    const auto* data = hasTerrain && !field ? &m_terrainGroups.at(group).data : nullptr;
    const auto* p = data ? &data->params : nullptr;
    const float cell = std::max(m_gridSize, 0.05f);
    const int extent = int(std::clamp<uint32_t>(m_gridExtent, 2, 512));
    const float gridRadius = float(extent) * cell;
    namespace wm = tour::worldmap;
    wm::Bounds bounds = p ? wm::Bounds{p->origin, p->origin + p->size}
                          : wm::Bounds{glm::vec2(-gridRadius), glm::vec2(gridRadius)};
    if (field) {
        bounds.lo = {field->meta.originX, field->meta.originZ};
        bounds.hi = bounds.lo + field->meta.worldSize;
    }
    const auto height = [&](glm::vec2 at) -> std::optional<float> {
        if (!bounds.contains(at))
            return {};
        if (field)
            return smvk::terrain::SampleHeight(*field, at.x, at.y);
        if (data)
            return data->heights.sampleHeight(at.x, at.y);
        return {};
    };
    BoundCameraPose pose{};
    const bool bound = BoundCameraPoseFor(m_activeVp, pose);
    auto& camera = ActiveCam();
    const auto eye = wm::xz(bound ? pose.eye : EditorCamEye(camera));
    const auto forward = bound ? wm::xz(pose.fwd) : wm::xz(camera.target) - eye;
    const auto* scene = m_world ? &m_world->m_hierarchy : nullptr;
    const auto visible = [&](uint32_t node) {
        return scene && node < scene->globalTransform.size() && !m_deletedNodes.contains(node) &&
               tour::IsVisibleNode(*scene, int(node));
    };
    wm::toolbar(
        m_map,
        bounds,
        eye,
        hasTerrain,
        true,
        [&] {
            if (hasTerrain)
                ImGui::Checkbox("Terrain tiles", &m_map.tiles);
            if (field && m_landscape.water)
                ImGui::Checkbox("Water", &m_map.water);
            ImGui::Checkbox("Scene markers", &m_map.markers);
            wm::hint("Lights in gold, cameras in cyan, cubemaps in violet. Click to select.");
        },
        [&] {
            if (visible(m_selected) && ImGui::MenuItem("Selection"))
                m_map.view.focus(wm::xz(scene->globalTransform[m_selected][3]));
            if (!bound && ImGui::MenuItem("Orbit target"))
                m_map.view.focus(wm::xz(camera.pivot()));
            if (scene)
                wm::zoneLocations(m_map, *scene, visible);
        },
        field ? "Paint" : "Sculpt",
        command);
    const bool paint = hasTerrain && m_map.tool == wm::Tool::Sculpt;
    const bool scatter = field && m_tool == Tool::Scatter;
    wm::Canvas canvas{m_map};
    if (!canvas.begin(bounds, eye)) {
        FinishMapStroke();
        return;
    }
    auto* draw = canvas.dl;
    float interval = 0;
    if (field) {
        wm::ReliefSource relief{};
        relief.revision = m_landscape.heightRevision;
        const auto& rect = m_landscape.mapHeights;
        const float spacing = field->meta.hTileSize / float(field->meta.hRes);
        // Include the bilinear footprint around the changed texel centers.
        const wm::Bounds changed{bounds.lo + (glm::vec2(rect.x0, rect.z0) - 1.f) * spacing,
                                 bounds.lo + (glm::vec2(rect.x1, rect.z1) + 1.f) * spacing};
        interval = wm::relief(
            canvas,
            bounds,
            field->meta.baseY,
            field->meta.baseY + field->meta.range,
            m_landscape.water,
            [&](glm::vec2 at) { return smvk::terrain::SampleHeight(*field, at.x, at.y); },
            [](glm::vec2, glm::vec3 color) { return color; },
            nullptr,
            &relief,
            rect.empty() ? nullptr : &changed,
            wm::ReliefChange::Height);
        if (m_map.reliefKey && m_map.reliefKey->source.revision == relief.revision)
            m_landscape.mapHeights = {};
    } else if (data) {
        interval = wm::relief(
            canvas,
            bounds,
            0.f,
            p->height,
            std::nullopt,
            [&](glm::vec2 point) { return data->heights.sampleHeight(point.x, point.y); },
            [](glm::vec2, glm::vec3 color) { return color; });
    }
    if (field)
        canvas.grid();
    else
        canvas.grid(cell, extent);
    if (field && m_map.tiles) {
        const int n = int(std::round(field->meta.worldSize / field->meta.hTileSize));
        for (int i = 0; i <= n; ++i) {
            const float offset = i * field->meta.hTileSize;
            draw->AddLine(canvas.project(bounds.lo + glm::vec2(offset, 0)),
                          canvas.project({bounds.lo.x + offset, bounds.hi.y}),
                          wm::gold);
            draw->AddLine(canvas.project(bounds.lo + glm::vec2(0, offset)),
                          canvas.project({bounds.hi.x, bounds.lo.y + offset}),
                          wm::gold);
        }
    }
    if (data && m_map.tiles) {
        // Use the terrain's shared sample boundaries, including uneven splits.
        const float step = p->size / float(data->heights.width - 1);
        for (uint32_t tz = 0; tz < data->tilesZ; ++tz)
            for (uint32_t tx = 0; tx < data->tilesX; ++tx) {
                uint32_t x0, x1, z0, z1;
                tour::TerrainTileRange(*data, tx, tz, x0, x1, z0, z1);
                const auto a = p->origin + glm::vec2(x0, z0) * step;
                const auto b = p->origin + glm::vec2(x1, z1) * step;
                draw->AddRect(canvas.project(a), canvas.project(b), IM_COL32(240, 203, 113, 196));
            }
    }
    if (!m_mapRadiusDrag.active)
        m_mapRadiusDrag.anchor(canvas.cursor.x, canvas.cursor.y);
    const auto cursor = glm::vec2(m_mapRadiusDrag.worldX, m_mapRadiusDrag.worldZ);
    const auto ground = height(cursor);
    const auto& penSettings = scatter ? m_scatterPen : m_sculptPen;
    const auto [mapStrengthScale, mapRadiusScale] = penSettings.scales(stylus.pressure);
    const bool validDomain = !scatter || BrushOnLandscape();
    // Sculpt samples describe the input heightfield. Scatter dots and the
    // inspector describe the result of this frame's dab, including mouse-up.
    auto drawTip = [&] {
        if (canvas.hovered && paint && ground && validDomain) {
            const BrushContact pointer{{cursor.x, *ground, cursor.y},
                                       mapStrengthScale,
                                       mapRadiusScale,
                                       stylus.eraser || ImGui::GetIO().KeyAlt};
            const auto dab = m_mapPainting ? m_gesture.preview(pointer, m_gestureRadius) : pointer;
            const auto xz = wm::xz(dab.hit);
            const auto at = canvas.project(xz);
            const float size = m_paintRadius * dab.radius;
            const float radius = scatter ? BrushRadius(dab.radius)
                                 : field ? LandscapeRadius(size)
                                         : size;
            auto last =
                m_mapPainting ? (scatter ? m_scatterPaintLast : m_paintLast) : glm::vec2(-1e9f);
            if (m_mapPainting && m_gesture.anchor && m_gesture.mode != brush::Stroke::Dot) {
                const auto anchor = wm::xz(m_gesture.anchor->hit);
                const auto start = canvas.project(anchor);
                const auto end = wm::pixel(canvas.mouse);
                draw->AddLine(start, end, wm::ink, 3.5f);
                draw->AddLine(start, end, wm::gold, 1.5f);
                draw->AddCircleFilled(start, 3.5f, wm::gold);
                if (m_gesture.mode == brush::Stroke::Line)
                    last = anchor;
            }
            const auto guide =
                brush::CursorTip(scatter ? m_scatterTip : m_terrainTip, xz, last, m_brushDirection);
            MapTipOutline(canvas,
                          xz,
                          guide,
                          radius,
                          !scatter && m_paintOp == 4,
                          scatter ? wm::mint : wm::gold);
            if (field && !scatter && m_showSculptSamples) {
                brush::DrawSamples(*draw,
                                   *field,
                                   {dab.hit,
                                    radius,
                                    m_paintStrength * dab.strength,
                                    m_paintOp,
                                    dab.eraser,
                                    m_landscape.flatten,
                                    guide},
                                   last,
                                   [&](glm::vec3 p) -> std::optional<ImVec2> {
                                       return canvas.project(wm::xz(p));
                                   });
            }
            draw->AddCircle(at, radius * m_map.view.scale, wm::ink, 64, 3.f);
            draw->AddCircle(
                at, radius * m_map.view.scale, scatter ? wm::mint : wm::paper, 64, 1.5f);
        }
    };
    if (!scatter)
        drawTip();
    const bool released = m_mapPainting && ImGui::IsMouseReleased(0) && ImGui::IsItemDeactivated();
    const bool captured = m_mapPainting && MapDragCaptured(canvas, released);
    const bool press = !m_mapPainting && ground && canvas.painting && ImGui::IsMouseClicked(0);
    const bool resizing = m_mapRadiusDrag.update(press && ImGui::IsKeyDown(ImGuiKey_B),
                                                 ImGui::IsMouseDown(0),
                                                 canvas.mouse.x,
                                                 scatter ? m_scatterBrushRadius : m_paintRadius,
                                                 .5f,
                                                 256.f);
    if (resizing) {
        if (press)
            m_mapRadiusStartY = canvas.mouse.y;
        if (ImGui::IsMouseReleased(0))
            RestoreMapBrushCursor(m_mapRadiusDrag.startX, m_mapRadiusStartY);
        ImGui::SetTooltip("Radius %.2f m", scatter ? m_scatterBrushRadius : m_paintRadius);
    }
    const bool start = press && !resizing;
    const bool inspect = scatter && !m_mapPainting && ImGui::GetIO().KeyShift;
    if (paint && validDomain && !m_brushPressed && !inspect && (start || captured)) {
        if (auto* sample = brush_trace::current) {
            sample->tool = scatter ? "map-scatter" : "map-sculpt";
            sample->action = released ? "release" : m_mapPainting ? "drag" : "press";
        }
        const bool continuing = m_mapPainting;
        if (!continuing)
            BeginBrush(scatter ? Tool::Scatter : Tool::Sculpt, group);
        m_mapPainting = true;
        brush_trace::Span dab(&brush_trace::Sample::dab);
        MapStroke(
            canvas,
            bounds,
            continuing,
            stylus,
            [&](glm::vec2 at, auto sample) {
                const auto y = at == cursor ? ground : height(at);
                const auto scales = penSettings.scales(sample.pressure);
                if (y)
                    SampleBrush({{at.x, *y, at.y},
                                 scales.strength,
                                 scales.radius,
                                 sample.eraser,
                                 sample.shift,
                                 sample.alt});
                else
                    BrushGap();
            },
            [&] { BrushGap(); });
        if (released)
            ReleaseBrush();
    } else if (m_mapPainting) {
        BrushGap();
    }
    if (!ImGui::IsMouseDown(0) || !paint)
        FinishMapStroke();
    if (field && m_showSculptChanges && !m_landscape.before.empty())
        brush::DrawStrokeChanges(
            *draw, *field, m_landscape, [&](glm::vec3 p) -> std::optional<ImVec2> {
                return canvas.project(wm::xz(p));
            });
    if (paint && scatter && validDomain) {
        if (m_placement.preview.dirty)
            RefreshPlacementPreview();
        auto& preview = m_placement.preview;
        if (start && inspect && !m_brushPressed) {
            const auto view = canvas.visible();
            preview.pin(preview.mapMarker(cursor, canvas.state.view.scale, view.lo, view.hi));
        }
        DrawScatterMap(canvas, bounds, preview);
    }
    uint32_t hit = UINT32_MAX;
    if (scene) {
        hit = wm::zones(canvas, *scene, visible).pointed;
        if (m_map.markers) {
            const auto view = canvas.visible();
            const auto markers = [&](const auto& rows, ImU32 color, const char* kind) {
                unsigned count = 0;
                for (const auto& row : rows) {
                    if (count >= 512)
                        break;
                    if (!visible(row.node))
                        continue;
                    const auto point = wm::xz(scene->globalTransform[row.node][3]);
                    if (!view.contains(point))
                        continue;
                    ++count;
                    const auto center = canvas.screen(point);
                    draw->AddCircleFilled(wm::pixel(center), 5, wm::ink);
                    draw->AddCircleFilled(wm::pixel(center), 3.5f, color);
                    if (canvas.hovered && glm::distance(center, canvas.mouse) < 7.f) {
                        hit = row.node;
                        ImGui::SetTooltip(
                            "%s   %s  #%u", kind, wm::nodeName(*scene, hit).c_str(), hit);
                    }
                }
            };
            markers(scene->tables.lights, wm::gold, "Light");
            markers(scene->tables.cameras, IM_COL32(93, 200, 255, 255), "Camera");
            markers(scene->tables.cubemaps, IM_COL32(213, 142, 255, 255), "Cubemap");
        }
        if (visible(m_selected)) {
            const auto where = wm::xz(scene->globalTransform[m_selected][3]);
            draw->AddCircle(canvas.project(where), 10, wm::gold, 24, 2);
            if (canvas.visible().contains(where))
                canvas.tag(canvas.screen(where) + glm::vec2(12, 4),
                           wm::nodeName(*scene, m_selected).c_str(),
                           wm::gold);
        }
    }
    if (canvas.click) {
        if (hit != UINT32_MAX)
            SetSelection(hit);
        else if (!bound) {
            camera.terrainFocus.reset();
            camera.target = glm::vec3(cursor.x, ground.value_or(camera.target.y), cursor.y);
        }
    }
    if (m_map.camera && !bound)
        draw->AddCircle(canvas.project(wm::xz(camera.pivot())), 5, wm::mint, 16, 1.5f);
    canvas.camera(eye, forward);

    if (scatter && !inspect)
        drawTip();
    char info[80]{};
    if (paint && !validDomain)
        std::snprintf(info, sizeof(info), "Bind the scatter graph to the scene terrain to paint.");
    else if (canvas.hovered && paint && scatter && ground) {
        if (inspect)
            std::snprintf(info, sizeof(info), "Shift-click a dot to trace its placement");
        else if (auto sample = m_placement.scatterAt(cursor))
            sample->label(info, sizeof(info));
    } else if (bound)
        std::snprintf(info, sizeof(info), "Locked scene camera");
    else if (interval > 0)
        std::snprintf(info, sizeof(info), "Contours %g m", interval);
    canvas.finish(eye, height, info, &m_mapReadout);
}

// ---- the live-view image lane (the offscreen scene RT) ----------
// Bind the WYSIWYG inline LDR target as an ImGui user texture for BOTH
// docked and detached Viewport windows. ImGui's own draw order and clip
// rects keep the scene below the dock chrome, panels, and popups. The same shape
// as TextureThumb: a cached descriptor rebuilt when the physical
// view changes (an inline-target recreate) and released on
// teardown/recreate - never per frame.
ImTextureID EditorApp::WysiwygStageTexture() {
    if (!m_wysiwyg || !m_wysiwygValid || !m_context || !m_imgui)
        return ImTextureID(0);
    const smvk::ImageViewHandle view = m_wysiwyg->InlineTargetView();
    if (view.empty() || view != m_renderedInlineView)
        return ImTextureID(0);
    if (m_wysiwygDetachedTex != 0 && m_wysiwygDetachedPhysical == view)
        return m_wysiwygDetachedTex;
    DropWysiwygStageTexture();
    m_wysiwygDetachedTex = RegisterPreviewImage(view);
    m_wysiwygDetachedPhysical = view;
    return m_wysiwygDetachedTex;
}

ImTextureID EditorApp::RegisterPreviewImage(smvk::ImageViewHandle view) {
    const void* vkView = m_context->GetImageViewVkImageView(view);
    if (!vkView)
        return ImTextureID(0);
    // The same linear/clamp sampler the main-swapchain composite
    // samples the target with (lazy-shared with the thumbnail lane).
    if (m_cubeFaceSampler == UINT32_MAX) {
        m_cubeFaceSampler = m_context->GetOrCreateSampler(
            smvk::SamplerCreateInfo{.magFilter = smvk::Filter::Linear,
                                    .minFilter = smvk::Filter::Linear,
                                    .mipmapMode = smvk::MipmapMode::Nearest,
                                    .addressU = smvk::AddressMode::ClampToEdge,
                                    .addressV = smvk::AddressMode::ClampToEdge,
                                    .addressW = smvk::AddressMode::ClampToEdge,
                                    .maxAnisotropy = 1.0f});
    }
    const void* vkSampler = m_context->GetVkSamplerOpaque(m_cubeFaceSampler);
    if (!vkSampler)
        return ImTextureID(0);
    VkDescriptorSet set = ImGui_ImplVulkan_AddTexture(VkSampler(const_cast<void*>(vkSampler)),
                                                      VkImageView(const_cast<void*>(vkView)),
                                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (set == VK_NULL_HANDLE)
        return ImTextureID(0);
    return ImTextureID(reinterpret_cast<ImU64>(set));
}

void EditorApp::DropPrefabTexture(ImTextureID& texture) {
    if (!texture)
        return;
    ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(ImU64(texture)));
    texture = 0;
}

void EditorApp::DropWysiwygStageTexture() {
    if (m_wysiwygDetachedTex == 0) {
        m_wysiwygDetachedPhysical = smvk::ImageViewHandle{};
        return;
    }
    ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(ImU64(m_wysiwygDetachedTex)));
    m_wysiwygDetachedTex = 0;
    m_wysiwygDetachedPhysical = smvk::ImageViewHandle{};
}

ImTextureID EditorApp::LegacyStageTexture() {
    if (!m_imgui || !m_context || m_legacyStageView.empty())
        return ImTextureID(0);
    const smvk::ImageViewHandle view = m_legacyStageView;
    if (m_legacyStageTex != 0 && m_legacyStagePhysical == view)
        return m_legacyStageTex;
    DropLegacyStageTexture();
    m_legacyStageTex = RegisterPreviewImage(view);
    m_legacyStagePhysical = view;
    return m_legacyStageTex;
}

void EditorApp::DropLegacyStageTexture() {
    if (m_legacyStageTex != 0)
        ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(ImU64(m_legacyStageTex)));
    m_legacyStageTex = 0;
    m_legacyStagePhysical = {};
}

static void FitWorkspaceDocks(ImGuiID id, ImVec2 size, ImVec2 previous) {
    // ImGui gives the central node whatever is left after subtracting
    // siblings along its path to the root. Only those splits need resizing.
    auto visitSides = [&](auto visit) {
        auto* child = ImGui::DockBuilderGetCentralNode(id);
        while (child && child->ParentNode) {
            auto* parent = child->ParentNode;
            auto* sibling = parent->ChildNodes[parent->ChildNodes[0] == child ? 1 : 0];
            const int axis = parent->SplitAxis;
            if (sibling && sibling->IsVisible && (axis == ImGuiAxis_X || axis == ImGuiAxis_Y))
                visit(axis, sibling->SizeRef[axis]);
            child = parent;
        }
    };
    ImVec2 reserved{}, separators{};
    visitSides([&](int axis, float span) {
        reserved[axis] += span;
        separators[axis] += ImGui::GetStyle().DockingSeparatorSize;
    });
    const ImVec2 minimum(240, 160);
    ImVec2 scale;
    for (int axis = 0; axis < 2; ++axis)
        scale[axis] = ui::DockSideScale(
            size[axis], previous[axis], reserved[axis], separators[axis], minimum[axis]);
    visitSides([&](int axis, float& span) { span *= scale[axis]; });
}

bool EditorApp::SetWorkspace(Workspace next) {
    if (next == m_workspace)
        return true;
    if ((next == Workspace::World && !m_world) || m_gameSession.Active() || m_pending.active ||
        m_interaction || m_gizmoDragging || m_mapPainting || m_brushPressed || m_transposeDrag ||
        m_vpBoxDragging || m_volumeBrushStage || m_volumeBrushDragging || m_dialogUp)
        return false;
    if (m_graphPose)
        StopPrefabAnimation();
    m_workspace = next;
    ++m_tcpScene; // Invalidate queued scene actions on both sides of the modal switch.
    if (next == Workspace::Animation || next == Workspace::Assets) {
        m_assetsFilter = next == Workspace::Animation ? 3 : 0;
        m_assetsExpandGltf.clear();
        m_assetSearch.Clear();
        if (next == Workspace::Animation)
            m_assetsDir = (std::filesystem::path(m_projectRoot) / "content").generic_string();
    }
    return true;
}

bool EditorApp::OpenWorkspaceAsset(const std::string& path) {
    const std::filesystem::path file(path);
    if (file.extension() == ".tourfx")
        return OpenParticleAsset(path);
    const bool graph = file.extension() == ".statemachine";
    const bool clip = ClassifyBrowserInspector(file) == BrowserInspectorKind::AnimationClip;
    if (graph && std::filesystem::path(m_stateGraph.Path()) != file && !m_stateGraph.Open(path)) {
        Log("Graph: " + m_stateGraph.Error());
        return false;
    }
    const auto previous = m_workspace;
    if (!SetWorkspace(graph ? Workspace::Graph : clip ? Workspace::Animation : Workspace::Assets))
        return false;
    if (previous == m_workspace && m_assetsSel != path)
        ++m_tcpScene;
    m_assetsSel = m_assetsAnchor = path;
    m_assetsSelSet = {path};
    return true;
}

void EditorApp::DrawAssetWorkspace() {
    // Keep scene dock positions intact. Asset mode owns a separate split
    // and never dispatches viewport hotkeys, picking or tool gestures.
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::GetIO().WantTextInput &&
        !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) &&
        !TaskWindowBlocking() && !(m_workspace == Workspace::Graph && m_stateGraph.Wiring())) {
        if (m_workspace == Workspace::Graph && m_stateGraph.Player())
            m_stateGraph.StopPreview();
        else if (m_world)
            SetWorkspace(Workspace::World);
        else if (m_workspace != Workspace::Assets)
            SetWorkspace(Workspace::Assets);
        else if (AllowWindowClose())
            RequestClose();
    }
    m_dockViewportVisible = m_dockViewportHovered = false;
    UpdateWindowTitle();
    const auto* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::SetNextWindowPos(vp->WorkPos);
    const float previewWidth =
        m_showPrefabWindow && m_prefabDocked ? AssetPreviewWidth(vp->WorkSize.x) : 0.f;
    ImGui::SetNextWindowSize({vp->WorkSize.x - previewWidth, vp->WorkSize.y});
    ImGui::Begin("##project_workspace",
                 nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    const auto tab = [&](const char* label, Workspace mode, bool dirty = false) {
        ui::PendingChange change(dirty);
        const auto text = change.label(label) + "###" + label;
        const auto* title = text.c_str();
        if (ImGui::Selectable(
                title,
                m_workspace == mode,
                0,
                {ImGui::CalcTextSize(title, nullptr, true).x + 24.f, ImGui::GetFrameHeight()}))
            SetWorkspace(mode);
        ImGui::SameLine();
    };
    tab("Project assets", Workspace::Assets);
    tab("Animation clips", Workspace::Animation, !m_cueEdits.empty());
    tab("State graph", Workspace::Graph, m_stateGraph.Dirty());
    tab("Particles", Workspace::Particles, m_effect.dirty);
    if (m_world) {
        if (ImGui::Button("Return to scene"))
            SetWorkspace(Workspace::World);
    } else if (ImGui::Button(m_startupTempTour.empty() ? "Empty scene" : "Resume scratch scene"))
        OpenScratchScene();
    ImGui::SameLine();
    if (ImGui::Button("Window"))
        ImGui::OpenPopup("##asset_window");
    if (ImGui::BeginPopup("##asset_window")) {
        DrawWindowPacing(*this,
                         m_swapchain ? m_swapchain->GetActivePresentMode() : GetPresentMode());
        ImGui::EndPopup();
    }
    ImGui::Separator();
    // A click in the document can open the stage after the column was laid
    // out. Submit it with its reserved space on the next frame.
    const bool showStage = m_workspace == Workspace::Particles && m_effect.lab.showStage;
    ImVec2 previewAnchor{}, previewArea{};
    if (m_workspace != Workspace::World) {
        const auto room = ImGui::GetContentRegionAvail();
        const float width = room.x;
        const float stageHeight = showStage && !m_panelWindows.separate("Particle Preview")
                                      ? AssetStageHeight(room.y)
                                      : 0.f;
        const auto gap = ImGui::GetStyle().ItemSpacing.y;
        const float libraryHeight = stageHeight ? room.y - stageHeight - gap : 0.f;
        ImGui::SetNextWindowSizeConstraints({std::min(width * .35f, 260.f), 0},
                                            {width * .6f, FLT_MAX});
        if (ImGui::BeginChild("##library",
                              {std::min(460.f, width * .33f), libraryHeight},
                              ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX)) {
            DrawAssetsPanel();
        }
        ImGui::EndChild();
        if (stageHeight) {
            previewAnchor = {ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + gap};
            previewArea = {ImGui::GetItemRectSize().x, stageHeight};
        }
        ImGui::SameLine();
        if (ImGui::BeginChild("##document", {0, 0}, ImGuiChildFlags_Borders)) {
            if (m_workspace == Workspace::Particles) {
                DrawEffectWorkspace();
            } else if (m_workspace == Workspace::Graph) {
                if (m_graphPose) {
                    if (ImGui::Button("Stop prefab preview"))
                        StopPrefabAnimation();
                } else if (const auto* clip = m_stateGraph.PreviewClip(); clip && m_prefab.world) {
                    if (ImGui::Button("Preview graph on prefab") &&
                        !StartPrefabAnimation(*clip, true))
                        m_prefab.error = "The prefab needs a skeleton to preview graph motion.";
                }
                m_stateGraph.DrawBody(&m_assetDb,
                                      m_assetsSel,
                                      m_assetGenericPath == m_assetsSel ? m_animationInspectClip
                                                                        : 0);
            } else if (m_assetsSel.empty()) {
                ImGui::SeparatorText(m_workspace == Workspace::Animation ? "Animation clips"
                                                                         : "Project assets");
                ImGui::TextWrapped("Choose an asset in the browser to inspect it. Double-click a "
                                   "state machine to edit the graph.");
                if (ImGui::Button("Import asset..."))
                    m_showImportWindow = true;
            } else {
                DrawInspector();
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();
    DrawPrefabWindow();
    if (showStage && m_workspace == Workspace::Particles && m_effect.lab.showStage)
        DrawParticleStage(previewAnchor, previewArea);
    if (m_requestedPanel == "Particle Preview")
        m_requestedPanel = {};
    if (m_placement.showGraph)
        DrawPlacementGraph();
    DrawVerbToast();
}

void EditorApp::ToggleBrush() {
    if (m_showWorldMapPanel && m_worldMapVisible) {
        const auto tool = MapChannels() ? m_ecotopes.mapState().tool : m_map.tool;
        m_mapCommand = tool == tour::worldmap::Tool::Sculpt ? tour::worldmap::Command::Navigate
                                                            : tour::worldmap::Command::Paint;
    } else
        ActivateTool(BrushActive() ? Tool::Select : m_lastBrush);
}

void EditorApp::BrushShortcuts() {
    const auto& io = ImGui::GetIO();
    if (m_tcpOwner || !m_world || m_workspace != Workspace::World || m_gameSession.Active() ||
        m_galleryWorld || (m_prefabDocked && m_showPrefabWindow && m_prefab.world) ||
        io.WantTextInput || io.KeyAlt || io.KeyCtrl || io.KeySuper ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        m_brushTap = false;
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false) && !m_mapPainting && !m_brushPressed &&
        !ImGui::IsMouseDown(0) &&
        (MapChannels() || SceneMapBrush() || (!m_worldMapVisible && BrushActive())))
        ImGui::OpenPopup("Quick brush");
    if (ImGui::IsKeyPressed(ImGuiKey_B, false))
        m_brushTap = true;
    if (ImGui::IsMouseDown(0) || ImGui::IsMouseClicked(0) || m_viewRadiusDrag.active ||
        m_mapRadiusDrag.active || m_mapPainting || m_brushPressed)
        m_brushTap = false;
    if (ImGui::IsKeyReleased(ImGuiKey_B) && std::exchange(m_brushTap, false))
        ToggleBrush();
}

void EditorApp::DrawUI(smvk::Extent2D targetExtent) {
    // Change the whole palette between frames, outside any transient style stack.
    if (m_palettePending) {
        ApplyEditorColors();
        m_palettePending = false;
    }
    m_particleLab.focused = false;
    m_particleStageWanted = false;
    // Release can arrive outside the panel or after it was docked/hidden.
    if (m_particleLab.pendingSave && !ImGui::IsMouseDown(0))
        SaveParticleRecovery();
    if (m_tcpOwner) {
        const auto* vp = ImGui::GetMainViewport();
        auto* dl = ImGui::GetForegroundDrawList();
        char message[128];
        std::snprintf(message,
                      sizeof(message),
                      "%s controls the editor    TCP #%llu    Esc to take control",
                      tcp::sessionName(m_tcpOwner).c_str(),
                      static_cast<unsigned long long>(m_tcpOwner));
        const auto size = ImGui::CalcTextSize(message);
        const ImVec2 p(vp->Pos.x + std::max(10.f, (vp->Size.x - size.x) * .5f),
                       vp->Pos.y + vp->Size.y - size.y - 14);
        dl->AddRectFilled(
            {p.x - 8, p.y - 5}, {p.x + size.x + 8, p.y + size.y + 5}, IM_COL32(23, 37, 48, 248), 5);
        dl->AddText(
            p, IsLightTheme() ? IM_COL32_WHITE : ImGui::GetColorU32(ImGuiCol_Text), message);
    }
    BrushShortcuts();
    ImGui::SetNextWindowSize({360, 0}, ImGuiCond_Always);
    if (ImGui::BeginPopup("Quick brush")) {
        const bool channels = MapChannels() || (!m_worldMapVisible && m_tool == Tool::Channels);
        const bool scatter = m_tool == Tool::Scatter;
        if (channels) {
            if (const auto* doc = m_ecotopes.document()) {
                auto& b = m_ecotopes.liveBrush();
                ImGui::SeparatorText("World Channels");
                brush::Value(
                    "Radius", b.radius, doc->pitch(), doc->maxBrushRadius(), "%.2f m", true);
                brush::Value("Flow", b.flow, .01f, 1.f);
                brush::Value("Hardness", b.hardness, 0.f, 1.f);
                brush::Value("Spacing", b.spacing, .05f, .9f);
                brush::DrawTipControls(b.tip, false, b.radius, true, false, b.hardness);
            }
        } else {
            auto& radius = scatter ? m_scatterBrushRadius : m_paintRadius;
            ImGui::SeparatorText(scatter ? "Scatter" : "Sculpt");
            brush::Value("Radius", radius, .5f, 256.f, "%.2f m", true);
            brush::Value("Strength",
                         scatter ? m_scatterBrushStrength : m_paintStrength,
                         .01f,
                         scatter ? 1.f : 64.f);
            brush::Value(
                "Spacing", scatter ? m_scatterBrushSpacing : m_paintStrokeSpacing, .05f, 2.f);
            brush::DrawTipControls(scatter ? m_scatterTip : m_terrainTip,
                                   !scatter && m_paintOp == 4,
                                   radius,
                                   !scatter,
                                   !scatter && m_paintOp < 2);
        }
        ImGui::EndPopup();
    }
    if (m_ecotopes.resizeWorld(m_landscape.directory,
                               m_terrainCopy.worker.valid() || m_terrainExchange.worker.valid() ||
                                   !m_landscape.before.empty(),
                               m_world ? &*m_world : nullptr) &&
        !StartTerrainCopy())
        Log("Unable to start a resized terrain copy.");
    (void)targetExtent;
    // The pinned Vulkan backend waits for the graphics queue on every dirty
    // font atlas upload. Pack the printable Latin label set together when the
    // font size or DPI changes. Other scripts still load on demand.
    if (auto* font = ImGui::GetFontBaked(); font && font->BakedId != m_labelFontId) {
        for (ImWchar c = 0x20; c <= 0xff; ++c)
            if (c < 0x7f || c >= 0xa0)
                font->FindGlyphNoFallback(c);
        m_labelFontId = font->BakedId;
    }
    if ((m_uiMode || m_workspace != Workspace::World) && ImGui::BeginMainMenuBar()) {
        DrawMenuBar();
        ImGui::EndMainMenuBar();
    }
    // A normal floating project configuration window must not be
    // nested in ImGui's main menu-bar window stack.
    DrawProjectExportWindow();
    DrawImportWindow();
    if (m_uiMode || m_workspace != Workspace::World)
        DrawGpuMemoryPanel();
    if (m_levelPanel || m_showLevelPages)
        DrawLevelPagesPanel();
    DrawWorkshop();
    if (m_workspace != Workspace::World) {
        DrawAssetWorkspace();
        return;
    }
    if (m_uiMode)
        DrawIntersectionToolsWindow();
    // Options is a large standalone settings window, not a dock tab.
    // Render settings retain their existing live-update/autosave behavior.
    if (m_uiMode && m_showRenderSettingsPanel) {
        ImGui::SetNextWindowSize(ImVec2(900.0f, 700.0f), ImGuiCond_FirstUseEver);
        m_panelWindows.prepare("Options", false);
        if (ImGui::Begin("Options", &m_showRenderSettingsPanel, ImGuiWindowFlags_NoDocking)) {
            if (ImGui::BeginTabBar("OptionsTabs")) {
                if (ImGui::BeginTabItem("Rendering")) {
                    ImGui::BeginChild("RenderingOptions", ImVec2(0, 0));
                    DrawRenderSettingsPanel();
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Workspace")) {
                    ImGui::SeparatorText("Grid and snapping");
                    attr::Check("Ground grid", &m_showGrid, "Show the viewport ground grid");
                    attr::Float("Grid cell",
                                &m_gridSize,
                                .05f,
                                .05f,
                                50.f,
                                "%.2f m",
                                "Shift-drag to move by this distance.");
                    int extent = int(m_gridExtent);
                    if (attr::Int("Grid half-extent",
                                  &extent,
                                  2,
                                  512,
                                  "Cells on either side of the origin."))
                        m_gridExtent = uint32_t(std::clamp(extent, 2, 512));
                    attr::Float("Rotate snap",
                                &m_snapRotateDeg,
                                1.f,
                                1.f,
                                90.f,
                                "%.1f deg",
                                "Shift-drag to rotate in steps.");
                    attr::Float("Scale snap",
                                &m_snapScaleStep,
                                .01f,
                                .01f,
                                1.f,
                                "%.2f",
                                "Shift-drag to scale in steps.");
                    ImGui::SeparatorText("Viewport guides");
                    attr::Float("Gizmo size",
                                &m_gizmoScale,
                                .001f,
                                .02f,
                                .3f,
                                "%.3f",
                                "Relative to the camera distance.");
                    attr::Check(
                        "Selection wire overlay", &m_wireOverlay, "Show selected mesh outlines");
                    attr::Check("Light gizmos", &m_showLightGizmos, "Show light icons");
                    attr::Check("Camera frustums", &m_showCameraGizmos, "Show camera frustums");
                    attr::Check("GI volume boxes", &m_showGiVolumeGizmos, "Show GI volume bounds");
                    attr::Check(
                        "Cubemap capture markers", &m_showCubemapGizmos, "Show cubemap markers");
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
    }
    m_renderScaleEdit.finishFrame(ImGui::GetTime(), m_renderQuality.renderScale);
    // Tool topbar: tabbed toolbar directly under the menu bar (hidden
    // with the panels via m_uiMode). Everything below keys off the
    // combined menu+toolbar offset (m_menuH), so panels, splitters and
    // the rendered viewport rects stay in lockstep. The dockspace
    // occupies the remaining space above the status strip; moving its
    // Viewport window changes the GPU render rectangle on the next frame.
    const ImVec2 mainPos = ImGui::GetMainViewport()->Pos;
    const auto display = ImGui::GetIO().DisplaySize;
    const auto workspace = ui::ArrangeWorkspace({mainPos.x, mainPos.y, display.x, display.y},
                                                ImGui::GetFrameHeight(),
                                                kEditorStatusH,
                                                m_uiMode);
    if (m_uiMode)
        DrawToolTabs(workspace.toolbar);
    const auto dock = workspace.dock;
    m_menuH = dock.y - mainPos.y;
    const ImVec2 dockSize(dock.w, std::max(1.0f, dock.h));
    // Del-key routing resets here: DrawPlacementGraph re-sets it when its
    // window hierarchy holds the keyboard focus (ModalDelete vs the
    // graph's own node/wire delete).
    m_imguiFocusInPlacementGraph = false;
    // Window title tracks the scene + dirty star (change-detected).
    UpdateWindowTitle();

    // A real ImGui dockspace replaces the old fixed-position columns.
    // Panels can be docked, tabbed, split and floated WITHIN the editor
    // window; ImGui saves the workspace to editor.imgui.ini. Platform
    // multi-viewports ARE enabled (editor_app.cpp) so undocked panels
    // become real OS windows; the Viewport stage supports that through
    // the offscreen image lane (see the Viewport window below) - the
    // editor's rendergraph still presents only the primary swapchain.
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowPos(ImVec2(dock.x, dock.y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(dockSize, ImGuiCond_Always);
    const ImGuiWindowFlags hostFlags =
        ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoBackground | (m_uiMode ? 0 : ImGuiWindowFlags_NoInputs);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const bool hostVisible = ImGui::Begin("##TourmalineDockHost", nullptr, hostFlags);
    if (hostVisible) {
        const ImGuiID dockId = ImGui::GetID("TourmalineDockspace");
        m_panelWindows.workspace(dockId);
        // Build once, only for a new user or an explicit reset.
        // Existing ImGui .ini nodes win over the compiled defaults.
        if (m_uiMode && (m_dockResetRequested || !ImGui::DockBuilderGetNode(dockId))) {
            ImGui::DockBuilderRemoveNode(dockId);
            ImGui::DockBuilderAddNode(
                dockId, ImGuiDockNodeFlags_DockSpace | ImGuiDockNodeFlags_PassthruCentralNode);
            ImGui::DockBuilderSetNodePos(dockId, ImVec2(dock.x, dock.y));
            ImGui::DockBuilderSetNodeSize(dockId, dockSize);
            ImGuiID center = dockId;
            const auto rails = ui::PanelWidths(dockSize.x);
            ImGuiID left =
                ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, rails.left, nullptr, &center);
            ImGuiID right =
                ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, rails.right, nullptr, &center);
            ImGuiID leftUpper =
                ImGui::DockBuilderSplitNode(left, ImGuiDir_Up, .51f, nullptr, &left);
            ImGuiID tools =
                ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, .38f, nullptr, &right);
            // Give the scene the full central stage. The map and console stay a tab away.
            ImGui::DockBuilderDockWindow("Viewport", center);
            ImGui::DockBuilderDockWindow("World Map", center);
            ImGui::DockBuilderDockWindow("Outliner", leftUpper);
            ImGui::DockBuilderDockWindow("Assets", left);
            ImGui::DockBuilderDockWindow("Console", left);
            ImGui::DockBuilderDockWindow("Overrides", left);
            ImGui::DockBuilderDockWindow("Inspector", right);
            ImGui::DockBuilderDockWindow("Material", right);
            ImGui::DockBuilderDockWindow("Reference", right);
            ImGui::DockBuilderDockWindow("Tool Settings", tools);
            ImGui::DockBuilderFinish(dockId);
            m_requestedPanel = "Viewport";
            m_dockResetRequested = false;
        }
        // Saved docks keep absolute pixel sizes. They become visible after
        // the first DockSpace submission, so also check the resolved layout
        // while restoring the workspace. Keep every tab and splitter.
        if (m_uiMode && dockSize.x > 0 && dockSize.y > 0) {
            const auto* center = ImGui::DockBuilderGetCentralNode(dockId);
            const bool shrinking = dockSize.x < m_lastDockSize.x || dockSize.y < m_lastDockSize.y;
            const bool constrained = center && (center->Size.x < 240 || center->Size.y < 160);
            if (shrinking || (constrained && !ImGui::IsMouseDown(ImGuiMouseButton_Left)))
                FitWorkspaceDocks(dockId, dockSize, m_lastDockSize);
            m_lastDockSize = dockSize;
        }
        // Never paint an opaque dockspace background over the swapchain
        // scene. Tool windows keep their normal opaque backgrounds.
        ImGui::PushStyleColor(ImGuiCol_DockingEmptyBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        // Submitting KeepAliveOnly while panels are hidden preserves
        // dock assignments, even if the user toggles fullscreen with I.
        ImGui::DockSpace(dockId,
                         ImVec2(0.0f, 0.0f),
                         m_uiMode ? ImGuiDockNodeFlags_PassthruCentralNode
                                  : ImGuiDockNodeFlags_KeepAliveOnly);
        ImGui::PopStyleColor();
        // When a right-edge dock is squeezed to an unusable strip,
        // close its tabs on release. The View menu can reopen them;
        // their dock assignments remain saved by ImGui.
        static bool rightDockWasMouseDown = false;
        const bool rightDockMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        if (m_uiMode && rightDockWasMouseDown && !rightDockMouseDown) {
            ImGuiWindow* inspector = ImGui::FindWindowByName("Inspector");
            ImGuiWindow* material = ImGui::FindWindowByName("Material");
            ImGuiWindow* reference = ImGui::FindWindowByName("Reference");
            ImGuiDockNode* rightDock = inspector && inspector->DockNode
                                           ? inspector->DockNode
                                           : (material ? material->DockNode : nullptr);
            if (rightDock && rightDock->IsLeafNode() && rightDock->Size.x > 0.0f &&
                rightDock->Size.x < 96.0f &&
                rightDock->Pos.x + rightDock->Size.x >=
                    mainPos.x + ImGui::GetIO().DisplaySize.x - 3.0f) {
                if (inspector && inspector->DockNode == rightDock)
                    m_showInspectorPanel = false;
                if (material && material->DockNode == rightDock)
                    m_showMaterialPanel = false;
                if (reference && reference->DockNode == rightDock)
                    m_showReferencePanel = false;
            }
        }
        rightDockWasMouseDown = rightDockMouseDown;
    }
    ImGui::End();
    ImGui::PopStyleVar();

    m_dockViewportHovered = false;
    // Drop mouse ownership at release, even if the pointer has left
    // the window. Mouse-down inside the canvas starts a captured orbit.
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        !ImGui::IsMouseDown(ImGuiMouseButton_Middle) && !ImGui::IsMouseDown(ImGuiMouseButton_Right))
        m_dockViewportDragCaptured = false;
    // A hidden dock tab must not retain the previous live-view capture.
    // DrawLiveViewStage may set this again only for a visible viewport.
    m_wysiwygLiveRectFresh = false;
    const bool galleryStage = m_galleryWorld && m_prefabDocked;
    if (galleryStage)
        m_prefabRectFresh = false;
    if (m_uiMode) {
        // Render the live scene as a normal ImGui image in BOTH docked
        // and detached windows. The old main-swapchain composite ran
        // before ImGui and was subsequently covered by dock-node/window
        // draw commands (visible in RenderDoc as a healthy scene draw
        // followed by an opaque UI draw). An image in the Viewport draw
        // list obeys normal dock/tab clipping and Z-order. Non-live modes
        // retain their legacy direct-to-swapchain rendering when docked.
        m_dockViewportVisible = false;
        m_dockStageDetached = false;
        if (m_showViewportPanel) {
            if (m_requestedPanel == "Viewport")
                ImGui::SetNextWindowFocus();
            ImGui::SetNextWindowBgAlpha(0.0f);
            ImGui::SetNextWindowSize(ImVec2(880, 620), ImGuiCond_FirstUseEver);
            m_panelWindows.prepare("Viewport");
            if (ImGui::Begin("Viewport",
                             &m_showViewportPanel,
                             ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                                 ImGuiWindowFlags_NoScrollWithMouse |
                                 ImGuiWindowFlags_NoCollapse)) {
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                if (galleryStage) {
                    // The gallery occupies the existing live view. Keep the
                    // workspace, docks and scene camera completely intact.
                    m_dockViewportDragCaptured = false;
                    DrawPrefabWindow();
                } else if (avail.x >= 8.0f && avail.y >= 8.0f) {
                    m_dockViewportRect = ViewportRect{pos.x, pos.y, avail.x, avail.y};
                    m_dockViewportVisible = true;
                    // The host viewport decides the lane: a window outside
                    // the main viewport presents through ImGui's own
                    // swapchain (RenderPlatformWindows), which the editor's
                    // rendergraph never touches.
                    m_stagePlatformId = ImGui::GetWindowViewport()->ID;
                    m_dockStageDetached = m_stagePlatformId != ImGui::GetMainViewport()->ID;
                    const ImVec2 mouse = ImGui::GetMousePos();
                    m_dockViewportHovered = ImGui::IsWindowHovered() && mouse.x >= pos.x &&
                                            mouse.x < pos.x + avail.x && mouse.y >= pos.y &&
                                            mouse.y < pos.y + avail.y;
                    if (m_dockViewportHovered && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                                                  ImGui::IsMouseClicked(ImGuiMouseButton_Middle) ||
                                                  ImGui::IsMouseClicked(ImGuiMouseButton_Right)))
                        m_dockViewportDragCaptured = true;
                    // The inline target is rendered before this UI pass. Sample
                    // it inside the Viewport window rather than compositing
                    // behind the dockspace, where opaque ImGui draw calls
                    // can hide it. Both lanes share descriptor lifetime.
                    const int liveVp = LiveViewViewport();
                    const bool live = liveVp >= 0;
                    // The legacy preview is rendered in primary-window pixel
                    // coordinates. Subrect UVs sample that exact area inside
                    // the docked Viewport's normal draw list, with clipping and
                    // Z-order identical to the live image lane.
                    const auto drawLegacy = [&]() {
                        const ImTextureID oldTex = LegacyStageTexture();
                        if (oldTex == 0 || m_legacyStageExtent.width == 0 ||
                            m_legacyStageExtent.height == 0)
                            return;
                        const ImVec2 origin = StageHost()->Pos;
                        const float tw = float(m_legacyStageExtent.width);
                        const float th = float(m_legacyStageExtent.height);
                        for (int vp = 0; vp < ViewportCount(); ++vp) {
                            if (vp == liveVp)
                                continue;
                            const ViewportRect& r = m_viewports[vp].rect;
                            if (r.w < 8.0f || r.h < 8.0f || r.x < 0.0f || r.y < 0.0f ||
                                r.x + r.w > tw || r.y + r.h > th)
                                continue;
                            ImGui::SetCursorScreenPos(ImVec2(origin.x + r.x, origin.y + r.y));
                            ImGui::Image(oldTex,
                                         ImVec2(r.w, r.h),
                                         ImVec2(r.x / tw, r.y / th),
                                         ImVec2((r.x + r.w) / tw, (r.y + r.h) / th));
                        }
                    };
                    const ImTextureID tex = live ? WysiwygStageTexture() : ImTextureID(0);
                    if (tex != 0) {
                        // Reserve the FULL canvas first (the rect capture
                        // above and the hover/drag math key on the whole
                        // window content), then draw the image at the
                        // stage sub-rect.
                        ImGui::Dummy(avail);
                        // Match picking and the live renderer in host-local
                        // coordinates. Only the ImGui draw uses desktop pixels.
                        const auto& local = m_viewports[liveVp].rect;
                        const auto origin = StageHost()->Pos;
                        const ViewportRect stage{
                            origin.x + local.x, origin.y + local.y, local.w, local.h};
                        if (stage.w >= 8.0f && stage.h >= 8.0f) {
                            ImGui::SetCursorScreenPos(ImVec2(stage.x, stage.y));
                            ImGui::Image(tex, ImVec2(stage.w, stage.h));
                        }
                        drawLegacy(); // other non-live viewports in multi-view layouts
                    } else {
                        ImGui::Dummy(avail);
                        drawLegacy();
                        if (live) {
                            ImGui::SetCursorScreenPos({pos.x, pos.y + avail.y * .5f});
                            ImGui::TextDisabled("Live render unavailable");
                        }
                    }
                    for (int i = 0; i < ViewportCount(); ++i) {
                        auto r = m_viewports[i].rect;
                        r.x += StageHost()->Pos.x;
                        r.y += StageHost()->Pos.y;
                        if (DrawCameraCompass(
                                orientation::Target::Scene, i, {r.x, r.y}, {r.w, r.h})) {
                            m_dockViewportHovered = false;
                            m_dockViewportDragCaptured = false;
                        }
                    }
                }
            }
            ImGui::End();
            if (galleryStage && !m_showViewportPanel)
                m_prefabRequestClose = true;
        }

        // Previously nested tabs are now first-class dock windows:
        // users can move EACH panel to a side, float it, or tab it
        // with the viewport / another tool. The TinyBVH reference
        // render rides the same pattern (dock it beside
        // Render/Material or tab it with them).
        m_worldMapVisible = false;
        m_mapReadout.clear();
        m_mapSceneFocused = false;
        if (m_showWorldMapPanel) {
            if (m_focusWorldMap || m_requestedPanel == "World Map")
                ImGui::SetNextWindowFocus();
            m_focusWorldMap = false;
            m_panelWindows.prepare("World Map");
            m_worldMapVisible =
                ImGui::Begin("World Map", &m_showWorldMapPanel, ImGuiWindowFlags_NoScrollWithMouse);
            if (m_worldMapVisible)
                DrawWorldMapPanel();
            ImGui::End();
        }
        if (!m_worldMapVisible || !m_showWorldMapPanel) {
            m_mapCommand = tour::worldmap::Command::None;
            FinishMapStroke();
            m_ecotopes.deactivate();
        }
        // Register dockable panels in a single place. Panel lifetime and
        // ImGui Begin/End ownership are managed by PanelRegistry.
        // NOTE (#155 merge): "Render Settings" is NOT a registry panel -
        // it lives in the standalone NoDocking "Options" window above
        // (the EVSM consolidation); the branch's registry entry for it
        // is dropped here. The World Map panel (#153) keeps its own
        // Begin/End block above until it migrates to the registry.
        EditorActions uiActions{
            [this](const EditCmd& cmd) { Do(cmd); },
            [this](EditVerb verb, uint32_t node, const glm::mat4& before, bool activated) {
                return TrackDrag(verb, node, before, activated);
            },
            [this]() { FinishDrag(); }};
        EditorContext uiContext{m_selected, uiActions};
        // A saved layout from before Tool Settings has no dock ID for it.
        // Add one tab to the inspector without resetting any existing panels.
        if (m_showToolSettingsPanel && !ImGui::FindWindowByName("Tool Settings") &&
            !ImGui::FindWindowSettingsByID(ImHashStr("Tool Settings"))) {
            if (auto* inspector = ImGui::FindWindowSettingsByID(ImHashStr("Inspector"));
                inspector && inspector->DockId)
                ImGui::DockBuilderDockWindow("Tool Settings", inspector->DockId);
        }
        const bool brushInspector =
            m_worldMapVisible ? MapChannels() || SceneMapBrush() : BrushActive();
        PanelRegistry::DrawAll(
            uiContext,
            {
                {"Outliner",
                 m_showOutlinerPanel,
                 [this](EditorContext&) { DrawOutliner(); },
                 [this] {
                     ImGui::MenuItem("Show Non-DAG", nullptr, &m_showNonDag);
                     ImGui::SetItemTooltip("Show image, material and editor camera rows.");
                 },
                 [this] {
                     ImGui::InputTextWithHint(
                         "##filter", "Search...", m_filterBuf, sizeof(m_filterBuf));
                 }},
                {"Reference",
                 m_showReferencePanel,
                 [this](EditorContext&) { DrawReferencePanel(); }},
                {"Assets", m_showAssetsPanel, [this](EditorContext&) { DrawAssetsPanel(); }},
                {"Console", m_showConsolePanel, [this](EditorContext&) { DrawConsolePanel(); }},
                {"Overrides",
                 m_showOverridesPanel,
                 [this](EditorContext&) { DrawOverridesPanel(); }},
                {"Inspector",
                 m_showInspectorPanel,
                 [this, brushInspector](EditorContext&) {
                     if (brushInspector)
                         DrawBrushSettings();
                     else
                         DrawInspector();
                 }},
                {"Material", m_showMaterialPanel, [this](EditorContext&) { DrawMaterialEditor(); }},
                {"Tool Settings",
                 m_showToolSettingsPanel,
                 [this](EditorContext&) { DrawToolSettings(); }},
            },
            m_requestedPanel,
            &m_panelWindows,
            [&](std::string_view title) {
                // An explicit detach or dock must still reach prepare() and Begin()
                // when the World Map routes brush controls to the Inspector.
                if (title == "Tool Settings" && brushInspector &&
                    !m_panelWindows.explicitlyPlaced(title.data()))
                    return false;
                const bool left = title == "Assets" || title == "Console" || title == "Outliner" ||
                                  title == "Overrides";
                const bool show = left ? m_showLeftSide : m_showRightSide;
                // Docking forgets the selected tab when the last window in
                // a leaf stops submitting. Keep the choice in that window's
                // own ImGui context. Explicit panel requests take priority.
                if (auto* w = ImGui::FindWindowByName(title.data())) {
                    if (w->Viewport && w->Viewport != ImGui::GetMainViewport())
                        return true;
                    const ImGuiID restore = ImHashStr("##restore_selected", 0, w->ID);
                    if (!show && w->WasActive)
                        w->StateStorage.SetBool(restore, w->DockTabIsVisible);
                    if (show && w->StateStorage.GetBool(restore)) {
                        // Wait for docking to register every returning tab.
                        // Earlier selections are overwritten by the last tab.
                        if (m_requestedPanel.empty() && !w->WasActive)
                            return true;
                        if (m_requestedPanel.empty() && w->DockNode && w->DockNode->TabBar)
                            if (auto* tab = ImGui::TabBarFindTabByID(w->DockNode->TabBar, w->TabId))
                                ImGui::TabBarQueueFocus(w->DockNode->TabBar, tab);
                        w->StateStorage.SetBool(restore, false);
                    }
                }
                return show;
            });
        m_requestedPanel = {};
        if (m_focusPrefabTools) {
            m_focusPrefabTools = false;
            for (const auto& panel : WorkspacePanels()) {
                const std::string_view key = panel.key;
                if (key == "outliner" || key == "inspector" || key == "viewport")
                    SetPanelOpen(panel, true);
            }
            m_requestedPanel = "Viewport";
        }

        DrawStatusBar(workspace.status); // pinned editor chrome, never docked
    } else {
        // With the workspace hidden no Viewport window submits the inline image.
        // Legacy helper views are already in the swapchain in this mode.
        const int live = LiveViewViewport();
        if (live >= 0) {
            if (const auto tex = WysiwygStageTexture()) {
                const auto& r = m_viewports[live].rect;
                const auto o = ImGui::GetMainViewport()->Pos;
                ImGui::GetBackgroundDrawList()->AddImage(
                    tex, {o.x + r.x, o.y + r.y}, {o.x + r.x + r.w, o.y + r.y + r.h});
            }
        }
    }

    if (m_uiMode && m_showComponentTable)
        DrawComponentTable();
    if (!galleryStage)
        DrawInsetTag();
    DrawWorldNotesPanel();
    if (!galleryStage) {
        DrawViewportChrome(); // borders, camera chips, box-select rect
        DrawLiveViewStage();
    }
    DrawVerbToast();
    if (!m_uiMode) {
        m_prefabRectFresh = false;
        DrawSelectionRadial();
        DrawCommandPalette();
        return;
    }
#if defined(DS_DEBUG_VIZ)
    if (m_lightReport.open)
        DrawLightingReport();
#endif
    if (m_rayPanel)
        DrawRayInspection();
    DrawCookWindow();      // floating cook/bake tools (View menu)
    DrawSelectionRadial(); // Q radial: Mesh/Face/Vertex highlight modes
    DrawReferencesPanel(); // Maya-style reference list (View menu)
    DrawPrefabOverrides();
    if (!galleryStage)
        DrawPrefabWindow(); // separate .tour World + source editor
    DrawMaterialPreview();  // live primitive material preview
    DrawPathsPanel();       // consolidated file/path view (File menu)
    DrawGiVizWindow();      // GI-authoring legend + probe overlay controls
    // The WYSIWYG view is part of the dockable Viewport window.
    if (m_placement.showGraph)
        DrawPlacementGraph();
    if (m_showParticleSourcePanel)
        DrawParticleSourcePanel();
    if (m_particleLab.showStage)
        DrawParticleStage();
    // Frame-time histogram (View menu only): a SEPARATE bottom strip —
    // full-width horizontal bucket graph pinned to the bottom of the
    // screen, drawn last so it sits on top of the panels/docks. Zero cost
    // while disabled: one flag check.
    if (tour::profiler::FrameHistogramEnabled())
        tour::profiler::DrawFrameHistogramUi();
    DrawCommandPalette();
}

const char* EditorApp::CommandUnavailable(PaletteAction action) {
    const bool busy = m_cookRunning || m_bakeRunning;
    auto scene = [&]() -> const char* {
        if (busy)
            return "Wait for the current build to finish";
        return m_world ? nullptr : "Open a scene first";
    };
    switch (action) {
    case PaletteAction::Undo:
        if (ChannelHistory()) {
            const auto* d = m_ecotopes.document();
            return d && d->canUndo() ? nullptr : "No channel stroke to undo";
        }
        if (m_tool == Tool::Scatter)
            return nullptr;
        return UndoLabel().empty() ? "No scene edits to undo" : nullptr;
    case PaletteAction::Redo:
        if (ChannelHistory()) {
            const auto* d = m_ecotopes.document();
            return d && d->canRedo() ? nullptr : "No channel stroke to redo";
        }
        if (m_tool == Tool::Scatter)
            return nullptr;
        return RedoLabel().empty() ? "No scene edits to redo" : nullptr;
    case PaletteAction::OpenProject:
    case PaletteAction::OpenScene:
        return busy ? "Wait for the current build to finish" : nullptr;
    case PaletteAction::ImportAsset:
    case PaletteAction::ExportProject:
        if (busy)
            return "Wait for the current build to finish";
        return m_projectRoot.empty() ? "Open a project first" : nullptr;
    case PaletteAction::Save:
        if (ChannelHistory())
            return m_ecotopes.document() && !m_ecotopes.document()->drawing()
                       ? nullptr
                       : "No source ready to save";
        return scene();
    case PaletteAction::NewVolume:
    case PaletteAction::NewProbe:
    case PaletteAction::CreateLocator:
    case PaletteAction::CreatePointLight:
    case PaletteAction::CreateSpotLight:
    case PaletteAction::CreateCamera:
    case PaletteAction::CreateTerrain:
    case PaletteAction::CreateSpatialVolume:
    case PaletteAction::DrawSpatialVolumeBox:
    case PaletteAction::ToggleScatterBrush:
    case PaletteAction::ToggleScatterErase:
    case PaletteAction::OpenPlacementGraph:
    case PaletteAction::OpenParticleSources:
        return scene();
    case PaletteAction::Brush:
    case PaletteAction::ToggleTerrainBrush:
    case PaletteAction::TerrainRaise:
    case PaletteAction::TerrainLower:
    case PaletteAction::TerrainFlatten:
    case PaletteAction::TerrainSmooth:
    case PaletteAction::TerrainRake:
        if (auto* why = scene())
            return why;
        if (action == PaletteAction::Brush || m_landscape.loaded() || m_tool == Tool::Sculpt)
            return nullptr;
        return TerrainGroupOf(m_selected) == UINT32_MAX ? "Select terrain in the outliner"
                                                        : nullptr;
    case PaletteAction::EditSelectedPrefab:
        if (auto* why = scene())
            return why;
        if (m_prefab.dirty)
            return "Save or revert prefab edits first";
        return ui::LowerAscii(std::filesystem::path(m_assetsSel).extension().string()) == ".tour"
                   ? nullptr
                   : "Select a .tour file in Assets";
    case PaletteAction::FrameSelection:
        return m_world && (m_selected != UINT32_MAX || m_worldSelected) ? nullptr
                                                                        : "Select a scene object";
    case PaletteAction::DeleteSelection:
    case PaletteAction::DuplicateSelection:
        if (auto* why = scene())
            return why;
        return m_selected != UINT32_MAX || !m_selection.empty() ? nullptr : "Select a scene object";
    case PaletteAction::BakeGi:
        if (auto* why = scene())
            return why;
        return SceneEmpty() ? "Add scene content before baking" : nullptr;
    case PaletteAction::Transpose:
        return m_transposeDrag ? "Finish the drag first" : nullptr;
    default:
        return nullptr;
    }
}

void EditorApp::DrawCommandPalette() {
    const bool blocked = TaskWindowBlocking() || m_selRadialOpen ||
                         ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    if (!m_commandPaletteOpen && !blocked && m_commandPaletteRequest) {
        m_commandPaletteOpen = true;
        m_commandPaletteFilter[0] = '\0';
        m_commandPaletteLastFilter.clear();
        m_commandPaletteSelected = -1;
        ImGui::OpenPopup("Command Palette");
    }
    // A menu may close after submitting its selection. Block background requests
    // while a modal owns focus, including progress and save confirmations.
    m_commandPaletteRequest = false;
    if (!m_commandPaletteOpen)
        return;

    const auto* host = ImGui::GetMainViewport();
    ImGui::SetNextWindowViewport(host->ID);
    ImGui::SetNextWindowPos(host->GetCenter(), ImGuiCond_Always, {.5f, .5f});
    ImGui::SetNextWindowSize({std::clamp(host->Size.x - 32.f, 180.f, 680.f),
                              std::clamp(host->Size.y - 48.f, 180.f, 516.f)});
    if (!ImGui::BeginPopupModal("Command Palette",
                                &m_commandPaletteOpen,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize |
                                    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
                                    ImGuiWindowFlags_NoScrollbar)) {
        m_commandPaletteOpen = false;
        return;
    }
    const bool first = ImGui::IsWindowAppearing();
    if (first || (!ImGui::IsAnyItemActive() && !ImGui::IsMouseDown(0)))
        ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##command_palette_filter",
                             "Find a command by name, tool, or shortcut...",
                             m_commandPaletteFilter,
                             sizeof(m_commandPaletteFilter));
    const bool changed = first || m_commandPaletteLastFilter != m_commandPaletteFilter;
    if (changed)
        m_commandPaletteLastFilter = m_commandPaletteFilter;
    auto matches = ui::SearchCommands(m_commandPaletteFilter, m_recentCommands);
    for (auto& match : matches)
        match.unavailable = CommandUnavailable(match.command->action);
    int& selected = m_commandPaletteSelected;
    bool reveal = changed;
    if (changed || selected < 0 || selected >= int(matches.size()) || matches[selected].unavailable)
        selected = ui::StepCommand(matches, -1, 1);
    const int direction =
        int(ImGui::IsKeyPressed(ImGuiKey_DownArrow)) - int(ImGui::IsKeyPressed(ImGuiKey_UpArrow));
    if (direction && selected >= 0) {
        selected = ui::StepCommand(matches, selected, direction);
        reveal = true;
    }

    const float line = ImGui::GetTextLineHeight();
    const float row = line * 2 + 11.f;
    const float listHeight =
        std::max(1.f, ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing() - 3);
    int run = -1;
    ImGui::BeginChild("##command_palette_results", {0, listHeight}, ImGuiChildFlags_Borders);
    if (matches.empty())
        ImGui::TextDisabled("No matches. Try a panel name or a shortcut.");
    if (changed)
        ImGui::SetScrollY(0);
    for (int i = 0; i < int(matches.size()); ++i) {
        auto& item = matches[i];
        const auto& cmd = *item.command;
        ImGui::PushID(int(cmd.action));
        ImGui::BeginDisabled(item.unavailable != nullptr);
        if (ImGui::Selectable(
                "##command", i == selected, ImGuiSelectableFlags_NoAutoClosePopups, {0, row}))
            run = i;
        if (i == selected && reveal && !ImGui::IsItemVisible())
            ImGui::SetScrollHereY(.5f);
        const auto lo = ImGui::GetItemRectMin();
        const auto hi = ImGui::GetItemRectMax();
        auto* dl = ImGui::GetWindowDrawList();
        if (i == selected)
            dl->AddRectFilled(lo, {lo.x + 3, hi.y}, ImGui::GetColorU32(ImGuiCol_CheckMark));
        const bool recent =
            m_commandPaletteLastFilter.empty() &&
            std::find(m_recentCommands.begin(), m_recentCommands.end(), cmd.action) !=
                m_recentCommands.end();
        const char* badge = recent ? "Recent" : cmd.shortcut[0] ? cmd.shortcut : cmd.category;
        const float badgeX = hi.x - ImGui::CalcTextSize(badge).x - 10;
        const bool wide = hi.x - lo.x >= 335;
        if (wide)
            dl->AddText({badgeX, lo.y + 6}, ImGui::GetColorU32(ImGuiCol_TextDisabled), badge);
        dl->PushClipRect(lo, {wide ? badgeX - 6 : hi.x, hi.y}, true);
        dl->AddText({lo.x + 10, lo.y + 5}, ImGui::GetColorU32(ImGuiCol_Text), cmd.name);
        dl->PopClipRect();
        dl->AddText({lo.x + 10, lo.y + 6 + line},
                    ImGui::GetColorU32(ImGuiCol_TextDisabled),
                    item.unavailable ? item.unavailable : cmd.detail);
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (ImGui::GetContentRegionAvail().x > 390)
        ImGui::TextDisabled("%d %s     Up / Down    Select      Enter    Run      Esc    Close",
                            int(matches.size()),
                            matches.size() == 1 ? "match" : "matches");
    else
        ImGui::TextDisabled("Enter runs    Esc closes");
    const bool cancel = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || TaskWindowBlocking();
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        run = selected;
    if (cancel || run >= 0) {
        m_commandPaletteOpen = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    if (!cancel && run >= 0 && !matches[run].unavailable) {
        const auto action = matches[run].command->action;
        std::erase(m_recentCommands, action);
        m_recentCommands.insert(m_recentCommands.begin(), action);
        if (m_recentCommands.size() > 6)
            m_recentCommands.pop_back();
        RunCommandPaletteAction(action);
    }
}

PaletteAction EditorApp::NextSelectionAction() const {
    return m_selMode == SelMode::Mesh   ? PaletteAction::SelectFace
           : m_selMode == SelMode::Face ? PaletteAction::SelectVertex
                                        : PaletteAction::SelectMesh;
}

void EditorApp::RunCommandPaletteAction(PaletteAction action) {
    if (CommandUnavailable(action))
        return;
    auto show = [&](std::string_view key) {
        for (const auto& panel : WorkspacePanels())
            if (panel.key == key) {
                SetPanelOpen(panel, true);
                return;
            }
    };
    switch (action) {
    case PaletteAction::Save:
        ModalSave();
        break;
    case PaletteAction::Undo:
        ModalUndo();
        break;
    case PaletteAction::Redo:
        ModalRedo();
        break;
    case PaletteAction::OpenScene: {
        std::string path;
        if (NativeOpenFile(path) && !path.empty())
            OpenAnySceneFile(path);
        break;
    }
    case PaletteAction::OpenProject: {
        std::string path;
        if (NativePickFolder(path) && !path.empty())
            NewProjectOrOpen(path);
        break;
    }
    case PaletteAction::ImportAsset:
        m_showImportWindow = true;
        break;
    case PaletteAction::DeleteSelection:
        ModalDelete();
        break;
    case PaletteAction::DuplicateSelection:
        ModalDuplicate();
        break;
    case PaletteAction::TogglePanels:
        ModalUiToggle();
        break;
    case PaletteAction::ResetWorkspace:
        ResetWorkspace();
        break;
    case PaletteAction::FrameSelection:
        FrameSelection();
        break;
    case PaletteAction::FrameAll:
        FrameAll();
        break;
    case PaletteAction::SelectMesh:
        ActivateTool(Tool::Select);
        m_selMode = SelMode::Mesh;
        ClearSubSelection();
        break;
    case PaletteAction::SelectFace:
        ActivateTool(Tool::Select);
        m_selMode = SelMode::Face;
        ClearSubSelection();
        break;
    case PaletteAction::SelectVertex:
        ActivateTool(Tool::Select);
        m_selMode = SelMode::Vertex;
        ClearSubSelection();
        break;
    case PaletteAction::GizmoMove:
        ChooseTransform(GizmoMode::Translate);
        break;
    case PaletteAction::GizmoRotate:
        ChooseTransform(GizmoMode::Rotate);
        break;
    case PaletteAction::GizmoScale:
        ChooseTransform(GizmoMode::Scale);
        break;
    case PaletteAction::ModeLayout:
        SetMode(EditorMode::Layout);
        break;
    case PaletteAction::ModeLighting:
        SetMode(EditorMode::Lighting);
        break;
    case PaletteAction::ViewLit:
        ModalViewLit();
        break;
    case PaletteAction::ViewMatCap:
        ModalViewMatCap();
        break;
    case PaletteAction::ViewUnlit:
        ModalViewUnlit();
        break;
    case PaletteAction::Brush:
        ToggleBrush();
        break;
    case PaletteAction::ToggleTerrainBrush:
        ActivateTool(m_tool == Tool::Sculpt ? Tool::Select : Tool::Sculpt);
        break;
    case PaletteAction::ToggleScatterBrush:
        ActivateTool(m_tool == Tool::Scatter ? Tool::Select : Tool::Scatter);
        break;
    case PaletteAction::ToggleScatterErase:
        m_eraseScatter = !m_eraseScatter;
        ActivateTool(Tool::Scatter);
        break;
    case PaletteAction::TerrainRaise:
    case PaletteAction::TerrainLower:
    case PaletteAction::TerrainFlatten:
    case PaletteAction::TerrainSmooth:
    case PaletteAction::TerrainRake:
        m_paintOp = int(action) - int(PaletteAction::TerrainRaise);
        ActivateTool(Tool::Sculpt);
        break;
    case PaletteAction::OpenPlacementGraph:
        if (!m_placement.current()) {
            m_placement.pushUndo();
            m_placement.addGraph("");
            MarkPlacementDirty();
        }
        m_placement.showGraph = true;
        break;
    case PaletteAction::OpenParticleSources:
        if (m_workspace == Workspace::World && m_world)
            m_showParticleSourcePanel = true;
        else
            SetWorkspace(Workspace::Particles);
        break;
    case PaletteAction::EditSelectedPrefab:
        RequestOpenPrefab(m_assetsSel);
        break;
    case PaletteAction::CreateLocator:
        DraftCreateLocator();
        break;
    case PaletteAction::CreatePointLight:
        DraftCreateLight(false);
        break;
    case PaletteAction::CreateSpotLight:
        DraftCreateLight(true);
        break;
    case PaletteAction::CreateCamera:
        DraftCreateCamera();
        break;
    case PaletteAction::CreateTerrain:
        std::snprintf(
            m_terrainNameBuf, sizeof(m_terrainNameBuf), "%s", UniqueTerrainName().c_str());
        m_terrainMat = UINT32_MAX;
        m_showTerrainDialog = true;
        break;
    case PaletteAction::CreateSpatialVolume:
        DraftCreateSpatialVolume();
        break;
    case PaletteAction::DrawSpatialVolumeBox:
        ActivateTool(m_tool == Tool::Volume ? Tool::Select : Tool::Volume);
        break;
    case PaletteAction::ShowInspector:
        show("inspector");
        break;
    case PaletteAction::ShowViewport:
        show("viewport");
        break;
    case PaletteAction::PaintWorldChannels:
        if (m_worldMapVisible)
            SelectMapSource(true);
        else
            ActivateTool(Tool::Channels);
        break;
    case PaletteAction::ShowWorldMap:
        show("map");
        break;
    case PaletteAction::ShowOutliner:
        show("outliner");
        break;
    case PaletteAction::ShowAssets:
        show("assets");
        break;
    case PaletteAction::ShowMaterial:
        show("material");
        break;
    case PaletteAction::ShowReferences:
        show("reference");
        break;
    case PaletteAction::ShowOverrides:
        show("overrides");
        break;
    case PaletteAction::ShowConsole:
        show("console");
        break;
    case PaletteAction::ShowTools:
        show("tools");
        break;
    case PaletteAction::ExportProject:
        ModalExportProject();
        break;
    case PaletteAction::OpenCook:
        m_showCookWindow = true;
        break;
    case PaletteAction::OpenState:
        SetWorkspace(Workspace::Graph);
        break;
    case PaletteAction::OpenPaths:
        m_showPathsPanel = true;
        break;
    case PaletteAction::OpenPrefab:
        m_showPrefabWindow = true;
        break;
    case PaletteAction::OpenReferenceEditor:
        m_showReferencesPanel = true;
        break;
    case PaletteAction::Spreadsheet:
        m_showComponentTable = true;
        break;
    case PaletteAction::PreviewMaterial:
        m_showMaterialPreview = true;
        break;
    case PaletteAction::ShowGi:
        m_showGiVizWindow = true;
        break;
    case PaletteAction::ViewportLayout:
        show("viewport");
        ModalVpLayoutToggle();
        break;
    case PaletteAction::ToggleGrid:
        m_showGrid = !m_showGrid;
        break;
    case PaletteAction::ToggleWire:
        m_wireOverlay = !m_wireOverlay;
        break;
    case PaletteAction::ClearSelection:
        ClearSelection();
        break;
    case PaletteAction::Transpose:
        ActivateTool(m_tool == Tool::Transpose ? Tool::Select : Tool::Transpose);
        break;
    case PaletteAction::NewVolume:
        DraftCreateGiVolume();
        break;
    case PaletteAction::NewProbe:
        DraftCreateCubemap();
        break;
    case PaletteAction::Count:
        break;
    case PaletteAction::OpenOptions:
        m_showRenderSettingsPanel = true;
        break;
    case PaletteAction::BakeGi:
        BakeGI();
        break;
    }
}

// ---- Maya-like bottom status strip (process progress) --------------
// Always visible in UI mode: left = what is happening (task stage,
// sticky result, else Ready), right = determinate progress while a
// task reports fractions, else a reopen button for backgrounded
// tasks. Derived per frame from live state — no stored message.
// ---- THE VERB TOAST (the command feedback over the view panels' rect)
// The verb's friendly name — minimal (the action's word, not a dialog).
void EditorApp::DrawVerbToast() {
    if (m_verbToastAge < 0.0f)
        return;
    // ~1.6s lifetime, the last 0.4s fades out.
    constexpr float kToastLife = 1.6f;
    m_verbToastAge += ImGui::GetIO().DeltaTime;
    if (m_verbToastAge >= kToastLife) {
        m_verbToastAge = -1.0f;
        return;
    }
    const float alpha =
        m_verbToastAge < kToastLife - 0.4f ? 1.0f : (kToastLife - m_verbToastAge) / 0.4f;
    // The chip: centered over the ACTIVE viewport's rect, near the top
    // (above the content, below the chrome).
    const ViewportRect& vp = m_viewports[m_activeVp].rect;
    ImDrawList* dl = ImGui::GetForegroundDrawList(StageHost());
    const ImVec2 ts = ImGui::CalcTextSize(m_verbToast.c_str());
    const ImVec2 origin = StageHost()->Pos;
    const ImVec2 c(origin.x + vp.x + vp.w * 0.5f, origin.y + vp.y + 26.0f);
    const ImVec2 bmin(c.x - ts.x * 0.5f - 10.0f, c.y - 4.0f);
    const ImVec2 bmax(c.x + ts.x * 0.5f + 10.0f, c.y + ts.y + 4.0f);
    dl->AddRectFilled(bmin, bmax, IM_COL32(18, 22, 30, int(200 * alpha)), 5.0f);
    dl->AddRect(bmin, bmax, IM_COL32(120, 200, 255, int(120 * alpha)), 5.0f);
    dl->AddText(ImVec2(bmin.x + 10.0f, bmin.y + 3.0f),
                IM_COL32(220, 235, 255, int(235 * alpha)),
                m_verbToast.c_str());
}

void EditorApp::DrawStatusBar(ui::Rect bar) {
    // The bar's own padding: the theme's 10px WindowPadding plus a
    // 24px strip clipped the text into the window's bottom edge (the
    // "collides with the bottom" report) — a tight (6,3) padding and
    // one line of breathing room (kEditorStatusH 28) keeps the text
    // off the edges.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 3.0f));
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowPos(ImVec2(bar.x, bar.y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(bar.w, bar.h), ImGuiCond_Always);
    if (!ImGui::Begin("##statusbar",
                      nullptr,
                      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar |
                          ImGuiWindowFlags_NoScrollbar)) {
        ImGui::End();
        ImGui::PopStyleVar();
        return;
    }
    const bool running = m_cookRunning || m_bakeRunning;
    const bool map = m_showWorldMapPanel && m_worldMapVisible;
    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark),
                       "%s",
                       map             ? (MapChannels() ? "CHANNELS" : "MAP")
                       : BrushActive() ? "BRUSH"
                                       : EditorModeName(m_mode));
    if (m_input.pen().inProximity && BrushActive()) {
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::TextDisabled("Pen %.0f%%", 100.0f * m_input.pen().pressure());
    }
    ImGui::SameLine(0.0f, 12.0f);
    // Reserve a right-side task/progress lane before drawing status text.
    // Long errors are clipped with a tooltip rather than pushing
    // interactive controls beyond the status bar window.
    const bool hasTask = m_taskWindow.wantOpen;
    const bool activeTask = running || m_dccPublishRunning;
    const float available = ImGui::GetContentRegionAvail().x;
    const float laneW = activeTask ? std::min(250.0f, std::max(90.0f, available * 0.45f))
                                   : (hasTask ? std::min(54.0f, available * 0.25f) : 0.0f);
    std::string status = activeTask
                             ? (!m_taskWindow.stage.empty() ? m_taskWindow.stage : "Working...")
                             : (m_taskWindow.done ? m_taskWindow.result : "Ready");
    if (!activeTask && !m_taskWindow.done) {
        if (map) {
            const auto tool = MapChannels() ? m_ecotopes.mapState().tool : m_map.tool;
            using T = tour::worldmap::Tool;
            status = m_mapReadout;
            if (!status.empty())
                status += "    |    ";
            if (tool == T::Pin)
                status += "Click to place a pin";
            else if (tool == T::Ruler)
                status += "Click two points to measure distance and elevation";
            else if (tool == T::Navigate)
                status += "Click to aim    Drag to pan    Wheel to zoom";
            else if (MapChannels())
                status += "Drag to paint    Shift smooth    Ctrl restore    Alt sample";
            else
                status += "Drag to paint    Alt reverse    Middle drag to pan    Wheel to zoom";
        } else if (m_tool == Tool::Channels)
            status = "Drag to paint    Shift smooth    Ctrl restore    Alt sample    Esc cancel";
        else if (m_tool == Tool::Scatter)
            status = "Drag to scatter    Alt reverse    Shift-click a dot to trace    Esc cancel";
        else if (m_tool == Tool::Sculpt)
            status = "Drag to sculpt    Alt reverse    Shift smooth    Esc cancel";
        else if (m_tool == Tool::Transpose)
            status = "Drag to draw    Drag base to move    Ctrl-drag tip to resize    Drag middle "
                     "to transform";
        else
            status = "Q quick menu    W move    E rotate    R scale    F frame selection";
    }
    const std::string fullStatus = status;
    const auto start = ImGui::GetCursorScreenPos();
    ui::Rect message, task;
    ui::Render({start.x, start.y, available, ImGui::GetFrameHeight()},
               ui::Row({},
                       (activeTask || hasTask) ? 8 : 0,
                       ui::Slot({}, message),
                       ui::Slot({laneW, ui::Fill}, task)));
    const float textW = std::max(1.0f, message.w);
    if (ImGui::CalcTextSize(status.c_str()).x > textW) {
        const std::string ellipsis = "...";
        size_t lo = 0, hi = status.size();
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            const std::string trial = status.substr(0, mid) + ellipsis;
            if (ImGui::CalcTextSize(trial.c_str()).x <= textW)
                lo = mid;
            else
                hi = mid - 1;
        }
        status = lo ? status.substr(0, lo) + ellipsis : "";
    }
    ImGui::BeginChild("##status_text",
                      ImVec2(textW, ImGui::GetFrameHeight()),
                      false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (m_taskWindow.done && !activeTask)
        ImGui::TextColored(m_taskWindow.ok ? ui::feedbackColors.success : ui::changeColors.conflict,
                           "%s",
                           status.c_str());
    else
        ImGui::TextUnformatted(status.c_str());
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", fullStatus.c_str());
    ImGui::EndChild();
    if (activeTask || hasTask) {
        ImGui::SetCursorScreenPos({task.x, task.y});
        if (activeTask) {
            const float progressW = std::max(34.0f, task.w - (hasTask ? 52.0f : 0.0f));
            if (running && m_taskWindow.progress >= 0.0f)
                ImGui::ProgressBar(m_taskWindow.progress, ImVec2(progressW, 0), "");
            else
                ImGui::ProgressBar(-1.0f, ImVec2(progressW, 0), "...");
            if (hasTask)
                ImGui::SameLine();
        }
        if (hasTask && ImGui::SmallButton("Task"))
            ReopenTaskWindow();
        if (hasTask && ImGui::IsItemHovered())
            ImGui::SetTooltip("Reopen the operation log and result.");
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void EditorApp::DrawImportWindow() {
    if (!m_showImportWindow)
        return;
    ImGui::SetNextWindowSize(ImVec2(630.0f, 300.0f), ImGuiCond_FirstUseEver);
    m_panelWindows.prepare("Import Asset");
    if (ImGui::Begin("Import Asset", &m_showImportWindow)) {
        ImGui::TextUnformatted("Source file");
        ImGui::SetNextItemWidth(-100.0f);
        ImGui::InputText("##import_source", m_importSourceBuf, sizeof(m_importSourceBuf));
        ImGui::SameLine();
        if (ImGui::Button("Browse...")) {
            std::string picked;
            if (NativeOpenFile(picked) && !picked.empty())
                std::snprintf(m_importSourceBuf, sizeof(m_importSourceBuf), "%s", picked.c_str());
        }
        std::string ext = std::filesystem::path(m_importSourceBuf).extension().string();
        for (char& c : ext)
            c = char(std::tolower(static_cast<unsigned char>(c)));
        const bool supported = ext == ".gltf" || ext == ".glb" || ext == ".obj";
        ImGui::SeparatorText("Import settings");
        if (ext == ".gltf")
            ImGui::TextWrapped("glTF: copies external buffers, images and "
                               "source dependencies into the project, then derives geometry, "
                               "materials and animations with persistent asset GUIDs.");
        else if (ext == ".glb")
            ImGui::TextWrapped("GLB: imports the binary model and its "
                               "embedded resources, deriving the runtime asset set.");
        else if (ext == ".obj")
            ImGui::TextWrapped("OBJ: imports geometry and linked MTL "
                               "dependencies; no skeletal animation is expected.");
        else
            ImGui::TextDisabled("Choose a supported model: .gltf, .glb, .obj.");
        ImGui::Checkbox("Open imported model as active scene", &m_importOpenAfter);
        ImGui::TextDisabled("Unchecked: import into Assets without "
                            "replacing the current scene.");
        ImGui::BeginDisabled(!supported || m_projectRoot.empty() || m_cookRunning);
        if (ImGui::Button("Import")) {
            TaskWindowBegin("Import asset", "Importing source model...");
            TaskWindowStage("Copying dependencies and deriving assets...", 0.05f);
            const bool success = ImportAsset(m_importSourceBuf, m_importOpenAfter);
            TaskWindowFinish(
                success, success ? "Import complete." : "Import failed; see Console for details.");
            if (success)
                m_showImportWindow = false;
        }
        ImGui::EndDisabled();
        if (m_projectRoot.empty())
            ImGui::TextDisabled("Open a project before importing.");
    }
    ImGui::End();
}

static bool inHost(ImGuiID id, ImGuiID root) {
    if (!id || !root)
        return false;
    auto* node = ImGui::DockBuilderGetNode(id);
    if (!node || !node->IsLeafNode())
        return false;
    while (node->ParentNode)
        node = node->ParentNode;
    return node->ID == root;
}
bool ui::PanelWindows::available() {
    return ImGui::GetCurrentContext() &&
           (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable);
}
void ui::PanelWindows::workspace(ImGuiID dock) {
    space = dock;
}
void ui::PanelWindows::reset() {
    for (const auto& entry : placements) {
        const auto id = entry.first;
        if (auto* w = ImGui::FindWindowByID(id))
            w->WindowClass.ViewportFlagsOverrideSet &= ~ImGuiViewportFlags_NoAutoMerge;
    }
    placements.clear();
}
bool ui::PanelWindows::separate(const char* title) const {
    if (auto it = placements.find(ImHashStr(title));
        it != placements.end() && (it->second.apply || it->second.separate))
        return it->second.separate;
    const auto* window = ImGui::FindWindowByName(title);
    return window && window->Active && window->Viewport &&
           window->Viewport != ImGui::GetMainViewport();
}
bool ui::PanelWindows::pending(const char* title) const {
    auto it = placements.find(ImHashStr(title));
    return it != placements.end() && it->second.apply;
}

bool ui::PanelWindows::explicitlyPlaced(const char* title) const {
    return placements.contains(ImHashStr(title));
}
void ui::PanelWindows::request(const char* title, bool separateWindow) {
    auto& p = placements[ImHashStr(title)];
    auto* window = ImGui::FindWindowByName(title);
    if (separateWindow && window && inHost(window->DockId, space))
        p.previousDock = window->DockId;
    p.separate = separateWindow;
    p.apply = true;
}

// Call immediately before Begin, after any default sizes. Only the
// requested panel gets a native window, never its menus or popups.
void ui::PanelWindows::prepare(const char* title, bool dockable) {
    if (!available())
        return;
    auto it = placements.find(ImHashStr(title));
    if (it == placements.end())
        return;
    auto& p = it->second;
    auto* w = ImGui::FindWindowByName(title);
    if (!p.apply && p.separate && w && inHost(w->DockId, space))
        p.separate = false; // manual docking wins
    ImGuiWindowClass cls{};
    if (p.separate)
        cls.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
    ImGui::SetNextWindowClass(&cls);
    if (!p.apply)
        return;
    p.apply = false;
    auto* main = ImGui::GetMainViewport();
    if (p.separate) {
        ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
        const bool canvas =
            ImHashStr(title) == ImHashStr("Viewport") || ImHashStr(title) == ImHashStr("World Map");
        const auto prior = w ? w->SizeFull : ImVec2{};
        const float width =
            std::min(std::max(prior.x, canvas ? 960.f : 420.f), main->WorkSize.x * .9f);
        const float height =
            std::min(std::max(prior.y, canvas ? 640.f : 520.f), main->WorkSize.y * .9f);
        ImGui::SetNextWindowSize({width, height}, ImGuiCond_Always);
        ImGui::SetNextWindowPos(
            {main->WorkPos.x + main->WorkSize.x - width - 24, main->WorkPos.y + 36},
            ImGuiCond_Always);
    } else {
        auto* center = space ? ImGui::DockBuilderGetCentralNode(space) : nullptr;
        const auto target = inHost(p.previousDock, space) ? p.previousDock
                            : center                      ? center->ID
                                                          : 0;
        if (dockable && target)
            ImGui::SetNextWindowDockID(target, ImGuiCond_Always);
        else {
            ImGui::SetNextWindowViewport(main->ID);
            ImGui::SetNextWindowPos(main->GetWorkCenter(), ImGuiCond_Always, {.5f, .5f});
        }
    }
    ImGui::SetNextWindowFocus();
}
void EditorApp::ResetWorkspace() {
    m_panelWindows.reset();
    if (!m_uiMode)
        ModalUiToggle();
    m_dockResetRequested = true;
    m_showLeftSide = m_showRightSide = true;
    m_showViewportPanel = m_showWorldMapPanel = m_showOutlinerPanel = true;
    m_showAssetsPanel = m_showConsolePanel = m_showOverridesPanel = true;
    m_showInspectorPanel = m_showMaterialPanel = m_showToolSettingsPanel = true;
    m_showReferencePanel = false;
    m_requestedPanel = "Viewport";
}

std::array<EditorApp::PanelBinding, 25> EditorApp::WorkspacePanels() {
    return {{{"viewport", "Viewport", m_showViewportPanel},
             {"map", "World Map", m_showWorldMapPanel, "C"},
             {"outliner", "Outliner", m_showOutlinerPanel},
             {"assets", "Assets", m_showAssetsPanel},
             {"inspector", "Inspector", m_showInspectorPanel},
             {"tools", "Tool Settings", m_showToolSettingsPanel},
             {"material", "Material", m_showMaterialPanel},
             {"reference", "Reference", m_showReferencePanel},
             {"overrides", "Overrides", m_showOverridesPanel},
             {"console", "Console", m_showConsolePanel},
             {"memory", "GPU Memory", m_showGpuMemory, "Ctrl+M"},
             {"placement", "Placement Graph", m_placement.showGraph},
             {"particles", "Particle Lab", m_showParticleSourcePanel},
             {"stage", "Particle Preview", ActiveParticleLab().showStage},
             {"components", "Component Spreadsheet", m_showComponentTable},
             {"paths", "Path editor", m_showPathsPanel},
             {"notes", "World notes", m_showNotes},
             {"references", "Reference editor", m_showReferencesPanel},
             {"materials", "Material preview", m_showMaterialPreview},
             {"probes", "GI probe viz", m_showGiVizWindow},
             {"intersection", "Intersection Curves / Seam Bake", m_showIntersectionToolsPanel},
             {"cook", "Cook & bake", m_showCookWindow},
             {"export", "Export Project (.tourrecipe)", m_showProjectExportWindow},
             {"import", "Import Asset", m_showImportWindow},
             {"options", "Options", m_showRenderSettingsPanel}}};
}

void EditorApp::SetPanelOpen(const PanelBinding& panel, bool open) {
    // Both the separate-window menu and TCP must load the same recipe
    // as File > Export Project before the first frame parses its draft.
    if (open && !panel.open && std::string_view(panel.key) == "export") {
        OpenProjectExportWindow();
        if (!panel.open)
            return;
    }
    panel.open = open;
    if (open) {
        const std::string_view key = panel.key;
        if (key == "outliner" || key == "assets" || key == "console" || key == "overrides")
            m_showLeftSide = true;
        if (key == "inspector" || key == "material" || key == "reference" || key == "tools")
            m_showRightSide = true;
        if (key == "tools" && (BrushActive() || SceneMapBrush() || MapChannels())) {
            ShowBrushInspector();
            return;
        }
        if (!m_uiMode && m_workspace == Workspace::World)
            ModalUiToggle();
        m_requestedPanel = panel.title;
        if (ImGui::GetCurrentContext() && ImGui::FindWindowByName(panel.title))
            ImGui::SetWindowFocus(panel.title);
    } else if (m_requestedPanel == panel.title)
        m_requestedPanel = {};
}

void EditorApp::SetPanelSeparate(const PanelBinding& panel, bool separate) {
    if (!panel.open || !m_uiMode || (separate && std::string_view(panel.key) == "tools"))
        SetPanelOpen(panel, true);
    if (panel.open && m_panelWindows.separate(panel.title) != separate)
        m_panelWindows.request(panel.title, separate);
}
void EditorApp::DrawPanelMenu() {
    ImGui::MenuItem("Left panels", nullptr, &m_showLeftSide);
    ImGui::MenuItem("Right panels", nullptr, &m_showRightSide);
    if (ImGui::MenuItem("World Channels", nullptr, MapChannels() || m_tool == Tool::Channels))
        RunCommandPaletteAction(PaletteAction::PaintWorldChannels);
    ImGui::Separator();
    const auto panels = WorkspacePanels();
    for (const auto& panel : panels) {
        if (std::string_view(panel.key) == "placement")
            break; // additional tools have their own launch commands
        if (ImGui::MenuItem(panel.title, panel.shortcut, panel.open))
            SetPanelOpen(panel, !panel.open);
    }
    if (ImGui::BeginMenu("Separate windows", ui::PanelWindows::available())) {
        ImGui::TextDisabled("Uncheck to return to the workspace");
        for (const auto& panel : panels) {
            const bool separate = m_panelWindows.separate(panel.title);
            if (ImGui::MenuItem(panel.title, nullptr, separate))
                SetPanelSeparate(panel, !separate);
        }
        ImGui::EndMenu();
    }
}

tcp::Result EditorApp::TcpPanel(const tcp::Action& a) {
    if ((a.panelOpen || a.separateWindow) && a.mode != tcp::WorkMode::Active)
        return {"active_required"};
    const std::string_view key = a.term.data();
    if (key == "left" || key == "right") {
        if (a.separateWindow || m_workspace != Workspace::World)
            return {"world_required"};
        bool& open = key == "left" ? m_showLeftSide : m_showRightSide;
        if (a.panelOpen)
            open = *a.panelOpen;
        tcp::Result result;
        result.scene = m_tcpScene;
        result.data =
            tcp::PanelInfo{key == "left" ? "left" : "right", open, m_uiMode && open, false, false};
        return result;
    }
    const bool channels = key == "channels";
    if (channels && a.panelOpen) {
        if (*a.panelOpen)
            RunCommandPaletteAction(PaletteAction::PaintWorldChannels);
        else {
            if (MapChannels())
                SelectMapSource(false);
            if (m_tool == Tool::Channels)
                ActivateTool(Tool::Select);
        }
    }
    for (const auto& panel : WorkspacePanels()) {
        if (std::string_view(panel.key) != (channels ? "inspector" : key))
            continue;
        if (a.separateWindow) {
            if (!ui::PanelWindows::available())
                return {"windows_unavailable"};
            if (m_dragVp >= 0)
                return {"busy"};
            SetPanelSeparate(panel, *a.separateWindow);
        } else if (a.panelOpen && !channels)
            SetPanelOpen(panel, *a.panelOpen);
        auto* window = ImGui::GetCurrentContext() ? ImGui::FindWindowByName(panel.title) : nullptr;
        // The menu check and a submitted, visible tab are distinct. A
        // requested tab may take another frame to become the selected tab.
        const bool panelsVisible = m_uiMode || m_workspace != Workspace::World;
        bool visible =
            panelsVisible && window && window->Active && !window->Hidden && !window->Collapsed;
        tcp::Result result;
        result.scene = m_tcpScene;
        // The channel Inspector opens immediately. Its document may arrive
        // later, so report loading separately from the panel's visibility.
        const bool active =
            !channels ||
            (m_worldMapVisible && m_showWorldMapPanel ? MapChannels() : m_tool == Tool::Channels);
        result.data = tcp::PanelInfo{
            channels ? "channels" : panel.key,
            panel.open && active,
            visible && active,
            m_requestedPanel == panel.title || m_panelWindows.pending(panel.title) ||
                (channels && active && m_ecotopes.loadingSource()) || (!panel.open && visible),
            visible && active && window->Viewport != ImGui::GetMainViewport()};
        return result;
    }
    return {"unknown_panel"};
}

void EditorApp::DrawToolSettings() {
    if (m_tool == Tool::Transpose) {
        if (ImGui::Button("Reset line"))
            m_transposeOwner = UINT32_MAX;
    }
    const bool locked = m_gizmoDragging || m_transposeDrag;
    ImGui::BeginDisabled(locked);
    auto choice = [](const char* label, auto& value, const char* choices) {
        attr::LabelCell(label, nullptr);
        ImGui::SetNextItemWidth(-1);
        int index = int(value);
        if (ImGui::Combo(attr::Id(label).c_str(), &index, choices))
            value = static_cast<std::remove_reference_t<decltype(value)>>(index);
    };
    choice("Transform", m_gizmoMode, "Move\0Rotate\0Scale\0");
    choice("Space", m_gizmoSpace, "World\0Local\0");
    choice("Pivot", m_gizmoPivot, "Node\0Bounds center\0");
    attr::Float(
        "Gizmo size", &m_gizmoScale, .001f, .02f, .3f, "%.3f", "Relative to the camera distance.");
    ImGui::SeparatorText("Snap with Shift");
    attr::Float("Move", &m_gridSize, .05f, .05f, 50.f, "%.2f m", "Also sets grid spacing.");
    attr::Float("Rotate", &m_snapRotateDeg, 1.f, 1.f, 90.f, "%.1f deg", "Rotation increment.");
    attr::Float("Scale", &m_snapScaleStep, .01f, .01f, 1.f, "%.2f", "Scale increment.");
    ImGui::EndDisabled();
    ImGui::SeparatorText("Guides");
    attr::Check("Ground grid", &m_showGrid, "Show the ground plane grid.");
    attr::Check("Selection wire", &m_wireOverlay, "Outline the selected mesh.");
    attr::Check("Lights", &m_showLightGizmos, "Show light icons.");
    attr::Check("Cameras", &m_showCameraGizmos, "Show camera frustums.");
}

void EditorApp::DrawMenuBar() {
    if (ImGui::BeginMenu("File")) {
        // Project first (Unity/Unreal style): a project folder owns
        // content/, paks/, gi/ and its own .tourmaline/ cache. Imports
        // land in it and the editor shows them
        // pipeline — no manual staging.
        if (ImGui::MenuItem(
                "New / Open Project...", nullptr, false, !m_cookRunning && !m_bakeRunning)) {
            std::string picked;
            if (NativePickFolder(picked) && !picked.empty())
                NewProjectOrOpen(picked);
        }
        if (!m_projectRoot.empty()) {
            if (ImGui::MenuItem("New scene...", nullptr, false, !m_cookRunning))
                CreateSceneAsset(
                    (std::filesystem::path(m_projectRoot) / "content" / "scenes").generic_string());
            if (ImGui::MenuItem("Import asset...", nullptr, false, !m_cookRunning))
                m_showImportWindow = true;
            ImGui::TextDisabled("project: %s", m_projectName.c_str());
            ImGui::Separator();
        }
        // Single entry point: native dialog (.gltf/.glb/.tour, in C:/),
        // dispatched by extension (tours replay into the stack; paks are
        // refused — they run in the App).
        // The source history agent is optional and entirely local. This
        // command only opens its browser UI; the editor remains usable
        // if the offline service is not installed or running.
        if (ImGui::MenuItem("Browse source asset history...")) {
            constexpr const char* kHistoryUrl = "http://127.0.0.1:8765/";
            if (!SDL_OpenURL(kHistoryUrl)) {
                ImGui::SetClipboardText(kHistoryUrl);
                Log("Asset history: could not open browser; URL copied to clipboard.");
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Open file...", nullptr, false, !m_cookRunning && !m_bakeRunning)) {
            std::string picked;
            if (NativeOpenFile(picked) && !picked.empty())
                OpenAnySceneFile(picked);
        }
        if (ImGui::MenuItem("Add scene reference...",
                            nullptr,
                            false,
                            m_world != nullptr && !m_cookRunning && !m_bakeRunning)) {
            // File browser pick (.gltf/.tour; the name defaults to the
            // path stem, the reference binds into its own namespace).
            std::string picked;
            if (NativeOpenFile(picked) && !picked.empty())
                AddSceneReference(picked, {});
        }
        if (!m_fullPrefabParentSnapshot.empty()) {
            ImGui::Separator();
            if (ImGui::MenuItem("Save prefab && return to scene"))
                RequestReturnFromPrefab(true);
            if (ImGui::MenuItem("Discard prefab edits && return"))
                RequestReturnFromPrefab(false);
            ImGui::Separator();
        }
        if (ImGui::MenuItem("Save tour...",
                            nullptr,
                            false,
                            m_world != nullptr && !m_cookRunning && !m_bakeRunning)) {
            // The startup document is transient; an explicit Save tour
            // should offer a permanent project asset, not its temp path.
            const std::string saveDefault =
                !m_startupTempTour.empty() && TourTarget() == m_startupTempTour
                    ? (std::filesystem::path(m_projectRoot) / "content" / "scenes" /
                       "New Scene.tour")
                          .string()
                    : TourTarget();
            std::snprintf(m_savePathBuf, sizeof(m_savePathBuf), "%s", saveDefault.c_str());
#ifdef _WIN32
            std::string target;
            if (NativeSaveTourFile(target, m_savePathBuf) && !target.empty()) {
                if (SaveTourTo(target))
                    Log("Tour saved: " + target);
            }
#else
            m_showSaveDialog = true;
#endif
        }
        if (ImGui::MenuItem("Save tour incremental",
                            "Ctrl+Alt+S",
                            false,
                            m_world != nullptr && !m_cookRunning && !m_bakeRunning))
            ModalSaveIncremental();
        if (ImGui::MenuItem("Build...",
                            "Ctrl+Shift+C",
                            false,
                            !m_projectRoot.empty() && !m_cookRunning && !m_bakeRunning))
            ModalExportProject();
        ImGui::Separator();
        if (ImGui::MenuItem("Close scene",
                            nullptr,
                            false,
                            m_world != nullptr && !m_cookRunning && !m_bakeRunning))
            CloseScene();
        ImGui::Separator();
        if (ImGui::MenuItem("Quit")) {
            if (AllowWindowClose())
                RequestClose();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Workspace")) {
        if (ImGui::MenuItem("Scene", nullptr, m_workspace == Workspace::World, m_world != nullptr))
            SetWorkspace(Workspace::World);
        if (ImGui::MenuItem("Project assets", nullptr, m_workspace == Workspace::Assets))
            SetWorkspace(Workspace::Assets);
        if (ImGui::MenuItem("Animation clips", nullptr, m_workspace == Workspace::Animation))
            SetWorkspace(Workspace::Animation);
        if (ImGui::MenuItem("State graph", nullptr, m_workspace == Workspace::Graph))
            SetWorkspace(Workspace::Graph);
        if (ImGui::MenuItem("Particle effects", nullptr, m_workspace == Workspace::Particles))
            SetWorkspace(Workspace::Particles);
        ImGui::Separator();
        DrawThemeMenu();
        if (HasLevelPages()) {
            ImGui::Separator();
            ImGui::MenuItem("Level pages", nullptr, &m_showLevelPages, !m_projectRoot.empty());
        }
        ImGui::EndMenu();
    }
    if (m_workspace != Workspace::World) {
        DrawMenuDialogs();
        return;
    }
    if (ImGui::BeginMenu("Create")) {
        // Editor-authored punctual lights (point/spot): appended as world
        // nodes with pool definitions (undoable), persisted as
        // createLight/setLightAttr tour verbs so cooks replay them.
        const bool canCreate = m_world != nullptr;
        if (ImGui::MenuItem("Point light", nullptr, false, canCreate))
            DraftCreateLight(false);
        if (ImGui::MenuItem("Spot light", nullptr, false, canCreate))
            DraftCreateLight(true);
        if (ImGui::MenuItem("Spatial Volume", nullptr, false, canCreate))
            DraftCreateSpatialVolume();
        if (ImGui::MenuItem("Draw Spatial Volume Box", nullptr, m_tool == Tool::Volume, canCreate))
            RunCommandPaletteAction(PaletteAction::DrawSpatialVolumeBox);
        if (ImGui::MenuItem("Convex volume (GI)", nullptr, false, canCreate))
            DraftCreateGiVolume();
        if (ImGui::MenuItem(
                "Place reflection probes...", nullptr, m_tool == Tool::Probe, canCreate))
            ActivateTool(m_tool == Tool::Probe ? Tool::Select : Tool::Probe);
        if (ImGui::MenuItem("Cubemap capture (pinned)", nullptr, false, canCreate))
            DraftCreateCubemap();
        if (ImGui::MenuItem("Camera", nullptr, false, canCreate))
            DraftCreateCamera();
        if (ImGui::MenuItem("Audio source", nullptr, false, canCreate)) {
            // An emitter association (the AudioSource node type): a
            // plain transform + the node-local ::tour::SceneAudioSource
            // payload (volume/spatial distances + sound slots —
            // asset refs, never playing voices). Persisted as
            // createAudioSource + tabulated setAudioAttr/
            // addAudioSound lines; the emitter POSE resolves from
            // the node's global transform at use.
            DraftCreateAudioSource();
        }
        if (ImGui::MenuItem("Audio room", nullptr, false, canCreate)) {
            // An environmental-reverb volume (docs/audio_graph.md):
            // a transform whose box is the room (the givolume
            // placement convention) + the node-local SceneAudioRoom
            // payload. Persisted as createNode -at audioRoom +
            // tabulated setAudioRoomAttr lines; a GI volume may
            // ALSO carry a room (one placement, two associations —
            // the inspector's Enable button attaches it).
            DraftCreateAudioRoom();
        }
        if (ImGui::MenuItem("Locator", nullptr, false, canCreate)) {
            // A named bare transform (no mesh/light/pool) — a game
            // code anchor: spawn points, trigger zones, patrol
            // markers. Tour: createNode -at transform; the runtime
            // finds it by NAME (::tour::findNodeByName).
            DraftCreateLocator();
        }
        if (ImGui::MenuItem("Terrain...", nullptr, false, canCreate)) {
            // Seed the dialog defaults (name, material) once per open.
            std::snprintf(
                m_terrainNameBuf, sizeof(m_terrainNameBuf), "%s", UniqueTerrainName().c_str());
            m_terrainMat = UINT32_MAX;
            m_showTerrainDialog = true;
        }
        if (ImGui::MenuItem("Placement graph", nullptr, false, canCreate)) {
            // (The toolbar's old "New graph" button — creation belongs
            // here, the bar keeps the live overlays/actions.)
            m_placement.pushUndo();
            m_placement.addGraph("");
            MarkPlacementDirty();
        }
        if (ImGui::MenuItem("Image...", nullptr, false, canCreate)) {
            // Maya file node: an image definition (path + sampling
            // settings) held OUTSIDE the DAG — editor-only state until
            // a material uses it.
            std::string picked;
            if (NativeOpenFile(picked, true) && !picked.empty())
                AddImageDef(picked);
        }
        // NOTE: cook assets (.gicook/.lmcook) are intentionally NOT
        // menu-creatable: they are an internal consequence of baking
        // (RecordBakeAssetsFromCook mints/updates them per scene).
        if (!canCreate)
            ImGui::TextDisabled("open a scene first");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
        if (ImGui::MenuItem("Command Palette...", "Ctrl+K"))
            m_commandPaletteRequest = true;
        ImGui::Separator();
        const bool painting = m_tool == Tool::Channels || m_tool == Tool::Scatter;
        const auto label = m_tool == Tool::Channels ? "channel stroke" : "placement edit";
        const std::string ul = painting ? label : UndoLabel();
        const std::string rl = painting ? label : RedoLabel();
        if (ImGui::MenuItem(
                ("Undo " + ul).c_str(), "Ctrl+Z", false, !CommandUnavailable(PaletteAction::Undo)))
            ModalUndo();
        if (ImGui::MenuItem(("Redo " + rl).c_str(),
                            "Ctrl+Shift+Z",
                            false,
                            !CommandUnavailable(PaletteAction::Redo)))
            ModalRedo();
        ImGui::Separator();
        // Del-key twin (modal registry 'Del'): deletes the editor-created
        // content in the selection (created lights, terrain groups);
        // imports/references are refused with a log (ids must stay
        // stable — hide those instead).
        if (ImGui::MenuItem("Delete selection",
                            "Del",
                            false,
                            m_world && (m_selected != UINT32_MAX || !m_selection.empty()) &&
                                !m_cookRunning))
            ModalDelete();
        // Ctrl+D twin (modal registry 'Ctrl+D'): fresh Creates seeded
        // from the LIVE state of every selected duplicable node
        // (lights/cameras/cubemaps/GI volumes/transforms under the same
        // parent); imports/terrain are refused with a log.
        if (ImGui::MenuItem("Duplicate selection",
                            "Ctrl+D",
                            false,
                            m_world && (m_selected != UINT32_MAX || !m_selection.empty()) &&
                                !m_cookRunning))
            ModalDuplicate();
        if (ImGui::MenuItem("Hide / unhide selection",
                            "Ctrl+H",
                            false,
                            m_world && !m_selection.empty() && !m_cookRunning))
            ModalToggleVisibility();
        ImGui::Separator();
        // Collapse the stack to the current state: superseded per-node /
        // per-attr edits drop (their LAST occurrence already carries the
        // live state), the redo tail clears, the .tour lightens. Creates
        // and terrain paint stamps stay (structure / ordered bake). NOT
        // undoable — same contract as Maya's delete-history.
        if (ImGui::MenuItem(("Coalesce history (" + std::to_string(UndoDepth()) + " cmds)").c_str(),
                            nullptr,
                            false,
                            UndoDepth() > 1)) {
            const size_t dropped = CoalesceHistory();
            Log("Coalesced history: " + std::to_string(UndoDepth()) + " commands kept, " +
                std::to_string(dropped) + " dropped (redo tail cleared).");
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Keeps only the last edit per node/attr "
                              "channel — the surviving state — so the tour replays "
                              "identically from fewer commands.");
        if (ImGui::BeginMenu("Geometry")) {
            if (ImGui::MenuItem("Intersection curves / seam bake..."))
                m_showIntersectionToolsPanel = true;
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Mode")) {
        // vi-style modal operation: the ACTIVE mode's keymap interprets
        // keys (editor_modal.cpp); 1-2 switch modes from any mode.
        const struct {
            EditorMode m;
            const char* key;
            const char* hint;
        } modes[] = {
            {EditorMode::Layout, "1", "object editing: gizmos, selection"},
            {EditorMode::Lighting, "2", "sun/env + lightmap views"},
        };
        for (const auto& e : modes)
            if (ImGui::MenuItem(EditorModeName(e.m), e.key, m_mode == e.m))
                SetMode(e.m);
        ImGui::Separator();
        DrawPlayMenu();
        ImGui::EndMenu();
    }
#if 0 // DCC menu parked while the authoring workflow is revised.
    // DCC actions belong in the application menu, not the Assets grid.
    // A multi-selection must never silently operate on just its last item.
    if (ImGui::BeginMenu("DCC")) {
        const bool oneAsset = m_assetsSelSet.size() == 1 && !m_assetsSel.empty() &&
                              m_assetsSelSet.front() == m_assetsSel &&
                              std::filesystem::is_regular_file(m_assetsSel);
        if (oneAsset)
            ImGui::TextDisabled("%s",
                                std::filesystem::path(m_assetsSel).filename().string().c_str());
        else
            ImGui::TextDisabled("Select exactly one file in Assets");
        ImGui::Separator();
        if (ImGui::MenuItem("Open in DCC", nullptr, false, oneAsset))
            OpenAssetInDcc(m_assetsSel);
        if (ImGui::MenuItem("Link DCC source...", nullptr, false, oneAsset))
            LinkAssetToDcc(m_assetsSel);
        if (ImGui::MenuItem("Publish glTF", nullptr, false, oneAsset && !m_dccPublishRunning))
            PublishAssetFromDcc(m_assetsSel);
        if (ImGui::MenuItem("Unlink DCC source", nullptr, false, oneAsset))
            UnlinkAssetFromDcc(m_assetsSel);
        ImGui::EndMenu();
    }
#endif
    if (ImGui::BeginMenu("Window")) {
        ImGui::MenuItem("Navigation", nullptr, &m_showNavigation);
        if (ImGui::MenuItem("Asset gallery",
                            nullptr,
                            m_galleryWorld,
                            m_workspace == Workspace::World && !m_prefab.dirty &&
                                !m_prefabAnimationPreview && !m_projectRoot.empty())) {
            if (m_galleryWorld) {
                m_showViewportPanel = m_prefabDocked = m_showPrefabWindow = true;
                m_requestedPanel = "Viewport";
            } else {
                RefreshGallery();
                QueueGalleryPage();
            }
        }
        ImGui::MenuItem("Import Asset", nullptr, &m_showImportWindow);
        if (ImGui::MenuItem("Particle Lab", nullptr, m_showParticleSourcePanel, bool(m_world)))
            m_showParticleSourcePanel = !m_showParticleSourcePanel;
        if (ImGui::MenuItem("Placement graph", nullptr, m_placement.showGraph))
            m_placement.showGraph = !m_placement.showGraph;
        if (ImGui::MenuItem("State machine graph..."))
            SetWorkspace(Workspace::Graph);
        ImGui::MenuItem("Component Spreadsheet...", nullptr, &m_showComponentTable);
        if (ImGui::MenuItem("Prefab World...", nullptr, m_showPrefabWindow)) {
            if (m_showPrefabWindow && m_prefab.dirty)
                m_prefab.error = "Save or Revert unsaved prefab edits before closing.";
            else if (m_galleryWorld)
                m_prefabRequestClose = true;
            else
                m_showPrefabWindow = !m_showPrefabWindow;
        }
        if (ImGui::MenuItem("Reference editor...", nullptr, m_showReferencesPanel))
            m_showReferencesPanel = !m_showReferencesPanel;
        ImGui::MenuItem("World notes...", nullptr, &m_showNotes);
        if (ImGui::MenuItem("Path editor...", nullptr, m_showPathsPanel))
            m_showPathsPanel = !m_showPathsPanel;
        if (ImGui::MenuItem("Cook & bake window", nullptr, m_showCookWindow))
            m_showCookWindow = !m_showCookWindow;
        ImGui::Separator();
        DrawPanelMenu();
        ImGui::Separator();
        if (ImGui::MenuItem("Reset dock layout"))
            ResetWorkspace();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Unlit editing", "F2", ActiveViewMode() == ViewMode::Unlit))
            ModalViewUnlit();
        if (ImGui::MenuItem(
                "Terrain MatCap", "Shift+F2", m_viewports[0].viewMode == ViewMode::MatCap))
            ModalViewMatCap();
        if (ImGui::MenuItem(
                "Fully Lit (with GI)", "F1", ActiveViewMode() == ViewMode::Lit && m_litView == 0))
            ModalViewLit();
        if (ImGui::MenuItem(
                "Realtime Lit", nullptr, ActiveViewMode() == ViewMode::Lit && m_litView == 1)) {
            ActiveViewMode() = ViewMode::Lit;
            m_litView = 1;
        }
        ImGui::Separator();
        if (ImGui::BeginMenu("Diagnostic views")) {
            if (ImGui::MenuItem("Meshlets", "F3", ActiveViewMode() == ViewMode::Meshlets))
                ModalViewMeshlets();
            if (ImGui::MenuItem(
                    "Shadow cascade coverage", "F4", ActiveViewMode() == ViewMode::Cascades))
                ActiveViewMode() = ViewMode::Cascades;
            if (ImGui::MenuItem("LODs", "F5", ActiveViewMode() == ViewMode::Lods))
                ModalViewLods();
            if (ImGui::MenuItem("Vertex colors", "F6", ActiveViewMode() == ViewMode::VertexColors))
                ActiveViewMode() = ViewMode::VertexColors;
            if (ImGui::MenuItem("Parallax (POM)", "F11", ActiveViewMode() == ViewMode::Pom))
                ActiveViewMode() = ViewMode::Pom;
            if (ImGui::MenuItem("Baked irradiance",
                                "F8",
                                ActiveViewMode() == ViewMode::Baked,
                                m_world != nullptr))
                ModalViewBaked();

            if (ActiveViewMode() == ViewMode::Meshlets) {
                const char* meshletModes[] = {"Random per meshlet", "Cone-cutoff heat", "PSO bin"};
                ImGui::Combo("Meshlet color mode", &m_debugMeshletMode, meshletModes, 3);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("UV0", "F9", ActiveViewMode() == ViewMode::Uv0))
                ActiveViewMode() = ViewMode::Uv0;
            if (ImGui::MenuItem("UV1 (lightmap)", "F10", ActiveViewMode() == ViewMode::Uv1))
                ActiveViewMode() = ViewMode::Uv1;
            ImGui::Separator();
            if (ImGui::MenuItem(("UV inset: " + std::string(SecondViewName(m_secondView))).c_str(),
                                "Shift+F5 (LIGHTING)"))
                ModalUvInsetCycle();
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Ray scene...", nullptr, m_rayPanel, bool(m_world))) {
            const RayInspection initial{2, 0, 15};
            SetRayInspection(m_rayPanel ? nullptr : &initial);
        }
        // The retained engine visualizers inspect the actual deferred-
        // shadow tile lists (which also consume Forward+ lights). Their
        // GPU reads are available only in DS_DEBUG_VIZ builds, and only
        // the Live Lit viewport runs the full renderer.
#if defined(DS_DEBUG_VIZ)
        if (ImGui::BeginMenu("Light tile diagnostics (Live Lit)")) {
            using lighting::Mode;
            for (auto [name, value] : {std::pair{"Off", Mode::Off},
                                       std::pair{"Lighting cost", Mode::Cost},
                                       std::pair{"Affected tiles", Mode::Affected},
                                       std::pair{"Compare", Mode::Compare}}) {
                if (ImGui::MenuItem(name,
                                    nullptr,
                                    m_lightReport.mode == value &&
                                        m_dsTileVizMode == tour::DsDebugViz::Off,
                                    value != Mode::Compare || m_lightReport.session.pinned()))
                    SetLightingMode(value);
            }
            ImGui::SeparatorText("Manual inspection");
            const char* modes[] = {
                "Off",
                "Approximate count (phase 2)",
                "Accurate count (phase 3)",
                "Final light count (phase 4)",
                "Overestimate (approx - accurate)",
                "Cull stage (selected light)",
                "List membership (selected light)",
                "Visibility (selected light)",
            };
            int mode = int(m_dsTileVizMode);
            if (ImGui::Combo("Tile visualization", &mode, modes, 8)) {
                SetLightingMode(Mode::Off);
                m_dsTileVizMode = tour::DsDebugViz(mode);
                if (mode != 0) {
                    ActiveViewMode() = ViewMode::Lit;
                    m_litView = 0;
                }
            }
            if (mode != 0) {
                ImGui::Checkbox("Overlay on lit", &m_dsTileVizOverlay);
                if (mode >= 1 && mode <= 4)
                    ImGui::SliderInt("Count heat ceiling",
                                     &m_dsTileVizCountCeil,
                                     1,
                                     int(smvk::kDsMaxLightsPerTile));
                if (mode >= 5)
                    ImGui::InputInt("Sorted light index", &m_dsTileVizLight);
                m_dsTileVizLight = std::max(0, m_dsTileVizLight);
                ImGui::TextDisabled("Requires deferred shadows; Live Lit viewport.");
                ImGui::TextDisabled("Light index is phase-1 sorted, not outliner order.");
                ImGui::TextDisabled("Diagnostic readout, not measured GPU time.");
            }
            ImGui::EndMenu();
        }
#else
        if (ImGui::BeginMenu("Light tile diagnostics (unavailable)")) {
            ImGui::TextDisabled("Build with -DTOURMALINE_DS_VIZ=ON");
            ImGui::TextDisabled("and compile the corresponding shaders.");
            ImGui::EndMenu();
        }
#endif
        if (ImGui::BeginMenu("Overlays")) {
            ImGui::MenuItem("Selection wire overlay", nullptr, &m_wireOverlay);
            if (ImGui::MenuItem("Light gizmos", "L", m_showLightGizmos))
                m_showLightGizmos = !m_showLightGizmos;
            if (ImGui::MenuItem("GI volume boxes", nullptr, m_showGiVolumeGizmos))
                m_showGiVolumeGizmos = !m_showGiVolumeGizmos;
            if (ImGui::MenuItem("Audio room boxes", nullptr, m_showAudioRoomGizmos))
                m_showAudioRoomGizmos = !m_showAudioRoomGizmos;
            if (ImGui::MenuItem("Cubemap capture markers", nullptr, m_showCubemapGizmos))
                m_showCubemapGizmos = !m_showCubemapGizmos;
            // GI VISUALIZATION CLUSTER — ONE entry: the probe-viz window
            // owns every probe/density toggle (overlay on/off, octahedra
            // markers, rings, labels, density previews, sizes, distances).
            // The individual items used to live here too — that was the
            // duplicated-entries state; the window is the single control
            // surface for this cluster now.
            if (ImGui::MenuItem("GI probe viz...", nullptr, m_showGiVizWindow))
                m_showGiVizWindow = !m_showGiVizWindow;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Legend + controls: the probe overlay,\n"
                                  "octahedra markers, labels, density previews,\n"
                                  "and probe counts in the level and current view.");
            // (The WYSIWYG live view needs NO toggle anymore: it IS the Lit
            // view mode (F1) — the active viewport in Lit renders through the
            // engine's full pipeline. Every other mode (F2 Unlit, F3..) is
            // the editor's own approximation pass, exactly as before.)
            if (ImGui::MenuItem("Camera frustums", nullptr, m_showCameraGizmos))
                m_showCameraGizmos = !m_showCameraGizmos;
            ImGui::Separator();
            {
                // Convex GI volume preview (LIGHTING 'J'): off/wire/
                // solid/probes/lattice (the probe mode draws the dense
                // bake lattice — coverage: green = baked nonzero, red =
                // zero/invalid; the lattice mode draws the AUTHORED
                // defs' would-be grids as instanced 3D spheres —
                // location/density BEFORE any bake).
                const char* cvNames[5] = {
                    "Off", "Wireframe", "Solid", "Probes", "Lattice (pre-bake)"};
                if (ImGui::BeginCombo("GI volumes (J)", cvNames[m_giVolumePreviewMode])) {
                    for (int i = 0; i < 5; ++i)
                        if (ImGui::Selectable(cvNames[i], m_giVolumePreviewMode == i))
                            m_giVolumePreviewMode = i;
                    ImGui::EndCombo();
                }
            }
            ImGui::EndMenu();
        }
        ImGui::SetNextWindowSizeConstraints(
            {std::min(460.f, ImGui::GetMainViewport()->WorkSize.x), 0.f},
            {FLT_MAX, ImGui::GetMainViewport()->WorkSize.y * .83f});
        if (ImGui::BeginMenu("Viewport settings")) {
            DrawPreviewSettings();
            ImGui::Separator();
            // Frame-time histogram (View menu only; F12 stays unbound — a
            // debugger breakpoint hotkey): the shared profiler state + a
            // separate full-width bottom strip drawn at the end of DrawUI.
            // Zero cost while disabled.
            if (ImGui::MenuItem(
                    "Frame-time histogram", nullptr, tour::profiler::FrameHistogramEnabled()))
                ModalFrameHistogramToggle();
            ImGui::SetItemTooltip("Live frame-time distribution (last 1024"
                                  " frames): a full-width horizontal bucket graph pinned to the"
                                  " bottom of the viewport, with avg/p50/p95/p99/max.");
            ImGui::EndMenu();
        }
        ImGui::Separator();
        if (ImGui::MenuItem(
                "Isolate Selected", "Ctrl+1", m_isolateVisibility.active(), m_world != nullptr))
            ModalIsolateSelect();
        ImGui::SetItemTooltip("Temporarily show only selected nodes and "
                              "their descendants. Ctrl+1 again (or with no selection) "
                              "restores authored visibility; not saved to the scene.");
        if (ImGui::MenuItem("Wireframe (hidden-line)", "Z", m_wireframeAll))
            ModalWireframeToggle();
        ImGui::SetItemTooltip("Line polygon mode over the Fill depth"
                              "prepass — lines never draw over the objects in front.");
        ImGui::MenuItem("Ground grid", nullptr, &m_showGrid);
        if (ImGui::MenuItem("Frame selection", "F"))
            FrameSelection();
        if (ImGui::MenuItem("Frame all", "Shift+F"))
            FrameAll();
        ImGui::Separator();
        if (ImGui::MenuItem("Single viewport", "V", m_vpLayout == 0) && m_vpLayout != 0)
            SetViewportLayout(0);
        if (ImGui::MenuItem(
                "Dual view / Look through light", nullptr, m_vpLayout == 2, m_world != nullptr))
            SetViewportLayout(m_vpLayout == 2 ? 0 : 2);
        if (ImGui::MenuItem("Quad viewports", "V", m_vpLayout == 1) && m_vpLayout != 1)
            SetViewportLayout(1);
        ImGui::MenuItem("Limit helpers to main camera", nullptr, &m_helpersMainOnly);
        ImGui::SetItemTooltip("Clip orthographic meshes and picks to the main camera frustum. "
                              "Disable to place objects beyond the current shot.");
        if (ImGui::MenuItem("Workspace panels", "I", m_uiMode))
            ModalUiToggle();
        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Options")) {
        if (ImGui::MenuItem("Open Options...", nullptr, m_showRenderSettingsPanel))
            m_showRenderSettingsPanel = true;
        ImGui::EndMenu();
    }

    DrawMenuDialogs();
}

void EditorApp::DrawMenuDialogs() {
    if (m_showSaveDialog) {
        ImGui::OpenPopup("Save tour as");
        m_showSaveDialog = false;
    }
    DrawSaveDialog();
    // A replacement may be a file open, a project switch or a reference
    // reload. Never replay a stale request behind a modal.
    if (m_showHullPrompt) {
        ImGui::OpenPopup("Unsaved placement hulls");
        m_showHullPrompt = false;
    }
    ui::PrepareSystemModal();
    if (ImGui::BeginPopupModal("Unsaved placement hulls",
                               nullptr,
                               ui::kSystemModalFlags | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ui::SystemModalCloseRequested() || m_pendingHullFile.empty())
            ImGui::CloseCurrentPopup();
        else {
            ImGui::Text("Save bakes/%s before replacing this world?", m_pendingHullFile.c_str());
            ImGui::TextUnformatted("Save or discard this bake, then retry your action.");
            if (ImGui::Button("Save bake")) {
                m_hullIssue = HullAction(tcp::Action::RayOp::Save);
                if (!m_hullIssue)
                    ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Discard bake")) {
                m_pendingHullFile.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            if (m_hullIssue)
                ImGui::TextWrapped("Check the project and wait for any active bakes to finish.");
        }
        ImGui::EndPopup();
    }
    // Esc exit confirmation: only opened for unsaved scene changes.
    // No implicit write occurs on Cancel or Discard.
    if (m_showExitPrompt) {
        ImGui::OpenPopup("Save scene changes?");
        m_showExitPrompt = false;
    }
    ui::PrepareSystemModal();
    // Native windows apply platform placement on creation. Keep the final
    // auto-sized prompt centred after that first layout and on host resize.
    const auto* host = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(host->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSizeConstraints({420, 0},
                                        {std::max(420.f, host->Size.x * .7f), host->Size.y * .85f});
    if (ImGui::BeginPopupModal("Save scene changes?",
                               nullptr,
                               ui::kSystemModalFlags | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ui::SystemModalCloseRequested())
            ImGui::CloseCurrentPopup(); // OS X is Cancel, never Discard
        else {
            if (!m_pendingHullFile.empty())
                ImGui::Text("Unsaved placement hulls in bakes/%s", m_pendingHullFile.c_str());
            if (m_ecotopes.dirty())
                ImGui::TextWrapped("World channel settings or paint have unsaved changes.");
            if (TourDirty())
                ImGui::TextWrapped("The current scene has unsaved changes.");
            for (const auto& [path, edits] : m_cueEdits)
                ImGui::TextWrapped("Animation edits pending in %s", path.c_str());
            if (m_stateGraph.Dirty())
                ImGui::TextWrapped("The state graph has unsaved changes.");
            if (m_effect.dirty)
                ImGui::TextWrapped("The particle effect has unsaved changes.");
            if (m_prefab.dirty)
                ImGui::TextWrapped("The prefab has unsaved changes.");
            ImGui::TextWrapped("Save changes before closing Tourmaline Editor?");
            ImGui::Separator();
            if (ImGui::Button("Save and exit", ImVec2(140, 0))) {
                if ((m_pendingHullFile.empty() || !HullAction(tcp::Action::RayOp::Save)) &&
                    SaveAllCueChanges() &&
                    (!m_effect.dirty || !EffectAction(particles::FileOp::Save)) &&
                    (!m_stateGraph.Dirty() || m_stateGraph.Save()) &&
                    (!m_prefab.dirty || SavePrefab()) &&
                    (!m_ecotopes.dirty() || m_ecotopes.save()) && (!TourDirty() || SaveTour())) {
                    ImGui::CloseCurrentPopup();
                    RequestClose();
                } else
                    Log("Exit canceled. Check the document for save errors.");
            }
            ImGui::SameLine();
            if (ImGui::Button("Discard", ImVec2(90, 0))) {
                m_discardOnExit = true;
                ImGui::CloseCurrentPopup();
                RequestClose();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0)))
                ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    DrawRecoverDialog();
    if (m_showTerrainDialog)
        ImGui::OpenPopup("Create Terrain");
    // m_showTerrainDialog stays true while the modal is up (the dialog
    // clears it on Create/Cancel); OpenPopup is idempotent.
    DrawCreateTerrainDialog();
    // Blocking task window (cook / bake / publish progress): drawn last
    // so its modal sits on top of every other popup.
    DrawTaskWindow();
    // (The startup project dialog is RETIRED with the editor/launcher
    // split: EditorLauncher owns project selection; the editor boots
    // straight into the --project pick.)
}

// Compact, icon-led authoring toolbar. Tool actions reuse the editor's
// existing selection/gizmo/mode commands, preserving keyboard shortcuts.
void EditorApp::DrawToolTabs(ui::Rect bar) {
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowPos(ImVec2(bar.x, bar.y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(bar.w, bar.h), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(9.0f, 4.0f));
    if (!ImGui::Begin("##toptoolbar",
                      nullptr,
                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav)) {
        ImGui::End();
        ImGui::PopStyleVar();
        return;
    }
    // Each caption belongs to its own button hitbox, not a detached
    // keyboard-legend row. This also keeps tooltips on the whole tool.
    using A = PaletteAction;
    using I = IconType;
    const auto nextSelection = NextSelectionAction();
    using C = tour::worldmap::Command;
    using T = tour::worldmap::Tool;
    enum class Local {
        Palette,
        Transform,
        Map,
        Scene,
        Channels,
        Source,
        Resize,
        Exchange,
        Left,
        Right
    };
    bool exchange = false;
    struct ToolbarItem {
        A action;
        I icon;
        const char* text;
        bool active = false;
        bool group = false;
        Local local = Local::Palette;
        C command = C::None;
        const char* help = "";
        const char* disabled = nullptr;
    };
    const bool map = m_showWorldMapPanel && m_worldMapVisible;
    const bool channels = MapChannels();
    const auto& state = channels ? m_ecotopes.mapState() : m_map;
    const bool painting = ChannelHistory();
    std::array<ToolbarItem, 24> storage{};
    size_t count = 0;
    auto add = [&](ToolbarItem item) {
        IM_ASSERT(count < storage.size());
        storage[count++] = item;
    };
    add({A::Save, I::ToolSave, "Save"});
    add({A::Undo, I::ToolUndo, "Undo"});
    add({A::Redo, I::ToolRedo, "Redo"});
    if (map) {
        add({A::Count,
             I::Scene,
             "Scene",
             !channels,
             true,
             Local::Scene,
             C::None,
             "Show the scene map"});
        add({A::Count,
             I::Env,
             "Channels",
             channels,
             false,
             Local::Channels,
             C::None,
             "Paint ecotopes, density and coverage"});
        if (channels)
            add({A::Count,
                 I::Folder,
                 "Source",
                 false,
                 false,
                 Local::Source,
                 C::None,
                 "Choose a terrain source"});
        if (m_landscape.loaded())
            add({A::Count,
                 I::ToolScale,
                 "Resize",
                 false,
                 false,
                 Local::Resize,
                 C::None,
                 "Resize World"});
        const auto cmd = [&](C op,
                             const char* text,
                             const char* help,
                             bool active = false,
                             bool group = false,
                             const char* why = nullptr) {
            add({A::Count,
                 op == C::Paint ? I::Brush : I::Count,
                 text,
                 active,
                 group,
                 Local::Map,
                 op,
                 help,
                 why});
        };
        cmd(C::Fit, "Fit", "Frame the entire map", false, true);
        cmd(C::Local, "Local", "Frame the area around the camera");
        cmd(C::Follow, "Follow", "Follow the active camera", state.view.follow);
        cmd(C::Layers, "Layers", "Choose visible map layers");
        cmd(C::Location, "Go to", "Center on coordinates, a pin or an authored location");
        cmd(C::Navigate, "Pan", "Navigate or aim the camera", state.tool == T::Navigate, true);
        cmd(C::Pin, "Pin", "Place a marker", state.tool == T::Pin);
        cmd(C::Ruler, "Ruler", "Measure distance and elevation", state.tool == T::Ruler);
        cmd(C::Paint,
            "Paint",
            "Edit the map with the Inspector brush",
            state.tool == T::Sculpt,
            false,
            m_mapHasTerrain ? nullptr : "Open a terrain source first");
        cmd(C::Clear,
            "Clear",
            "Remove the pin and ruler",
            false,
            false,
            state.pin || state.start ? nullptr : "No pin or ruler");
    } else if (BrushActive()) {
        add({A::ToggleTerrainBrush, I::BrushStroke, "Sculpt", m_tool == Tool::Sculpt, true});
        add({A::ToggleScatterBrush, I::BrushPoints, "Scatter", m_tool == Tool::Scatter});
        add({A::PaintWorldChannels, I::Env, "Channels", m_tool == Tool::Channels});
        if (m_tool == Tool::Scatter)
            add({A::OpenPlacementGraph, I::BrushTrees, "Graph", m_placement.showGraph, true});
        add({A::ShowWorldMap, I::Scene, "Map", false, true});
        add({A::Brush, I::BrushInactive, "Off (B)", true});
    } else {
        add({A::ShowAssets, I::Folder, "Assets", false, true});
        add({nextSelection, I::ToolObject, SelModeName(m_selMode), m_tool == Tool::Select, true});
        add({A::FrameSelection, I::ToolFrame, "Frame"});
        add({A::ClearSelection, I::ToolClear, "Clear"});
        constexpr I icons[] = {I::ToolMove, I::ToolRotate, I::ToolScale};
        constexpr const char* names[] = {"Move", "Rotate", "Scale"};
        const auto mode = size_t(m_gizmoMode);
        add({A::Count,
             icons[mode],
             names[mode],
             m_tool == Tool::Select || m_tool == Tool::Transpose,
             true,
             Local::Transform,
             C::None,
             "Click or press G to cycle. W move, E rotate, R scale.",
             m_gizmoDragging || m_transposeDrag ? "Finish the drag first" : nullptr});
        add({A::Transpose, I::ToolTranspose, "Transpose", m_tool == Tool::Transpose});
        if (m_mode == EditorMode::Lighting) {
            add({A::CreatePointLight, I::Light, "Point", false, true});
            add({A::CreateSpotLight, I::Spot, "Spot"});
            add({A::ShowGi, I::GI, "Probes"});
        } else
            add({A::Brush, I::Brush, "Brush", false, true});
        add({A::ModeLayout, I::ToolLayout, "Layout", m_mode == EditorMode::Layout, true});
        add({A::ModeLighting, I::ToolLighting, "Light", m_mode == EditorMode::Lighting});
    }
    if (m_landscape.loaded() && (map || (BrushActive() && m_tool != Tool::Scatter)))
        add({A::Count,
             I::Terrain,
             "Exchange",
             false,
             true,
             Local::Exchange,
             C::None,
             "Terrain exchange with Photoshop or a file"});
    add({A::Count,
         I::Count,
         "Left",
         false,
         true,
         Local::Left,
         C::None,
         m_showLeftSide ? "Collapse the left panels" : "Restore the left panels"});
    add({A::Count,
         I::Count,
         "Right",
         false,
         false,
         Local::Right,
         C::None,
         m_showRightSide ? "Collapse the right panels" : "Restore the right panels"});
    const auto tools = std::span(storage).first(count);

    const auto origin = ImGui::GetCursorScreenPos();
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x);
    const float caption = ImGui::GetFontSize() * .88f;
    const float button =
        std::max(68.f, ImGui::GetFont()->CalcTextSizeA(caption, FLT_MAX, 0.f, "Transpose").x + 8.f);
    const float height = bar.h - 10;
    const auto slots = ui::ToolbarSlots({origin.x, origin.y, width, height});
    auto* dl = ImGui::GetWindowDrawList();
    const auto tip = [](A action) -> const ui::PaletteCommand& {
        for (const auto& c : ui::kPaletteCommands)
            if (action == c.action)
                return c;
        IM_ASSERT(false);
        return ui::kPaletteCommands[0];
    };
    auto dispatch = [&](const ToolbarItem& t, bool menu) {
        const bool local = t.local != Local::Palette;
        const auto* c = local ? nullptr : &tip(t.action);
        const bool cycle = t.action == nextSelection;
        const char* why = local ? t.disabled : CommandUnavailable(t.action);
        const char* title = c ? c->name : t.text;
        const char* help = c ? c->detail : t.help;
        if (painting && t.action == A::Save)
            title = "Save shared terrain source";
        if (painting && (t.action == A::Undo || t.action == A::Redo))
            help = "Edit the history of the active terrain source.";
        bool clicked = false;
        const bool transform = t.local == Local::Transform;
        ImGui::PushID(transform ? "##transform" : cycle ? "##selection" : t.text);
        if (menu)
            clicked = ImGui::MenuItem(title, c ? c->shortcut : nullptr, t.active, !why);
        else {
            ImGui::BeginDisabled(why != nullptr);
            clicked = ImGui::InvisibleButton("##tool", {button, height});
            const auto lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
            const auto fg = ImGui::GetColorU32(t.active ? ImGuiCol_CheckMark : ImGuiCol_Text);
            if (t.active || ImGui::IsItemHovered()) {
                dl->AddRectFilled(
                    lo,
                    hi,
                    ImGui::GetColorU32(t.active ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered),
                    3);
                if (t.active)
                    dl->AddLine({lo.x, hi.y - 1},
                                {hi.x, hi.y - 1},
                                ImGui::GetColorU32(ImGuiCol_CheckMark),
                                2);
            }
            const float cx = (lo.x + hi.x) * .5f, cy = lo.y + 14;
            I icon = t.icon;
            if (!t.active && icon == I::Brush)
                icon = I::BrushInactive;
            if (!t.active && icon == I::ToolTranspose)
                icon = I::TransposeInactive;
            const auto tex = icon == I::Count ? ImTextureID{} : m_icons[size_t(icon)].imgui;
            if (t.local == Local::Left || t.local == Local::Right)
                ui::DrawSideIcon(*dl, cx, cy, fg, t.local == Local::Right);
            else if (t.local == Local::Map && t.command != C::Paint)
                ui::DrawMapIcon(*dl, cx, cy, fg, t.command);
            else if (cycle) {
                // An isometric cube, with the entire object, one face or
                // the near corner highlighted at the current selection level.
                const ImVec2 a{cx, cy - 11}, b{cx + 10, cy - 6}, c0{cx, cy}, d{cx - 10, cy - 6};
                const ImVec2 e{cx - 10, cy + 5}, f{cx, cy + 11}, g{cx + 10, cy + 5};
                const ImU32 ink = IM_COL32(255, 215, 145, 255);
                if (m_selMode == SelMode::Mesh) {
                    dl->AddQuadFilled(a, b, c0, d, ink);
                    dl->AddQuadFilled(d, c0, f, e, IM_COL32(220, 154, 86, 255));
                    dl->AddQuadFilled(c0, b, g, f, IM_COL32(162, 100, 51, 255));
                } else if (m_selMode == SelMode::Face)
                    dl->AddQuadFilled(c0, b, g, f, ink);
                dl->AddQuad(a, b, c0, d, fg);
                dl->AddQuad(d, c0, f, e, fg);
                dl->AddQuad(c0, b, g, f, fg);
                if (m_selMode == SelMode::Vertex) {
                    dl->AddCircleFilled(c0, 4, IM_COL32(31, 35, 40, 255));
                    dl->AddCircleFilled(c0, 3, ink);
                }
            } else if (t.action == A::ToggleScatterBrush) {
                for (auto v : {ImVec2(-7, -6),
                               ImVec2(2, -8),
                               ImVec2(8, -2),
                               ImVec2(-2, 0),
                               ImVec2(-8, 6),
                               ImVec2(4, 7)})
                    dl->AddCircleFilled({cx + v.x, cy + v.y}, 2.4f, fg);
            } else if (t.action == A::ToggleTerrainBrush) {
                dl->AddTriangle({cx - 10, cy + 7}, {cx - 2, cy - 8}, {cx + 6, cy + 7}, fg, 1.8f);
                dl->AddLine({cx + 2, cy - 1}, {cx + 5, cy - 5}, fg, 1.8f);
                dl->AddLine({cx + 5, cy - 5}, {cx + 11, cy + 7}, fg, 1.8f);
                dl->AddLine({cx + 11, cy + 7}, {cx + 6, cy + 7}, fg, 1.8f);
            } else if (t.local == Local::Channels || t.action == A::PaintWorldChannels) {
                for (int n = -1; n <= 1; ++n) {
                    const float y = cy + n * 7.f, knob = cx + (n == 0 ? 5.f : -4.f);
                    dl->AddLine({cx - 10, y}, {cx + 10, y}, fg, 1.5f);
                    dl->AddCircleFilled({knob, y}, 2.75f, fg);
                }
            } else if (tex) {
                dl->AddImage(tex, {cx - 11, cy - 11}, {cx + 11, cy + 11}, {0, 0}, {1, 1}, fg);
            } else if (t.action == A::Save) {
                dl->AddRect({cx - 9, cy - 9}, {cx + 9, cy + 9}, fg, 2, 0, 1.8f);
                dl->AddRectFilled({cx - 5, cy - 9}, {cx + 5, cy - 3}, fg);
                dl->AddRect({cx - 5, cy + 1}, {cx + 5, cy + 9}, fg);
            } else if (t.action == A::Undo || t.action == A::Redo) {
                const float d = t.action == A::Undo ? 1.f : -1.f;
                dl->PathLineTo({cx - 6 * d, cy - 4});
                dl->PathBezierCubicCurveTo(
                    {cx + 9 * d, cy - 6}, {cx + 10 * d, cy + 2}, {cx + 6 * d, cy + 8});
                dl->PathStroke(fg, 0, 2);
                dl->AddTriangleFilled(
                    {cx - 10 * d, cy - 4}, {cx - 3 * d, cy - 10}, {cx - 3 * d, cy + 2}, fg);
            } else if (t.icon != I::Count) {
                DrawAssetIconFallback(dl, {cx - 11, cy - 11}, 22, t.icon);
            }
            if (cycle || transform) {
                // Both cycle buttons keep one stable hit target and show the current mode.
                const ImVec2 mark{hi.x - 11.f, lo.y + 10.f};
                dl->PathArcTo(mark, 4.f, .2f, 4.9f, 12);
                dl->PathStroke(fg, 0, 1.3f);
                dl->AddTriangleFilled(
                    {mark.x + 4, mark.y - 4}, {mark.x, mark.y - 7}, {mark.x, mark.y - 1}, fg);
            }
            auto* font = ImGui::GetFont();
            const auto size = font->CalcTextSizeA(caption, FLT_MAX, 0.f, t.text);
            dl->AddText(font, caption, {cx - size.x * .5f, hi.y - size.y - 2}, fg, t.text);
            ImGui::EndDisabled();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::BeginTooltip();
            if (cycle)
                ImGui::Text("Selection: %s. Next: %s", t.text, title);
            else if (transform)
                ImGui::Text("Transform: %s. Next: %s",
                            t.text,
                            m_gizmoMode == GizmoMode::Translate ? "Rotate"
                            : m_gizmoMode == GizmoMode::Rotate  ? "Scale"
                                                                : "Move");
            else
                ImGui::TextUnformatted(title);
            if (c && *c->shortcut) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", c->shortcut);
            }
            ImGui::TextDisabled("%s", why ? why : help);
            ImGui::EndTooltip();
        }
        ImGui::PopID();
        if (!clicked)
            return;
        switch (t.local) {
        case Local::Palette:
            RunCommandPaletteAction(t.action);
            break;
        case Local::Transform:
            ModalGizmoCycle();
            break;
        case Local::Map:
            m_mapCommand = t.command;
            if (t.command == C::Paint)
                ShowBrushInspector();
            break;
        case Local::Scene:
            SelectMapSource(false);
            break;
        case Local::Channels:
            SelectMapSource(true);
            break;
        case Local::Exchange:
            exchange = true;
            break;
        case Local::Resize:
            m_ecotopes.requestResize = true;
            break;
        case Local::Source:
            m_ecotopes.toggleSource();
            break;
        case Local::Left:
            m_showLeftSide = !m_showLeftSide;
            break;
        case Local::Right:
            m_showRightSide = !m_showRightSide;
            break;
        }
    };
    float x = slots.tools.x;
    size_t i = 0;
    for (; i < std::size(tools); ++i) {
        const auto& t = tools[i];
        const float gap = t.group ? 11 : i ? 2 : 0;
        if (x + gap + button > slots.tools.x + slots.tools.w)
            break;
        if (t.group)
            dl->AddLine({x + 5, origin.y + 6},
                        {x + 5, origin.y + height - 6},
                        ImGui::GetColorU32(ImGuiCol_Separator));
        ImGui::SetCursorScreenPos({x + gap, origin.y});
        dispatch(t, false);
        x += gap + button;
    }
    const float y = origin.y + (height - 31) * .5f;
    if (i < std::size(tools)) {
        ImGui::SetCursorScreenPos({slots.more.x, y});
        if (ImGui::Button("...", {slots.more.w, 31}))
            ImGui::OpenPopup("##more_tools");
        ImGui::SetItemTooltip("More tools");
        if (ImGui::BeginPopup("##more_tools")) {
            for (size_t j = i; j < std::size(tools); ++j) {
                if (j > i && tools[j].group)
                    ImGui::Separator();
                dispatch(tools[j], true);
            }
            ImGui::EndPopup();
        }
    }
    const auto search = slots.search;
    if (!map && i == std::size(tools) && search.x - x >= 192.f) {
        ImGui::SetCursorScreenPos({x + 12.f, y});
        const auto mode = m_viewports[0].viewMode;
        char label[80];
        if (mode == ViewMode::Unlit || mode == ViewMode::MatCap || mode == ViewMode::Lods)
            std::snprintf(
                label, sizeof(label), "%s   %.0f%%", ViewModeName(mode), m_unlitScale * 100.f);
        else
            std::snprintf(label, sizeof(label), "View   %s", ViewModeName(mode));
        ImGui::SetNextItemWidth(172.f);
        ImGui::SetNextWindowSizeConstraints(
            {std::min(460.f, ImGui::GetMainViewport()->WorkSize.x), 0.f},
            {FLT_MAX, ImGui::GetMainViewport()->WorkSize.y * .83f});
        if (ImGui::BeginCombo("##preview", label, ImGuiComboFlags_HeightLargest)) {
            DrawPreviewSettings();
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("Primary viewport   F1 lit / F2 unlit editing");
    }
    ImGui::SetCursorScreenPos({search.x, y});
    if (ImGui::InvisibleButton("##find_command", {search.w, 31}))
        m_commandPaletteRequest = true;
    dl->AddRectFilled(
        {search.x, y},
        {search.x + search.w, y + 31},
        ImGui::GetColorU32(ImGui::IsItemHovered() ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg),
        4);
    const auto ink = ImGui::GetColorU32(ImGuiCol_Text);
    dl->AddCircle({search.x + 14, y + 13}, 5, ink, 16, 1.5f);
    dl->AddLine({search.x + 18, y + 17}, {search.x + 23, y + 22}, ink, 1.5f);
    if (search.w >= 110)
        dl->AddText({search.x + 31, y + 7}, ink, search.w > 200 ? "Find command" : "Commands");
    if (search.w > 200)
        dl->AddText(
            {search.x + search.w - 64, y + 7}, ImGui::GetColorU32(ImGuiCol_CheckMark), "Ctrl+K");
    ImGui::SetItemTooltip("Command palette  (Ctrl+K or Ctrl+Shift+P)");
    if (exchange)
        ImGui::OpenPopup("Terrain exchange");
    const auto* host = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(host->GetCenter(), ImGuiCond_Always, {.5f, .5f});
    ImGui::SetNextWindowSize({std::min(560.f, host->Size.x * .95f), 0}, ImGuiCond_Always);
    bool show = true;
    if (ImGui::BeginPopupModal("Terrain exchange", &show, ImGuiWindowFlags_AlwaysAutoResize)) {
        DrawTerrainExchange();
        DrawTerrainCopyStatus();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::Button("Close"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void EditorApp::DrawSaveDialog() {
    namespace fs = std::filesystem;
    ui::PrepareSystemModal(ImVec2(620, 420), ImGuiCond_FirstUseEver);
    if (!ImGui::BeginPopupModal("Save tour as", nullptr, ui::kSystemModalFlags))
        return;
    auto closeDlg = [&]() {
        m_saveBrowseDir.clear();
        m_saveBrowseSel.clear();
        ImGui::CloseCurrentPopup();
    };
    if (ui::SystemModalCloseRequested()) {
        closeDlg();
        ImGui::EndPopup();
        return;
    }
    if (m_saveBrowseDir.empty()) {
        // First frame: start from the target field's parent dir.
        std::error_code ec;
        fs::path d = fs::path(m_savePathBuf).parent_path();
        if (d.empty())
            d = fs::current_path(ec);
        if (!fs::is_directory(d, ec))
            d = ".";
        m_saveBrowseDir = d.string();
    }
    ImGui::InputText("##savepath", m_savePathBuf, sizeof(m_savePathBuf));
    ImGui::SameLine();
    if (ImGui::Button("Up")) {
        std::error_code ec;
        fs::path p(m_saveBrowseDir);
        if (p.has_parent_path()) {
            fs::path up = p.parent_path();
            if (fs::is_directory(up, ec))
                m_saveBrowseDir = up.string();
        }
        m_saveBrowseSel.clear();
    }
    ImGui::TextDisabled("%s", m_saveBrowseDir.c_str());
    ImGui::BeginChild("##savebrowse", ImVec2(0, -60), true);
    {
        std::error_code ec;
        std::vector<fs::directory_entry> dirs, files;
        for (fs::directory_iterator it(m_saveBrowseDir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const fs::directory_entry& e = *it;
            if (e.is_directory(ec))
                dirs.push_back(e);
            else if (e.is_regular_file(ec) && e.path().extension() == ".tour")
                files.push_back(e);
        }
        auto byName = [](const fs::directory_entry& a, const fs::directory_entry& b) {
            return a.path().filename().string() < b.path().filename().string();
        };
        std::sort(dirs.begin(), dirs.end(), byName);
        std::sort(files.begin(), files.end(), byName);
        if (ImGui::Selectable("[..]", false, ImGuiSelectableFlags_AllowDoubleClick)) {
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                fs::path p(m_saveBrowseDir);
                if (p.has_parent_path()) {
                    fs::path up = p.parent_path();
                    if (fs::is_directory(up, ec))
                        m_saveBrowseDir = up.string();
                }
                m_saveBrowseSel.clear();
            }
        }
        char label[512];
        for (auto& d : dirs) {
            const std::string name = d.path().filename().string();
            std::snprintf(label, sizeof(label), "[%s]", name.c_str());
            if (ImGui::Selectable(label, false, ImGuiSelectableFlags_AllowDoubleClick)) {
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    m_saveBrowseDir = d.path().string();
                    m_saveBrowseSel.clear();
                }
            }
        }
        for (auto& f : files) {
            const std::string full = f.path().string();
            const std::string name = f.path().filename().string();
            const bool sel = (m_saveBrowseSel == full);
            if (ImGui::Selectable(name.c_str(), sel, ImGuiSelectableFlags_AllowDoubleClick)) {
                m_saveBrowseSel = full;
                std::snprintf(m_savePathBuf, sizeof(m_savePathBuf), "%s", full.c_str());
            }
            if (sel)
                ImGui::SetItemDefaultFocus();
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                if (SaveTourTo(full))
                    Log("Tour saved: " + full);
                closeDlg();
                ImGui::EndChild();
                ImGui::EndPopup();
                return;
            }
        }
    }
    ImGui::EndChild();
    ImGui::TextDisabled(
        "%s", m_saveBrowseSel.empty() ? "type a name or pick a file" : m_saveBrowseSel.c_str());
    if (ImGui::Button("Save")) {
        std::string target = m_saveBrowseSel.empty() ? std::string(m_savePathBuf) : m_saveBrowseSel;
        if (!target.empty()) {
            if (fs::path(target).extension() != ".tour")
                target += ".tour";
            if (SaveTourTo(target))
                Log("Tour saved: " + target);
        }
        closeDlg();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        closeDlg();
    ImGui::EndPopup();
}

std::string EditorApp::ResolveVfsRoot() const {
    // Prefer the content dir the current scene came from, else ./content.
    // The CANONICAL HOST PATH drives the marker walk (m_gltfHostPath — the
    // file that actually loaded, GUID-resolved on tour opens): the recorded
    // identity (m_gltfPath) can be a project-RELATIVE "content/models/..."
    // on tour-opened scenes, whose relative root then resolved against the
    // editor CWD (the build dir) instead of the project (same defect the
    // cook's contentDir walk had — see CookToPak).
    const std::string identity = !m_gltfHostPath.empty() ? m_gltfHostPath : m_gltfPath;
    std::string posix = identity;
    for (char& c : posix)
        if (c == '\\')
            c = '/';
    if (const size_t at = posix.find("content/"); at != std::string::npos && !identity.empty())
        return posix.substr(0, at + 7); // keep trailing "content/"
    std::error_code ec;
    if (std::filesystem::is_directory("content", ec))
        return "content";
    return ".";
}

} // namespace editor

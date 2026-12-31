// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_brush_trace.h"
#include "editor_project_box.h"
#include "editor_sculpt.h"
#include "editor_tcp_pixels.h"
#include "editor_transform_trs.h"
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <SDL3/SDL_filesystem.h>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>

namespace editor {
namespace {
tcp::Triple xyz(glm::vec3 v) {
    return {v.x, v.y, v.z};
}

tcp::View viewName(ViewMode mode) {
    using tcp::View;
    switch (mode) {
    case ViewMode::Lit:
        return View::Lit;
    case ViewMode::Unlit:
        return View::Unlit;
    case ViewMode::MatCap:
        return View::MatCap;
    case ViewMode::Meshlets:
        return View::Meshlets;
    case ViewMode::Cascades:
        return View::Cascades;
    case ViewMode::Lods:
        return View::Lods;
    case ViewMode::VertexColors:
        return View::Colors;
    case ViewMode::Uv0:
        return View::Uv0;
    case ViewMode::Uv1:
        return View::Uv1;
    case ViewMode::Pom:
        return View::Pom;
    case ViewMode::Baked:
        return View::Baked;
    case ViewMode::FlatUv0:
        return View::FlatUv0;
    case ViewMode::FlatUv1:
        return View::FlatUv1;
    }
    return View::Current;
}

template <size_t N> bool copyLabel(std::array<char, N>& dst, std::string_view text) {
    const auto count = std::min(text.size(), N - 1);
    std::copy_n(text.begin(), count, dst.begin());
    dst[count] = 0;
    return count < text.size();
}
} // namespace

// Queries run at the same document boundary as edits. Only owned, bounded
// values go back to the socket worker, never a world pointer or asset path.
tcp::Result EditorApp::TcpInspect(const tcp::Action& a) {
    using tcp::Verb;
    using tcp::View;
    const auto& p = a.points;
    tcp::Result result;
    result.scene = m_tcpScene;
    if (a.verb == Verb::Memory) {
        result.data = ReadGpuMemory(a.uploadsOnly);
        return result;
    }
    if (a.verb == Verb::Graph || a.verb == Verb::Wire || a.verb == Verb::Knob ||
        a.verb == Verb::Source || a.verb == Verb::Prototype) {
        const auto* graph = m_placement.current();
        if (!graph)
            return {"no_graph"};
        if (a.verb == Verb::Graph) {
            if (a.moveGraph && a.moveGraph != m_placement.active)
                return {"stale_graph"};
            auto& out = result.data.emplace<tcp::GraphInfo>();
            out.graph = m_placement.active;
            using Op = tcp::Action::GraphOp;
            auto id = uint32_t(a.cursor);
            if (a.graphOp == Op::Add || a.graphOp == Op::Insert) {
                auto desired = placement::NodeKind::Count;
                for (int k = 0; k < int(placement::NodeKind::Count); ++k) {
                    const auto kind = placement::NodeKind(k);
                    std::string_view name = placement::NodeKindName(kind);
                    if (name.starts_with("placement."))
                        name.remove_prefix(10);
                    if (name == a.term.data()) {
                        desired = kind;
                        break;
                    }
                }
                if (desired == placement::NodeKind::Count)
                    return {"invalid_kind"};
                if (a.graphOp == Op::Add) {
                    id = m_placement.placeNode(desired, {p[0], p[1]});
                    if (!id)
                        return {"invalid_node"};
                } else {
                    const auto* edge = graph->inputLink(id, a.wire.input.data());
                    if (!edge || !m_placement.insertField(edge->id, desired))
                        return {"invalid_insertion"};
                    id = uint32_t(m_placement.selected);
                }
                out.changed = true;
            } else if (a.graphOp == Op::Preview) {
                if (!m_placement.setFieldView(id ? int(id) : -1))
                    return {"unavailable_field"};
            }
            out.preview = m_placement.preview.viewNode;
            auto it = id ? graph->nodes.find(id) : graph->nodes.begin();
            if (it == graph->nodes.end()) {
                if (a.cursor)
                    return {"invalid_cursor"};
                return result;
            }
            const auto names = [](const auto& pins) {
                std::string list;
                for (const auto& pin : pins) {
                    if (!list.empty())
                        list += ',';
                    list += pin.name;
                }
                return list.empty() ? "none" : list;
            };
            const auto kind = it->second.kind;
            out.node = it->first;
            if (a.graphOp == Op::Expose || a.graphOp == Op::Hide) {
                const auto* type = placement::PlacementType(kind);
                if (!type || kind == placement::NodeKind::RayWorld ||
                    !type->findKnob(a.term.data()))
                    return {"invalid_knob"};
                const bool enabled = a.graphOp == Op::Expose;
                if (it->second.exposes(a.term.data()) != enabled) {
                    if (!m_placement.exposeKnob(id, a.term.data(), enabled))
                        return {"inactive_knob"};
                    SetTourDirty(true);
                    out.changed = true;
                }
            } else if (a.graphOp == Op::Bundle) {
                const auto edit = m_placement.editRayBundle(out.node, a.term.data());
                if (edit == placement::KnobEdit::Invalid)
                    return {"invalid_bundle"};
                out.changed = edit == placement::KnobEdit::Changed;
            } else if (a.graphOp == Op::Move) {
                out.changed = m_placement.moveNode(out.node, {p[0], p[1]}, true);
            }
            if (out.changed)
                AutosaveTour();
            out.x = it->second.pos[0];
            out.y = it->second.pos[1];
            out.type = placement::NodeKindName(kind);
            out.inputs = names(placement::NodeInputs(kind));
            out.outputs = names(placement::NodeOutputs(kind));
            if (++it != graph->nodes.end())
                out.next = it->first;
            return result;
        }
        if (a.verb == Verb::Prototype) {
            using placement::PrototypeAction;
            using tcp::PrototypeOp;
            const auto& request = a.prototype;
            if (request.graph != m_placement.active)
                return {"stale_graph"};
            const auto* node = graph->find(request.node);
            if (!node || node->kind != placement::NodeKind::Prototypes)
                return {"invalid_node"};
            const auto rows = node->s.size();
            if (!rows || rows > placement::kPrototypeRows || node->f.size() != 2 + 2 * rows)
                return {"invalid_graph"};
            if (request.row >= rows)
                return {"invalid_row"};
            if ((request.op == PrototypeOp::Add && rows == placement::kPrototypeRows) ||
                (request.op == PrototypeOp::Remove && rows == 1))
                return {"row_limit"};
            auto& out = result.data.emplace<tcp::PrototypeInfo>();
            out.request = request;
            if (request.op != PrototypeOp::Get) {
                const auto op = request.op == PrototypeOp::Add      ? PrototypeAction::Add
                                : request.op == PrototypeOp::Remove ? PrototypeAction::Remove
                                                                    : PrototypeAction::Set;
                const auto edit =
                    m_placement.editPrototype(request.node, op, request.row, {p[0], p[1]});
                if (edit == placement::KnobEdit::Invalid)
                    return {"invalid_value"};
                out.changed = edit == placement::KnobEdit::Changed;
                if (out.changed)
                    AutosaveTour();
            }
            out.rows = uint32_t(node->s.size());
            out.request.row =
                request.op == PrototypeOp::Add ? out.rows - 1 : std::min(request.row, out.rows - 1);
            out.weight = node->f[2 + 2 * out.request.row];
            out.radius = node->f[3 + 2 * out.request.row];
            return result;
        }
        if (a.verb == Verb::Source) {
            using tcp::SourceKind;
            const auto& s = a.source;
            if (s.graph != m_placement.active)
                return {"stale_graph"};
            const auto* node = graph->find(s.node);
            if (!node || node->kind != placement::NodeKind::Terrain)
                return {"invalid_node"};
            auto& out = result.data.emplace<tcp::SourceInfo>();
            out.source = s;
            if (s.kind != SourceKind::Current) {
                const int id = s.kind == SourceKind::Analytic ? -1
                               : s.kind == SourceKind::Scene  ? placement::kSceneTerrain
                                                              : int(s.group);
                if (!PlacementSourceAvailable(id))
                    return {"missing_source"};
                const auto edit = m_placement.bindTerrain(s.node, id);
                if (edit == placement::KnobEdit::Invalid)
                    return {"busy"};
                out.changed = edit == placement::KnobEdit::Changed;
                if (out.changed)
                    AutosaveTour();
            }
            const auto id = node->terrainSource();
            out.source.kind = id < 0                           ? SourceKind::Analytic
                              : id == placement::kSceneTerrain ? SourceKind::Scene
                                                               : SourceKind::Group;
            if (out.source.kind == SourceKind::Group)
                out.source.group = uint32_t(id);
            out.available = PlacementSourceAvailable(id);
            return result;
        }
        if (a.verb == Verb::Knob) {
            const auto& k = a.knob;
            if (k.graph != m_placement.active)
                return {"stale_graph"};
            const auto* node = graph->find(k.node);
            const auto* type = node ? placement::PlacementType(node->kind) : nullptr;
            if (!type)
                return {"invalid_node"};
            auto& out = result.data.emplace<tcp::KnobInfo>();
            out.knob = k;
            if (node->terrainSource() >= 0) {
                if (k.name[0])
                    return {"inactive_knob"};
                return result;
            }
            if (!k.name[0]) {
                for (const auto& knob : type->knobs) {
                    if (!out.names.empty())
                        out.names += ',';
                    out.names += knob.name;
                }
                return result;
            }
            const auto* def = type->findKnob(k.name.data());
            if (!def)
                return {"invalid_knob"};
            if (k.count) {
                if (k.count != def->width())
                    return {"invalid_value"};
                const auto value = placement::DecodeKnob(*def, {p[0], p[1], p[2]});
                if (!value)
                    return {"invalid_value"};
                const auto change = m_placement.editKnob(k.node, def->name, *value);
                if (change == placement::KnobEdit::Invalid)
                    return {"invalid_value"};
                out.changed = change == placement::KnobEdit::Changed;
                if (out.changed)
                    AutosaveTour();
            }
            const auto value = placement::ReadKnob(*node, def->name);
            if (!value)
                return {"invalid_value"};
            out.knob.count = unsigned(def->width());
            out.step = def->step;
            out.min = def->min;
            out.max = def->max;
            switch (def->type) {
            case dg::KnobType::Float:
                out.type = "float";
                out.values[0] = std::get<float>(*value);
                break;
            case dg::KnobType::Vec2: {
                out.type = "vec2";
                const auto v = std::get<placement::Float2>(*value);
                out.values = {v[0], v[1]};
                break;
            }
            case dg::KnobType::Vec3:
                out.type = "vec3";
                out.values = std::get<placement::Float3>(*value);
                break;
            case dg::KnobType::Integer:
                out.type = "int";
                out.values[0] = float(std::get<int>(*value));
                break;
            case dg::KnobType::IVec2: {
                out.type = "ivec2";
                const auto v = std::get<placement::Int2>(*value);
                out.values = {float(v[0]), float(v[1])};
                break;
            }
            }
            return result;
        }
        const auto& w = a.wire;
        if (w.graph != m_placement.active)
            return {"stale_graph"};
        auto& out = result.data.emplace<tcp::WireInfo>();
        out.wire = w;
        if (w.edit) {
            const auto change = m_placement.wire(w.to, w.input.data(), w.from, w.output.data());
            if (change == placement::WireEdit::InvalidPin)
                return {"invalid_pin"};
            if (change == placement::WireEdit::InvalidGraph)
                return {"invalid_graph"};
            out.changed = change == placement::WireEdit::Changed;
            if (out.changed)
                AutosaveTour();
        } else {
            const auto* target = graph->find(w.to);
            if (!target)
                return {"invalid_pin"};
            const auto inputs = placement::NodeInputs(target->kind);
            if (std::none_of(inputs.begin(), inputs.end(), [&](const auto& pin) {
                    return std::string_view(pin.name) == w.input.data();
                }))
                return {"invalid_pin"};
            if (const auto* link = graph->inputLink(w.to, w.input.data())) {
                if (link->fromPin.size() >= out.wire.output.size())
                    return {"invalid_pin"};
                out.wire.from = link->from;
                std::copy(link->fromPin.begin(), link->fromPin.end(), out.wire.output.begin());
            }
        }
        return result;
    }
    if (a.verb == Verb::Pin) {
        using tcp::Pin;
        auto& preview = m_placement.preview;
        if (a.pin == Pin::Clear)
            preview.clearTrace();
        else if (!preview.ok || preview.dirty)
            return {"not_ready"};
        else if (a.pin == Pin::Pick) {
            const auto& vp = m_viewports[0];
            const glm::vec2 size{vp.rect.w, vp.rect.h};
            if ((m_uiMode && !m_dockViewportVisible) || size.x < 40 || size.y < 40 ||
                vp.viewMode == ViewMode::FlatUv0 || vp.viewMode == ViewMode::FlatUv1)
                return {"no_viewport"};
            if (!m_placement.showOverlay)
                return {"no_overlay"};
            if (!preview.pin(
                    preview.viewportMarker(vp.viewProj, size, glm::vec2(p[0], p[1]) * size)))
                return {"no_marker"};
        } else if (a.pin == Pin::Map) {
            if (m_tool != Tool::Scatter || !BrushOnLandscape())
                return {"no_brush"};
            // A virtual map centered on the query, independent of panel layout.
            const glm::vec2 at(p[0], p[1]);
            const float pad = 8.f / p[2];
            if (!preview.pin(preview.mapMarker(at, p[2], at - pad, at + pad)))
                return {"no_marker"};
        } else if (a.pin == Pin::Id) {
            tour::StableID id;
            std::copy(a.stable.begin(), a.stable.end(), id.w);
            if (!preview.pin(preview.indexOf(id)))
                return {"no_marker"};
        } else if (a.pin == Pin::Rejected) {
            if (!preview.pinRejected(int(a.cursor)))
                return {"no_marker"};
        } else if (a.pin == Pin::Value) {
            if (!preview.traced() && preview.rejectedIndex() < 0)
                return {"no_trace"};
            const auto values = preview.traceValues();
            const auto slot = size_t(a.cursor);
            if (slot >= values.size())
                return {"invalid_cursor"};
            if (!std::isfinite(values[slot]))
                return {"invalid_value"};
            auto& out = result.data.emplace<tcp::PinValue>();
            std::copy_n(preview.traceId->w, out.stable.size(), out.stable.begin());
            out.slot = uint32_t(slot);
            out.total = uint32_t(values.size());
            const auto& nodes = preview.compiled.instrToNode;
            out.node = slot < nodes.size() ? nodes[slot] : -1;
            out.value = values[slot];
            return result;
        }
        auto& out = result.data.emplace<tcp::PinInfo>();
        if (preview.traceId) {
            auto& words = out.stable.emplace();
            std::copy_n(preview.traceId->w, words.size(), words.begin());
        }
        if (const auto* point = preview.traced()) {
            out.index = preview.picked;
            out.position = xyz(point->p);
            out.prototype = point->proto;
            out.candidate = point->candidate;
        } else if (const auto i = preview.rejectedIndex(); i >= 0) {
            const auto& sample = preview.rejected[size_t(i)];
            out.index = i;
            out.position = xyz(sample.p);
            out.candidate = sample.candidate;
            out.rejected = true;
            out.density = sample.rejectedDensity;
            out.threshold = tour::Random01(sample.id, tour::RandomChannel::Density);
        }
        return result;
    }
    if (a.verb == Verb::Gpu) {
        if (a.gpuFrame) {
            if (m_tcpGpuSnapshot.scene != m_tcpScene || a.gpuFrame != m_tcpGpuSnapshot.frame)
                return {"stale_frame"};
            if (uint64_t(a.cursor) >= m_tcpGpuPasses.size())
                return {"invalid_cursor"};
            result.data = m_tcpGpuPasses[size_t(a.cursor)];
            return result;
        }
        const auto& stamp = m_tcpGpuRetired;
        if (!m_swapchain || stamp.scene != m_tcpScene || !stamp.frame)
            return {"no_timing"};
        const auto gpu = m_swapchain->GetRetiredGpuTimings();
        if (!std::isfinite(gpu.frameMs) || gpu.frameMs <= 0.0)
            return {"no_timing"};
        // The RHI span expires on acquire. Only an explicit query copies
        // valid rows. Keep one snapshot and reject stale page requests.
        m_tcpGpuSnapshot = {};
        m_tcpGpuPasses.clear();
        m_tcpGpuPasses.reserve(gpu.passes.size());
        for (const auto& timer : gpu.passes) {
            if (!timer.valid || !std::isfinite(timer.milliseconds) || timer.milliseconds < 0)
                continue;
            const auto index = uint32_t(m_tcpGpuPasses.size());
            auto& row = m_tcpGpuPasses.emplace_back();
            row.frame = stamp.frame;
            row.index = index;
            row.ms = float(timer.milliseconds);
            row.truncated = copyLabel(row.name, timer.name);
        }
        m_tcpGpuSnapshot = stamp;
        result.data = tcp::GpuInfo{stamp.frame,
                                   m_frameCounter,
                                   viewName(stamp.mode),
                                   stamp.profile,
                                   stamp.scale,
                                   float(gpu.frameMs),
                                   uint32_t(m_tcpGpuPasses.size())};
        return result;
    }
    if (a.verb == Verb::RayScene) {
        if (!m_context)
            return {"not_ready"};
        using RayOp = tcp::Action::RayOp;
        if (a.rayOp != RayOp::Device) {
            if (a.rayOp != RayOp::Status && a.rayOp != RayOp::Stats && a.rayOp != RayOp::Ground) {
                if (a.mode != tcp::WorkMode::Active)
                    return {"active_required"};
                if (m_dragVp >= 0 || m_pending.active || m_gizmoDragging || m_transposeDrag)
                    return {"busy"};
                if (a.rayOp == RayOp::Save && !m_tcpConfig.projectWrites)
                    return {"project_read_only"};
                if (a.rayOp == RayOp::Set && !m_context->SupportsRayQueries())
                    return {"ray_queries_unavailable"};
                if (a.rayOp == RayOp::Set || a.rayOp == RayOp::Close)
                    SetRayInspection(a.rayOp == RayOp::Set ? &a.ray : nullptr);
                else if (const auto* error = HullAction(a.rayOp))
                    return {error};
            }
            auto info = RayInspectionStatus();
            info.statsOnly = a.rayOp == RayOp::Stats;
            info.groundOnly = a.rayOp == RayOp::Ground || a.rayOp == RayOp::RebuildGround;
            result.data = info;
            return result;
        }
        // Device-wide state. A ready scene may be retained by an editing
        // view that does not currently trace any rays.
        result.data = tcp::RaySceneInfo{m_frameCounter,
                                        m_context->RayTracingWorldRevision(),
                                        m_context->RayTracingTextureRevision(),
                                        m_context->TextureBindingRevision(),
                                        m_context->SupportsRayQueries(),
                                        m_context->SupportsOpacityMicromaps(),
                                        m_context->RayTracingWorldReady()};
        return result;
    }
    if (a.verb == Verb::Pacing) {
        if (!m_swapchain)
            return {"not_ready"};
        if (a.present) {
            SetPresentMode(smvk::PresentMode(*a.present));
            SetMaxFps(a.maxFps);
        }
        result.data = tcp::PacingInfo{unsigned(GetPresentMode()),
                                      unsigned(m_swapchain->GetActivePresentMode()),
                                      GetMaxFps(),
                                      GetFrameBudget() > 0,
                                      GetPresentMode() != m_swapchain->GetPresentMode()};
        return result;
    }
    if (a.verb == Verb::Preview) {
        // Edit the same session controls as DrawPreviewSettings. The
        // live view applies them at the next renderer boundary. Render
        // reports effective settings, which may differ in Lit or F5.
        using Finish = tour::TerrainMatCap::Finish;
        static_assert(int(Finish::Clay) == int(tcp::Finish::Clay) &&
                      int(Finish::Silver) == int(tcp::Finish::Silver) &&
                      int(Finish::Terracotta) == int(tcp::Finish::Terracotta));
        switch (a.preview) {
        case tcp::PreviewSetting::Current:
        case tcp::PreviewSetting::Passes:
            break;
        case tcp::PreviewSetting::Focus:
        case tcp::PreviewSetting::PickFocus:
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (a.preview == tcp::PreviewSetting::PickFocus &&
                !RequestPreviewFocus({p[0], p[1]}, p[2]))
                return {"focus_unavailable"};
            break;
        case tcp::PreviewSetting::Shadows:
        case tcp::PreviewSetting::SetShadows:
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (a.preview == tcp::PreviewSetting::SetShadows) {
                m_renderQuality.shadowMaps = tour::shadow_pages::Mode(a.viewSwitch);
                m_renderQuality.shadowPageMetres = p[0];
            }
            break;
        case tcp::PreviewSetting::PlacementLimit:
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            m_litPreview.placementLimit = a.channelBit;
            break;
        case tcp::PreviewSetting::Lit:
        case tcp::PreviewSetting::Pass: {
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (m_gizmoDragging || m_transposeDrag)
                return {"busy"};
            if (a.preview == tcp::PreviewSetting::Lit)
                SetLitPreview(DefaultLitPreview(p[0] != 0), true);
            else {
                if (a.viewSwitch >= std::size(viewSwitches))
                    return {"invalid_pass"};
                auto preview = m_litPreview;
                preview.*viewSwitches[a.viewSwitch].field = p[0] != 0;
                SetLitPreview(preview, false);
            }
            break;
        }
        case tcp::PreviewSetting::Quality:
            m_unlitScale = p[0];
            m_unlitDetail = p[1] != 0;
            break;
        case tcp::PreviewSetting::MatCap:
            m_matCap = {Finish(a.finish), p[0], p[1], m_matCap.water};
            break;
        case tcp::PreviewSetting::MapLayer:
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (m_brushPressed || m_mapPainting)
                return {"busy"};
            SelectMapSource(true);
            m_ecotopes.selectLayer(int(a.viewSwitch));
            break;
        case tcp::PreviewSetting::MatCapWater:
            m_matCap.water = p[0] != 0;
            break;
        case tcp::PreviewSetting::Grid:
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (m_gizmoDragging || m_transposeDrag)
                return {"busy"};
            m_showGrid = p[0] != 0;
            m_gridSize = p[1];
            m_gridExtent = uint32_t(p[2]);
            break;
        case tcp::PreviewSetting::Overlay:
            m_ecotopes.showOverlay = p[0] != 0;
            break;
        }
        result.data = tcp::PreviewInfo{
            m_unlitScale,
            m_unlitDetail,
            m_ecotopes.showOverlay,
            tcp::Finish(m_matCap.finish),
            m_matCap.angle,
            m_matCap.relief,
            m_showGrid,
            m_gridSize,
            m_gridExtent,
            m_litPreview,
            m_matCap.water,
            m_ecotopes.layerName(),
            a.preview == tcp::PreviewSetting::Passes || a.preview == tcp::PreviewSetting::Lit ||
                a.preview == tcp::PreviewSetting::Pass,
            a.preview == tcp::PreviewSetting::Focus || a.preview == tcp::PreviewSetting::PickFocus,
            m_focusPick.pending,
            m_focusPick.miss,
            m_renderQuality.dofFocusDistance,
            PreviewFocusRadius(),
            a.preview == tcp::PreviewSetting::Shadows ||
                a.preview == tcp::PreviewSetting::SetShadows,
            int(m_renderQuality.shadowMaps),
            m_renderQuality.shadowPageMetres};
        return result;
    }
    // World Map has its own painting mode, independent of the hidden 3D tool.
    const bool channelMap = a.verb == Verb::Brush && MapChannels();
    if (a.verb == Verb::Brush && a.setting >= tcp::BrushSetting::Presets) {
        using tcp::BrushSetting;
        const bool channels = channelMap || m_tool == Tool::Channels;
        const bool scatter = !channels && m_tool == Tool::Scatter;
        if (!channelMap && (!BrushActive() || !BrushOnLandscape()))
            return {"no_brush"};
        if ((channels && !m_ecotopes.bound(m_landscape.directory)) ||
            (scatter && !m_placement.current()))
            return {"not_ready"};
        result.tool = channels  ? tcp::Tool::Channels
                      : scatter ? tcp::Tool::Scatter
                                : tcp::Tool::Sculpt;
        if (a.setting == BrushSetting::Presets || a.setting == BrushSetting::Preset) {
            const auto kind = channels  ? brush::Kind::WorldChannels
                              : scatter ? brush::Kind::Scatter
                                        : brush::Kind::Terrain;
            const auto choices = brush::Choices(kind, SDL_GetBasePath());
            if (a.setting == BrushSetting::Presets) {
                if (a.cursor && uint64_t(a.cursor) >= choices.size())
                    return {"invalid_cursor"};
                auto& info = result.data.emplace<tcp::PresetInfo>();
                info.total = uint32_t(choices.size());
                if (info.total) {
                    copyLabel(info.name, std::next(choices.begin(), a.cursor)->first);
                    if (a.cursor + 1 < info.total)
                        info.next = uint32_t(a.cursor + 1);
                }
                return result;
            }
            const auto it = choices.find(a.presetName.data());
            if (it == choices.end())
                return {"unknown_preset"};
            if (!ApplyBrushPreset(it->second))
                return {"invalid_preset"};
        }
        auto& tip = channels ? m_ecotopes.liveBrush().tip : scatter ? m_scatterTip : m_terrainTip;
        auto& pen = scatter ? m_scatterPen : m_sculptPen;
        auto& strength = channels ? m_ecotopes.pressureStrength : pen.strength;
        auto& radius = channels ? m_ecotopes.pressureSize : pen.radius;
        auto& gesture = scatter ? m_scatterStroke : m_sculptStroke;
        if (a.setting == BrushSetting::Gesture) {
            if (channels)
                return {"wrong_tool"};
            gesture = brush::Stroke(a.tipIndex);
        } else if (a.setting == BrushSetting::Pressure) {
            strength = p[0] != 0;
            radius = p[1] != 0;
        } else if (a.setting == BrushSetting::Profile) {
            tip.profile = tour::brush::Profile(a.tipIndex);
        } else if (a.setting == BrushSetting::Alpha) {
            brush::SelectStencil(tip, tour::brush::Stencil(a.tipIndex));
        } else if (a.setting == BrushSetting::Depth) {
            if (scatter)
                return {"wrong_tool"};
            tip.depth = p[0];
            tip.imbed = p[1];
        } else if (a.setting == BrushSetting::Focus) {
            tip.focus = p[0];
        } else if (a.setting == BrushSetting::Orientation) {
            if (!tip.alpha && tip.stencil == tour::brush::Stencil::None &&
                (channels || scatter || m_paintOp != 4))
                return {"no_pattern"};
            tip.follow = p[0] != 0;
            tip.angle = p[1];
        } else if (a.setting == BrushSetting::Invert) {
            if (!tip.alpha && tip.stencil == tour::brush::Stencil::None)
                return {"no_pattern"};
            tip.invert = p[0] != 0;
        } else if (a.setting == BrushSetting::ResetTip) {
            tip = {};
        }
        constexpr const char* sculptOps[]{"raise", "lower", "flatten", "smooth", "rake"};
        constexpr const char* channelOps[]{"paint", "smooth", "restore"};
        const auto op = channels  ? channelOps[int(m_ecotopes.liveBrush().mode)]
                        : scatter ? (m_eraseScatter ? "erase" : "scatter")
                                  : sculptOps[m_paintOp];
        result.data = tcp::TipInfo{op,
                                   unsigned(tip.profile),
                                   tip.alpha ? 3u : unsigned(tip.stencil),
                                   strength,
                                   radius,
                                   tip.follow,
                                   tip.invert,
                                   bool(tip.texture),
                                   tip.focus,
                                   tip.angle,
                                   tip.depth,
                                   tip.imbed,
                                   channels ? 0u : unsigned(gesture)};
        return result;
    }
    if (a.verb == Verb::Brush && (channelMap || m_tool == Tool::Channels)) {
        using tcp::BrushSetting;
        using tcp::Channel;
        const auto* doc = m_ecotopes.bound(m_landscape.directory);
        if (!doc || (!channelMap && !BrushOnLandscape()))
            return {"not_ready"};
        auto& b = m_ecotopes.liveBrush();
        auto& c = b.channels;
        const auto layer = [&] {
            if ((c.ecotope > 0) + (c.density > 0) + (c.coverage > 0) != 1)
                return Channel::Mix;
            return c.ecotope > 0   ? Channel::Ecotope
                   : c.density > 0 ? Channel::Density
                                   : Channel::Coverage;
        };
        const auto target = [&]() -> float* {
            return layer() == Channel::Density    ? &c.densityTarget
                   : layer() == Channel::Coverage ? &c.coverageTarget
                                                  : nullptr;
        };
        switch (a.setting) {
        case BrushSetting::Elevation:
        case BrushSetting::Slope:
        case BrushSetting::Filters:
            if (a.setting == BrushSetting::Elevation) {
                if (a.filterOff)
                    b.filterHeight = false;
                else if (!m_ecotopes.setElevation(p[0], p[1]))
                    return {"bad_request"};
            } else if (a.setting == BrushSetting::Slope) {
                if (a.filterOff)
                    b.filterSlope = false;
                else if (!m_ecotopes.setSlope(p[0]))
                    return {"bad_request"};
            }
            result.data = tcp::ChannelFilters{b.filterHeight,
                                              b.filterSlope,
                                              b.low,
                                              b.high,
                                              b.slope,
                                              doc->meta.baseY,
                                              doc->meta.baseY + doc->meta.range};
            return result;
        case BrushSetting::Operation:
        case BrushSetting::Operations: {
            using tour::worldchannels::Surface;
            const auto channel = a.channel == Channel::Ecotope   ? Surface::Ecotope
                                 : a.channel == Channel::Density ? Surface::Density
                                                                 : Surface::Coverage;
            const bool listing = a.setting == BrushSetting::Operations;
            if (!listing && a.term[0] && !m_ecotopes.selectOperation(channel, a.term.data()))
                return {"unknown_operation"};
            const auto op = m_ecotopes.operation(
                channel, listing ? std::optional<size_t>(a.cursor) : std::nullopt);
            if (!op)
                return {listing ? "invalid_cursor" : "unknown_operation"};
            auto& info = result.data.emplace<tcp::ChannelOperation>();
            info.channel = a.channel;
            info.active = op->active;
            info.total = uint32_t(op->count);
            if (listing && a.cursor + 1 < info.total)
                info.next = uint32_t(a.cursor + 1);
            // Never provide a truncated key that could select some other operation.
            if (op->key.size() >= info.key.size())
                info.truncated = true;
            else
                copyLabel(info.key, op->key);
            info.truncated |= copyLabel(info.label, op->label);
            return result;
        }
        case BrushSetting::Test: {
            const auto v = doc->filterAt({p[0], p[1]}, b, &m_world->terrainSource.hfield);
            if (!v)
                return {"outside_map"};
            result.data = tcp::ChannelTest{
                v->cell.x, v->cell.y, v->height, v->degrees, v->heightBlocked, v->slopeBlocked};
            return result;
        }
        case BrushSetting::History: {
            const auto h = doc->history();
            result.data = tcp::ChannelHistory{
                h.undo, h.redo, h.undoBytes, h.redoBytes, h.restoreBytes, h.maxGestures, h.budget};
            return result;
        }
        case BrushSetting::Inputs:
        case BrushSetting::Weights:
        case BrushSetting::Targets:
        case BrushSetting::Pick: {
            if (a.setting == BrushSetting::Weights)
                m_ecotopes.setWeights(p[0], p[1], p[2]);
            else if (a.setting == BrushSetting::Targets)
                m_ecotopes.setTargets(p[0], p[1]);
            else if (a.setting == BrushSetting::Pick && !m_ecotopes.pick({p[0], p[1]}))
                return {"outside_map"};
            auto& info = result.data.emplace<tcp::ChannelInputs>();
            info.weights = {c.ecotope, c.density, c.coverage};
            info.foundation = {c.meadow, c.heath, c.wetland};
            info.densityTarget = c.densityTarget;
            info.coverageTarget = c.coverageTarget;
            if (c.picked) {
                info.index = c.picked->index;
                info.weight = c.picked->weight;
            }
            return result;
        }
        case BrushSetting::Current:
            break;
        case BrushSetting::Radius:
            if (p[0] < doc->pitch() || p[0] > doc->maxBrushRadius())
                return {"bad_request"};
            b.radius = p[0];
            break;
        case BrushSetting::Layer:
            m_ecotopes.paintOnly(int(a.channel));
            break;
        case BrushSetting::Rows:
            if (c.ecotope <= 0)
                return {"wrong_channel"};
            if (!m_ecotopes.selectRows(a.firstRow, a.secondRow, p[0]))
                return {"invalid_ecotope"};
            break;
        case BrushSetting::Flow:
            b.flow = p[0];
            break;
        case BrushSetting::Spacing:
            if (p[0] > .9f)
                return {"bad_request"};
            b.spacing = p[0];
            break;
        case BrushSetting::Hardness:
            b.hardness = p[0];
            break;
        case BrushSetting::Target:
            if (!target() || b.mode != ecotope::Mode::Paint)
                return {"wrong_channel"};
            *target() = p[0];
            break;
        default:
            return {"wrong_tool"};
        }
        const auto mode = b.mode == ecotope::Mode::Paint    ? "paint"
                          : b.mode == ecotope::Mode::Smooth ? "smooth"
                                                            : "restore";
        result.data = tcp::ChannelInfo{layer(),
                                       b.radius,
                                       b.flow,
                                       b.hardness,
                                       b.spacing,
                                       doc->pitch(),
                                       doc->maxBrushRadius(),
                                       target() ? std::optional(*target()) : std::nullopt,
                                       mode,
                                       c.first,
                                       c.second,
                                       c.blend,
                                       c.picked.has_value()};
        return result;
    }
    if (a.verb == Verb::Brush) {
        const bool scatter = m_tool == Tool::Scatter;
        if ((!scatter && m_tool != Tool::Sculpt) || !BrushOnLandscape())
            return {"no_brush"};
        if (a.setting == tcp::BrushSetting::Radius && (p[0] < .5f || p[0] > 256))
            return {"bad_request"};
        if (scatter &&
            (a.setting == tcp::BrushSetting::Fit || a.setting == tcp::BrushSetting::Onion))
            return {"wrong_tool"};
        if (scatter && a.setting == tcp::BrushSetting::Strength && p[0] > 1)
            return {"bad_request"};
        auto& radius = scatter ? m_scatterBrushRadius : m_paintRadius;
        auto& strength = scatter ? m_scatterBrushStrength : m_paintStrength;
        auto& spacing = scatter ? m_scatterBrushSpacing : m_paintStrokeSpacing;
        switch (a.setting) {
        case tcp::BrushSetting::Current:
            break;
        case tcp::BrushSetting::Radius:
            radius = p[0];
            break;
        case tcp::BrushSetting::Strength:
            strength = p[0];
            break;
        case tcp::BrushSetting::Spacing:
            spacing = p[0];
            break;
        case tcp::BrushSetting::Onion:
            m_showSculptChanges = p[0] != 0;
            break;
        case tcp::BrushSetting::Fit:
            m_fitSculptGrid = p[0] != 0;
            break;
        default:
            return {"wrong_tool"};
        }
        if (scatter) {
            auto& info = result.data.emplace<tcp::BrushInfo>();
            info.scatter = true;
            info.radius = radius;
            info.strength = strength;
            info.spacing = spacing;
            return result;
        }
        const brush::SculptGrid grid(m_world->terrainSource.hfield.meta,
                                     m_paintRadius,
                                     m_terrainTip,
                                     m_paintOp,
                                     m_fitSculptGrid);
        result.data = tcp::BrushInfo{m_paintRadius,
                                     grid.radius,
                                     m_paintStrength,
                                     m_paintStrokeSpacing,
                                     grid.pitch,
                                     grid.quantum,
                                     m_fitSculptGrid,
                                     grid.limited,
                                     m_showSculptChanges};
        return result;
    }
    if (a.verb == Verb::Terrain || a.verb == Verb::Canopy || a.verb == Verb::CanopyStand ||
        a.verb == Verb::Ecotope || a.verb == Verb::Scatter || a.verb == Verb::Nearby ||
        a.verb == Verb::Footprint) {
        const auto& source = m_world->terrainSource;
        if (!m_landscape.loaded() || !source.hasTerrain)
            return {"no_terrain"};
        // Never open a document as a side effect of a query. With Channels
        // open, use the eyedropper's full-resolution data even before publish.
        const auto* doc = m_ecotopes.bound(m_landscape.directory);
        const auto& rows = (doc ? doc->ecotopes : source.ecotopes).rows;
        if (a.verb == Verb::Ecotope) {
            if (uint64_t(a.cursor) >= rows.size())
                return {"invalid_ecotope"};
            const auto& row = rows[size_t(a.cursor)];
            auto& e = result.data.emplace<tcp::EcotopeInfo>();
            e.index = uint32_t(a.cursor);
            e.rows = uint32_t(rows.size());
            e.heath = row.heath;
            e.wetland = row.wetland;
            e.truncated = copyLabel(e.name, row.Name());
            return result;
        }
        const auto& f = source.hfield;
        const auto& m = f.meta;
        const float x = p[0], z = p[1];
        if (x < m.originX || x > m.originX + m.worldSize || z < m.originZ ||
            z > m.originZ + m.worldSize)
            return {"outside_map"};
        if (a.verb == Verb::Canopy || a.verb == Verb::CanopyStand) {
            if (x >= m.originX + m.worldSize || z >= m.originZ + m.worldSize)
                return {"outside_map"};
            PublishLandscapeMasks();
            tour::CanopyInspection hit;
            if (!tour::InspectCanopyPoint(source, {x, z}, hit))
                return {"no_canopy"};
            const auto& c = hit.candidate;
            auto& out = result.data.emplace<tcp::CanopyInfo>();
            out.tileX = hit.tile.x;
            out.tileZ = hit.tile.z;
            out.cell = hit.cell;
            out.standOnly = a.verb == Verb::CanopyStand;
            out.speciesCount = hit.speciesCount;
            std::copy_n(c.id.w, out.stable.size(), out.stable.begin());
            out.x = c.xz.x;
            out.z = c.xz.y;
            out.channel = c.channel;
            out.density = c.density;
            out.threshold = c.threshold;
            out.draw = c.draw;
            out.accepted = c.accepted;
            out.standIndex = c.standIndex;
            out.stand = c.stand;
            out.species = c.species;
            out.scale = c.scale;
            return result;
        }
        if (a.verb == Verb::Footprint) {
            if (m_tool == Tool::Channels) {
                if (!doc || !BrushOnLandscape())
                    return {"not_ready"};
                if (a.stroke != tcp::Stroke::Dab && a.stroke != tcp::Stroke::Erase &&
                    a.stroke != tcp::Stroke::Smooth)
                    return {"wrong_tool"};
                if (doc->drawing() || m_ecotopes.pickingSample())
                    return {"busy"};
                const auto scale = TipPressure(p[2]);
                const auto brush = m_ecotopes.liveBrush().applied(doc->pitch(),
                                                                  scale.radius,
                                                                  scale.strength,
                                                                  a.stroke == tcp::Stroke::Smooth,
                                                                  a.stroke == tcp::Stroke::Erase);
                const auto v = doc->footprint({x, z}, brush, &f);
                using State = ecotope::DabPreview::State;
                if (v.state == State::TooLarge)
                    return {"footprint_too_large"};
                if (v.state == State::Unsupported)
                    return {"no_preview"};
                if (v.state != State::Ready)
                    return {"invalid_brush"};
                result.data = tcp::ChannelFootprint{v.radius,
                                                    v.changed,
                                                    v.tiles,
                                                    v.ecotope,
                                                    v.density,
                                                    v.coverage,
                                                    v.holes,
                                                    v.filled,
                                                    {v.pixel.r, v.pixel.g, v.pixel.b, v.pixel.a},
                                                    v.mix.index,
                                                    v.mix.weight};
                return result;
            }
            if (m_tool != Tool::Sculpt || !BrushOnLandscape())
                return {"no_brush"};
            const auto scale = TipPressure(p[2]);
            const int op = a.sculptOperation(m_paintOp);
            const brush::SculptGrid grid(
                m, m_paintRadius * scale.radius, m_terrainTip, op, m_fitSculptGrid);
            // Bound synchronous work on fine grids. Partial counts would
            // defeat the point of a preflight query.
            if (grid.radius > 128.f * grid.pitch)
                return {"footprint_too_large"};
            const float y = smvk::terrain::SampleHeight(f, x, z);
            const brush::SculptDab dab{{x, y, z},
                                       grid.radius,
                                       m_paintStrength * scale.strength,
                                       op,
                                       a.stroke == tcp::Stroke::Erase,
                                       y,
                                       m_terrainTip};
            auto& out = result.data.emplace<tcp::FootprintInfo>();
            out.radius = grid.radius;
            dab.visit(f, [&](const brush::SculptDab::Change& sample) {
                auto& b = out.bounds;
                const auto pos = sample.position;
                if (!out.raised && !out.lowered)
                    b = {pos.x, pos.z, pos.x, pos.z};
                else {
                    b[0] = std::min(b[0], pos.x);
                    b[1] = std::min(b[1], pos.z);
                    b[2] = std::max(b[2], pos.x);
                    b[3] = std::max(b[3], pos.z);
                }
                const int steps = int(sample.after) - int(sample.before);
                if (steps > 0) {
                    ++out.raised;
                    out.peakUp = std::max(out.peakUp, steps * grid.quantum);
                } else {
                    ++out.lowered;
                    out.peakDown = std::max(out.peakDown, -steps * grid.quantum);
                }
            });
            return result;
        }
        if (a.verb == Verb::Scatter || a.verb == Verb::Nearby) {
            if (m_tool != Tool::Scatter || !BrushOnLandscape())
                return {"no_brush"};
            const auto& preview = m_placement.preview;
            if (!preview.ok || preview.dirty)
                return {"not_ready"};
            if (a.verb == Verb::Nearby) {
                auto& out = result.data.emplace<tcp::NearbyInfo>();
                // A direct density wire previews the camera patch without
                // painted cells. Its accepted points are still inspectable.
                out.limited = !preview.compiled.usesPaintMask ||
                              (preview.useScatterCells && preview.scatter.limited);
                // The radius can straddle cell edges. Search the final spaced
                // list in Trace order and keep the first point on a tie.
                const double radius2 = double(p[2]) * p[2];
                double best = radius2;
                for (size_t i = 0; i < preview.accepted.size(); ++i) {
                    const auto& point = preview.accepted[i];
                    const double dx = double(point.p.x) - x, dz = double(point.p.z) - z;
                    const double d2 = dx * dx + dz * dz;
                    if (!(d2 <= radius2))
                        continue;
                    if (++out.count == 1 || d2 < best) {
                        best = d2;
                        out.index = uint32_t(i);
                    }
                }
                if (out.count) {
                    const auto& point = preview.accepted[out.index];
                    out.position = xyz(point.p);
                    out.prototype = point.proto;
                    out.candidate = point.candidate;
                    std::copy_n(point.id.w, out.stable.size(), out.stable.begin());
                }
                return result;
            }
            const auto sample = m_placement.scatterAt({x, z});
            if (!sample)
                return {"not_ready"};
            if (sample->unmasked)
                return {"no_mask"};
            result.data = tcp::ScatterInfo{sample->tile.first,
                                           sample->tile.second,
                                           sample->weight,
                                           sample->accepted,
                                           sample->candidates,
                                           sample->outsidePreview};
            return result;
        }
        auto& t = result.data.emplace<tcp::TerrainInfo>();
        t.height = smvk::terrain::SampleHeight(f, x, z);
        t.normal = xyz(smvk::terrain::SampleNormal(f, x, z));
        t.spacing = m.hTileSize / float(m.hRes);
        t.rows = uint32_t(rows.size());
        t.document = doc != nullptr;
        const auto blocks = uint32_t(std::lround(double(m.worldSize) / m.gBlock));
        if (!blocks || source.masks.size() != size_t(blocks) * blocks)
            return {"no_masks"};
        const smvk::terrain::MaskSet masks{
            &source.masks, blocks, smvk::terrain::kMaskTileRes, source.maskPages};
        const auto packed = smvk::terrain::SampleMaskBytes(masks, m, m.worldSize, x, z);
        const auto mask = doc ? doc->sample({x, z}) : packed;
        const auto mix = doc ? doc->painted({x, z})
                             : source.ecotopePaint.Sample((x - m.originX) / m.worldSize,
                                                          (z - m.originZ) / m.worldSize);
        t.mask = {mask.r, mask.g, mask.b, mask.a};
        t.packed = {packed.r, packed.g, packed.b, packed.a};
        t.index = mix.index;
        t.weight = mix.weight;
        return result;
    }
    if (a.verb == Verb::Asset || a.verb == Verb::AssetId) {
        smvk::cache::AssetRecord record;
        auto& info = result.data.emplace<tcp::AssetInfo>();
        info.next = a.cursor;
        const bool ok = a.verb == Verb::AssetId
                            ? m_assetDb.FindGuid(a.term.data(), record)
                            : m_assetDb.FindNext(a.term.data(), info.next, record);
        if (!ok)
            return {"registry_unavailable"};
        if (!record.guid.empty()) {
            if (!smvk::cache::IsValidAssetGuid(record.guid))
                return {"invalid_asset"};
            copyLabel(info.guid, record.guid);
            info.truncated = copyLabel(info.kind, record.kind);
            const auto leaf = record.path.find_last_of("/\\");
            info.truncated |= copyLabel(
                info.name,
                std::string_view(record.path).substr(leaf == std::string::npos ? 0 : leaf + 1));
        }
        return result;
    }
    const auto nodePage = [&](std::span<const uint32_t> nodes,
                              std::optional<View> view) -> tcp::Result {
        if (uint64_t(a.cursor) > nodes.size())
            return {"invalid_cursor"};
        auto& page = result.data.emplace<tcp::NodePage>();
        page.view = view;
        page.total = uint32_t(nodes.size());
        const size_t start = size_t(a.cursor);
        page.count = std::min(page.nodes.size(), nodes.size() - start);
        if (page.count)
            std::copy_n(nodes.begin() + start, page.count, page.nodes.begin());
        if (start + page.count < nodes.size())
            page.next = uint32_t(start + page.count);
        if (!view) {
            result.primary = m_selected;
            if (start == 0) {
                // One step per numeric ID, independent of host byte order.
                // Compare replay order without fetching 17k pages on Highlands.
                uint64_t order = 14695981039346656037ull;
                for (uint32_t node : nodes)
                    order = (order ^ node) * 1099511628211ull;
                page.order = order;
            }
        }
        return result;
    };
    if (a.verb == Verb::Selection)
        return nodePage(m_selection, std::nullopt);
    if (a.verb == Verb::Children) {
        const auto& scene = m_world->m_hierarchy;
        auto& page = result.data.emplace<tcp::NodePage>();
        page.parent = a.node;
        if (m_disabledRefRoots.contains(a.node))
            return a.cursor ? tcp::Result{"invalid_cursor"} : result;
        int n = scene.hierarchy[a.node].firstChild;
        if (a.cursor) {
            const auto prior = uint32_t(a.cursor);
            if (!tour::IsLiveSlot(scene, prior) || m_deletedNodes.contains(prior) ||
                scene.hierarchy[prior].parent != int(a.node))
                return {"invalid_cursor"};
            n = scene.hierarchy[prior].nextSibling;
        }
        // Never rebuild outliner rows or scan from the start of a forest
        // for every page. Hidden nodes remain addressable, deleted ones do not.
        size_t remaining = scene.hierarchy.size();
        while (n >= 0) {
            if (!remaining-- || !tour::IsLiveSlot(scene, uint32_t(n)) ||
                scene.hierarchy[n].parent != int(a.node))
                return {"invalid_hierarchy"};
            if (!m_deletedNodes.contains(uint32_t(n))) {
                if (page.count == page.nodes.size()) {
                    page.next = page.nodes.back();
                    break;
                }
                page.nodes[page.count++] = uint32_t(n);
            }
            n = scene.hierarchy[n].nextSibling;
        }
        return result;
    }
    if (a.verb == Verb::Textures) {
        using Mode = tcp::TextureInfo::Mode;
        using State = tcp::TextureInfo::Map::State;
        auto& info = result.data.emplace<tcp::TextureInfo>();
        info.node = a.node;
        info.frame = m_frameCounter;
        info.mode = !m_textureStreamer             ? Mode::Off
                    : !m_textureStreamingEnabled   ? Mode::Paused
                    : m_texMode == TexMode::Coarse ? Mode::Coarse
                                                   : Mode::Streaming;
        const tour::World& world = *m_world;
        const auto* row = tour::FindMaterial(world.m_hierarchy, a.node);
        const auto* material = row ? world.GetMaterial(row->material) : nullptr;
        if (!material)
            return result;
        info.material = row->material;
        const auto slots = TextureDemand::Slots(material->values);
        static_assert(slots.size() == std::tuple_size_v<decltype(info.maps)>);
        // Observe an existing snapshot only. Do not refresh demand or request
        // new residency when inspecting a distant object.
        const auto entries = m_textureStreamer ? m_textureStreamer->GetEntriesDebug()
                                               : std::vector<tour::TextureStreamEntryDebug>{};
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i] < 0)
                continue;
            auto& map = info.maps[i];
            map.state = State::Untracked;
            if (!m_textureStreamer)
                continue;
            const auto handle = m_texHandleBySlot.find(uint32_t(slots[i]));
            if (handle == m_texHandleBySlot.end() || handle->second.empty()) {
                map.state = State::Unmapped;
                continue;
            }
            for (const auto& entry : entries) {
                if (entry.handleIndex == handle->second.index() &&
                    entry.handleGen == handle->second.gen()) {
                    map = {State::Tracked, entry.residentBase, entry.desiredBase, entry.fullMips};
                    break;
                }
            }
        }
        return result;
    }
    if (a.verb == Verb::Ambience) {
        using Op = tcp::Action::AmbienceOp;
        if (!m_placement.current())
            return {"no_graph"};
        if (a.ambience != Op::Inspect) {
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (a.moveGraph != m_placement.active)
                return {"stale_graph"};
            if (m_gizmoDragging || m_transposeDrag || m_interaction || m_pending.active ||
                m_placement.painting())
                return {"busy"};
            std::string error;
            const auto op = a.ambience == Op::Point ? "point" : "bed";
            if (!ChangePlacementAudio(op, a.tag.data(), error))
                return {"invalid_placement_audio"};
        }
        size_t emitters = 0, regions = 0;
        for (const auto& [id, n] : m_placement.current()->nodes) {
            emitters += n.kind == placement::NodeKind::AudioEmitter;
            regions += n.kind == placement::NodeKind::Soundscape;
        }
        result.data.emplace<tcp::StudioInfo>().fields =
            "graph=" + std::to_string(m_placement.active) +
            " emitters=" + std::to_string(emitters) + " soundscapes=" + std::to_string(regions);
        return result;
    }
    if (a.verb == Verb::AudioSource) {
        using F = tcp::Action::AudioField;
        const auto& scene = m_world->m_hierarchy;
        if (a.node >= scene.hierarchy.size() || !tour::IsLiveSlot(scene, a.node) ||
            InDisabledRefSubtree(a.node))
            return {"invalid_node"};
        const auto* row = FindAudioSource(scene, a.node);
        if (!row)
            return {"not_audio_source"};
        if (a.audioField != F::Inspect) {
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (m_gizmoDragging || m_transposeDrag || m_interaction || m_pending.active)
                return {"busy"};
            if (a.audioField == F::Spatial || a.audioField == F::PlayOnLoad) {
                if (!SetAudioSourceFlag(
                        a.node, a.audioField == F::Spatial ? "spatial" : "playOnLoad", a.flagValue))
                    return {"invalid_audio_field"};
            } else {
                EditCmd c{};
                c.verb = EditVerb::SetAudioAttr;
                c.node = a.node;
                c.audioAttr = a.audioField == F::Volume        ? "volume"
                              : a.audioField == F::MinDistance ? "minDistance"
                                                               : "maxDistance";
                if (!ReadNodeAudioSourceAttr(
                        c.node, c.audioAttr, c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText))
                    return {"invalid_audio_field"};
                c.number = a.points[0];
                if (c.beforeNum != c.number)
                    Do(c);
            }
        }
        const auto& source = row->source;
        result.data = tcp::AudioSourceInfo{a.node,
                                           source.volume,
                                           source.minDistance,
                                           source.maxDistance,
                                           source.spatial,
                                           source.playOnLoad,
                                           source.sounds.size()};
        return result;
    }
    if (a.verb == Verb::NodeFlags) {
        using F = tcp::Action::NodeFlag;
        const auto& scene = m_world->m_hierarchy;
        const auto receive = [&] {
            return a.node < scene.metadata.size() ? scene.metadata[a.node].lightLayerMask
                                                  : UINT32_MAX;
        };
        if (a.node >= scene.hierarchy.size() || InDisabledRefSubtree(a.node))
            return {"invalid_node"};
        if (a.nodeFlag != F::Inspect) {
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (m_gizmoDragging || m_transposeDrag || m_interaction)
                return {"busy"};
            if (a.nodeFlag == F::Receive || a.nodeFlag == F::Emit) {
                const bool emit = a.nodeFlag == F::Emit;
                const auto* light = FindNodeLight(a.node, nullptr);
                if (emit && !light)
                    return {"not_light"};
                if (a.channelBit >= 32)
                    return {"invalid_channel"};
                const uint32_t mask = emit ? light->layerMask : receive();
                const uint32_t bit = 1u << a.channelBit;
                if (!SetInspectorChannels(a.node, emit, a.flagValue ? mask | bit : mask & ~bit))
                    return {"invalid_channel"};
            } else if (!SetInspectorFlag(a.node,
                                         a.nodeFlag == F::Enabled ? EditVerb::SetVisibility
                                                                  : EditVerb::SetStatic,
                                         a.flagValue))
                return {"invalid_flag"};
        }
        auto& info = result.data.emplace<tcp::NodeFlagsInfo>();
        info.node = a.node;
        info.receive = receive();
        if (const auto* light = FindNodeLight(a.node, nullptr)) {
            info.light = true;
            info.emit = light->layerMask;
        }
        info.enabled = !m_isolateVisibility.authoredHidden(a.node, scene.hidden);
        info.visible = tour::IsVisibleNode(scene, int(a.node));
        info.markedStatic = a.node < scene.staticRoot.size() && scene.staticRoot[a.node];
        info.effectiveStatic = tour::IsStaticNode(scene, int(a.node));
        info.localEnabled = HasLocalOverride(a.node, tour::OverrideAttr::Visibility);
        info.localStatic = HasLocalOverride(a.node, tour::OverrideAttr::Static);
        return result;
    }
    if (a.verb == Verb::Node) {
        const auto& scene = m_world->m_hierarchy;
        auto& info = result.data.emplace<tcp::NodeInfo>();
        info.node = a.node;
        const auto parent = scene.hierarchy[a.node].parent;
        if (parent >= 0)
            info.parent = uint32_t(parent);
        copyLabel(info.type, InspectorNodeType(a.node));
        info.mesh = tour::FindMesh(scene, a.node) != nullptr;
        info.visible =
            !m_disabledRefRoots.contains(a.node) && tour::IsVisibleNode(scene, int(a.node));
        info.selected = IsSelected(a.node);
        std::string scratch;
        info.truncated = copyLabel(info.name, OutlinerName(scene, a.node, scratch));

        // Follow the current hierarchy. The nearest tracked reference is
        // a container, not proof of the original source of a reparented mesh.
        // Never derive an asset ID from a display namespace or source path.
        const size_t index = ReferenceForNode(a.node);
        if (index < m_references.size()) {
            info.reference = RefPlaceholderNode(index);
            if (smvk::cache::IsValidAssetGuid(m_references[index].guid))
                copyLabel(info.guid, m_references[index].guid);
        }
        return result;
    }
    if (a.verb == Verb::Bounds || a.verb == Verb::SceneBounds) {
        tour::Aabb box;
        const bool all = a.verb == Verb::SceneBounds;
        if (all)
            box = m_world->ComputeLiveSceneBounds();
        else if (a.node != UINT32_MAX)
            box = NodeBox(a.node);
        else if (!SelectionBox(box))
            return {"no_selection"};
        if (box.mx.x < box.mn.x || !transform::Finite(box.mn) || !transform::Finite(box.mx))
            return {"no_bounds"};
        result.data = tcp::BoundsInfo{a.node, all, xyz(box.mn), xyz(box.mx)};
        return result;
    }
    if (a.verb == Verb::Ground) {
        ContactBudget budget;
        glm::vec3 point, normal;
        float height, span;
        if (const auto error =
                TerrainContact(a.node, a.ground, budget, point, height, &span, &normal))
            return {error};
        result.data = tcp::GroundInfo{a.node, a.ground, xyz(point), height, span, xyz(normal)};
        return result;
    }
    if (a.verb == Verb::Matrix) {
        const auto& scene = m_world->m_hierarchy;
        if (a.node >= scene.globalTransform.size() ||
            !transform::Finite(scene.globalTransform[a.node]))
            return {"invalid_transform"};
        // Preserve the actual basis, including shear from nonuniformly scaled ancestors.
        const auto& m = scene.globalTransform[a.node];
        const auto column = [&](int i) { return xyz(glm::vec3(m[i])); };
        result.data = tcp::MatrixInfo{a.node, column(0), column(1), column(2), column(3)};
        return result;
    }
    if (a.verb == Verb::Prefab) {
        if (a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        using Op = tcp::PrefabOp;
        const auto& p = a.prefab;
        if ((p.op == Op::Apply || p.op == Op::Variant) && !m_tcpConfig.projectWrites)
            return {"project_read_only"};
        prefab::Layers model;
        std::string err;
        if (!InspectPrefab(p.index, model, err)) {
            Log("Prefab. " + err, console::Level::Warning);
            return {"prefab_unavailable"};
        }
        const auto& sources = m_referenceLayout.prefab(p.index)->layers;
        if (p.layer > sources.size())
            return {"invalid_layer"};
        auto& info = result.data.emplace<tcp::PrefabInfo>();
        info.index = p.index;
        info.edits = uint32_t(model.edits);
        info.rows = uint32_t(model.rows.size());
        info.layers = uint32_t(sources.size());
        info.layer = p.layer ? p.layer : 1;
        if (p.row && p.row != UINT32_MAX) {
            if (p.row > info.rows)
                return {"invalid_row"};
            const auto& row = model.rows[p.row - 1];
            info.row = p.row;
            info.node = row.key.node;
            info.local = row.local;
            if (p.op == Op::Row)
                info.layer = uint32_t(row.inheritedFrom);
            std::string field = prefab::field(row.key.verb);
            if (!row.key.attribute.empty())
                field += "/" + row.key.attribute;
            info.truncated = copyLabel(info.property, field);
            info.truncated |= copyLabel(info.value, prefab::DisplayValue(row.value));
        }
        info.truncated |= copyLabel(
            info.source,
            info.layer ? std::filesystem::path(sources[info.layer - 1].path).filename().string()
                       : "imported");
        if (p.op == Op::Inspect || p.op == Op::Layer || p.op == Op::Row)
            return result;
        prefab::Selection selected;
        if (!p.row) {
            for (const auto& row : model.rows)
                if (row.local)
                    selected.insert(row.key);
        } else if (p.row != UINT32_MAX) {
            if (!info.local)
                return {"inherited_row"};
            selected.insert(model.rows[p.row - 1].key);
        }
        if (selected.empty() && p.op != Op::Variant)
            return {"no_overrides"};
        const auto action = p.op == Op::Apply     ? prefab::Action::Apply
                            : p.op == Op::Variant ? prefab::Action::Variant
                                                  : prefab::Action::Revert;
        if (!ChangePrefab(p.index, action, selected, p.layer, p.name.data(), err)) {
            Log("Prefab. " + err, console::Level::Warning);
            return {"prefab_conflict"};
        }
        info.pending = true;
        return result;
    }
    if (a.verb == Verb::Reference) {
        using Op = tcp::ReferenceOp;
        auto& info = result.data.emplace<tcp::ReferenceInfo>();
        info.count = uint32_t(m_references.size());
        if (a.cursor >= 0) {
            const size_t index = size_t(a.cursor);
            if (index >= m_references.size())
                return {"invalid_reference"};
            const auto& ref = m_references[index];
            info.index = uint32_t(index);
            info.root = ref.root;
            info.visible = ref.enabled;
            info.anchor = RefPlaceholderNode(index);
            info.loaded = !m_referenceLayout.unloaded.contains(index) &&
                          (ref.root ? index < m_refResolved.size() && !m_refResolved[index].empty()
                                    : info.anchor != UINT32_MAX);
            info.truncated = copyLabel(info.name, ref.name);
            info.local = ref.local;
            if (a.reference == Op::Import) {
                if (a.mode != tcp::WorkMode::Active)
                    return {"active_required"};
                if (!ImportSceneReference(index))
                    return {"reference_unavailable"};
                info.local = true;
            } else if (a.reference == Op::OpenPrefab || a.reference == Op::EditPrefab ||
                       a.reference == Op::PrefabBeside) {
                if (a.mode != tcp::WorkMode::Active)
                    return {"active_required"};
                if (!OpenReferencePrefab(index, a.reference != Op::PrefabBeside))
                    return {"prefab_unavailable"};
            } else if (a.reference != Op::Inspect) {
                if (ref.root)
                    return {"root_reference"};
                const auto operation = a.reference == Op::Load     ? RefAction::Load
                                       : a.reference == Op::Unload ? RefAction::Unload
                                                                   : RefAction::Reload;
                if (!QueueReference(index, operation))
                    return {"reference_unavailable"};
            }
        }
        info.pending = m_pendingReference.has_value();
        return result;
    }
    if (a.verb == Verb::Gizmo) {
        using G = tcp::GizmoSetting;
        const bool active = m_tool == Tool::Select && m_selMode == SelMode::Mesh;
        if (!active && a.gizmo != G::Current)
            return {"not_selecting"};
        switch (a.gizmo) {
        case G::Current:
            break;
        case G::Node:
        case G::Bounds:
            ChooseGizmoPivot(a.gizmo == G::Node ? GizmoPivot::Node : GizmoPivot::BoundsCenter);
            break;
        case G::World:
        case G::Local:
            ChooseGizmoSpace(a.gizmo == G::World ? GizmoSpace::World : GizmoSpace::Local);
            break;
        case G::Cycle:
            ModalGizmoCycle();
            break;
        case G::Move:
        case G::Rotate:
        case G::Scale:
            ChooseTransform(a.gizmo == G::Move     ? GizmoMode::Translate
                            : a.gizmo == G::Rotate ? GizmoMode::Rotate
                                                   : GizmoMode::Scale);
            break;
        }
        auto& info = result.data.emplace<tcp::GizmoInfo>();
        info.mode = m_gizmoMode == GizmoMode::Translate ? "move"
                    : m_gizmoMode == GizmoMode::Rotate  ? "rotate"
                                                        : "scale";
        info.active = active;
        info.local = m_gizmoSpace == GizmoSpace::Local;
        info.localAxes = LocalGizmoAxes();
        info.bounds = m_gizmoPivot == GizmoPivot::BoundsCenter;
        info.selected = m_selection.size();
        if (tour::IsLiveSlot(m_world->m_hierarchy, m_selected)) {
            info.primary = m_selected;
            info.center = xyz(GizmoPivotPoint());
        }
        return result;
    }
    if (a.verb == Verb::Transform || a.verb == Verb::Translate || a.verb == Verb::Rotate ||
        a.verb == Verb::Scale) {
        const auto& scene = m_world->m_hierarchy;
        glm::vec3 t, r, s;
        ReadLocalTRS(a.node, t, r, s);
        if (a.verb != Verb::Transform) {
            const glm::vec3 value{p[0], p[1], p[2]};
            EditCmd cmd{};
            cmd.node = a.node;
            cmd.beforeMat = scene.localTransform[a.node];
            cmd.afterVec = value;
            if (a.verb == Verb::Translate) {
                t = value;
                cmd.verb = EditVerb::Translate;
            } else if (a.verb == Verb::Rotate) {
                r = value;
                cmd.verb = EditVerb::Rotate;
            } else {
                if (glm::any(glm::lessThan(glm::abs(value), glm::vec3(1e-6f))))
                    return {"singular_scale"};
                s = value;
                cmd.verb = EditVerb::Scale;
            }
            if (!transform::Finite(t) || !transform::Finite(r) || !transform::Finite(s) ||
                !transform::Finite(LocalMatrixFromTRS(t, r, s)))
                return {"invalid_transform"};
            Do(std::move(cmd));
            ReadLocalTRS(a.node, t, r, s);
        }
        result.data = tcp::TransformInfo{a.node, xyz(t), xyz(r), xyz(s)};
        return result;
    }
    const auto& vp = m_viewports[0];
    const auto& rect = vp.rect;
    const auto renderedTerrain = [&]() -> const char* {
        if (m_tcpPreview.image.empty() || m_tcpPreview.scene != m_tcpScene ||
            m_tcpPreview.mode != vp.viewMode)
            return "pending";
        if (!m_landscape.loaded() || LiveViewViewport() != 0)
            return "none";
        using Layer = tour::TerrainChannelView;
        switch (m_previewTerrainView) {
        case Layer::Material:
            return "material";
        case Layer::Ecotope:
            return "ecotope";
        case Layer::Density:
            return "density";
        case Layer::Coverage:
            return "coverage";
        case Layer::Albedo:
            return "albedo";
        case Layer::MatCap:
            return "matcap";
        case Layer::Lods:
            return "lods";
        }
        return "none";
    };
    if (a.verb == Verb::Render || a.verb == Verb::Pixels) {
        const auto& src = m_tcpPreview;
        if (src.image.empty() || !m_context || src.scene != m_tcpScene || src.mode != vp.viewMode)
            return {"no_preview"};
        const bool primaryLive = LiveViewViewport() == 0 && m_wysiwyg;
        const auto describe = [&](auto& info) {
            info.frame = m_frameCounter;
            info.view = viewName(src.mode);
            info.terrain = renderedTerrain();
            if (primaryLive) {
                info.profile = m_previewUnlit ? "editing" : "full";
                info.scale = m_previewScale;
            }
        };
        if (a.verb == Verb::Render) {
            auto& info = result.data.emplace<tcp::RenderInfo>();
            describe(info);
            info.width = src.extent.width;
            info.height = src.extent.height;
            // Report the preview policy and runtime switches. The graph
            // can still skip work without inputs or visible draws.
            if (primaryLive) {
                const auto& passes = m_wysiwyg->Passes();
                info.shadows = passes.directionalShadows;
                info.detail = passes.terrain && passes.terrainDetail;
                info.placement = passes.proceduralPlacement;
                info.motion = passes.motionVectors;
                info.bloom = passes.bloom && m_wysiwyg->BloomEnabled();
                info.blur = passes.motionBlur && m_wysiwyg->MotionBlurEnabled();
                info.dof = passes.dof && m_wysiwyg->DofEnabled();
                info.ssr = passes.ssr && m_wysiwyg->SsrEnabled();
                info.fog = passes.volumetric && m_wysiwyg->VolumetricEnabled();
                info.particles = passes.particles;
            }
            return result;
        }
        // Resolve the crop before allocating or synchronizing. A helper
        // viewport may share its image with several other editor views.
        auto& info = result.data.emplace<tcp::PixelInfo>();
        describe(info);
        const auto& v = src.viewport;
        if (!tcp::pixelBounds(info, src.extent.width, src.extent.height, {v.x, v.y, v.w, v.h}, a))
            return {"empty_region"};
        const uint64_t count = uint64_t(info.width) * info.height;
        if (count > tcp::maxPixelCount)
            return {"unsupported_extent"};
        const auto format = m_swapchain->GetSurfaceFormat();
        const bool bgra = format == smvk::Format::BGRA8_SRGB || format == smvk::Format::BGRA8_UNorm;
        const bool rgba = format == smvk::Format::RGBA8_SRGB || format == smvk::Format::RGBA8_UNorm;
        if (!bgra && !rgba)
            return {"unsupported_format"};
        const smvk::ImageRegion3D area{
            0, 0, {int32_t(info.x), int32_t(info.y), 0}, {info.width, info.height, 1}};
        brush_trace::Span pixels(&brush_trace::Sample::pixels);
        auto buffer = std::make_unique_for_overwrite<uint8_t[]>(size_t(count) * 4);
        const std::span bytes(buffer.get(), size_t(count) * 4);
        if (!m_context->DownloadImageRegion(
                src.image, smvk::ImageLayout::ShaderReadOnlyOptimal, area, bytes) ||
            !tcp::summarizePixels(info, bytes, bgra))
            return {"readback_failed"};
        return result;
    }
    if (a.verb == Verb::View || a.verb == Verb::Frame || a.verb == Verb::FrameAll ||
        a.verb == Verb::FrameCamera || a.verb == Verb::FrameTerrain) {
        // Most keyboard commands address the hovered view. Script coordinates
        // always refer to the primary view, without changing user focus.
        struct Restore {
            int& active;
            int saved;
            ~Restore() {
                active = saved;
            }
        } restore{m_activeVp, m_activeVp};
        m_activeVp = 0;
        if (a.verb != Verb::View) {
            auto& cam = ActiveCam();
            if ((m_uiMode && !m_dockViewportVisible) || rect.w < 1 || rect.h < 1 ||
                m_viewports[0].boundNode >= 0)
                return {"no_viewport"};
            if (a.verb == Verb::FrameCamera) {
                const auto& p = a.points;
                const auto forward = glm::normalize(glm::vec3(p[3], p[4], p[5]));
                cam.type = EditorCam::Type::Perspective;
                cam.dist = 10.f;
                cam.target = glm::vec3(p[0], p[1], p[2]) + forward * cam.dist;
                cam.yaw = std::atan2(-forward.x, -forward.z);
                cam.pitch = std::asin(std::clamp(forward.y, -1.f, 1.f));
                cam.terrainFocus.reset();
                if (m_wysiwyg)
                    m_wysiwyg->NotifyCameraCut();
            } else if (a.verb == Verb::FrameTerrain) {
                const auto x = a.points[0] * rect.w, y = a.points[1] * rect.h;
                const auto mesh = PickNode(0, x, y, {uint32_t(rect.w), uint32_t(rect.h)});
                if (!FocusTerrain(0, x, y, mesh ? mesh->t : FLT_MAX))
                    return {"miss"};
                ClearSelection();
            } else {
                const bool all = a.verb == Verb::FrameAll;
                if (!all && !cam.terrainFocus &&
                    (m_selection.empty() || !tour::IsLiveSlot(m_world->m_hierarchy, m_selected)))
                    return {"no_selection"};
                if (!(all ? FrameAll() : FrameSelection()))
                    return {"no_viewport"};
            }
            const float distance = cam.terrainFocus && cam.type == EditorCam::Type::Perspective
                                       ? glm::distance(EditorCamEye(cam), cam.pivot())
                                       : cam.dist;
            result.data = tcp::FrameInfo{xyz(cam.pivot()),
                                         distance,
                                         cam.orthoHalfH,
                                         cam.farClip,
                                         cam.type == EditorCam::Type::Orthographic};
            return result;
        }
        switch (a.view) {
        case View::Current:
            break;
        case View::Lit:
            ModalViewLit();
            break;
        case View::Baked:
            ModalViewBaked();
            break;
        case View::Unlit:
            ModalViewUnlit();
            break;
        case View::MatCap:
            ModalViewMatCap();
            break;
        case View::Meshlets:
            ModalViewMeshlets();
            break;
        case View::Cascades:
            ModalViewCascades();
            break;
        case View::Lods:
            ModalViewLods();
            break;
        case View::Colors:
            ModalViewVertexColors();
            break;
        case View::Uv0:
            ModalViewUv0();
            break;
        case View::Uv1:
            ModalViewLmUv();
            break;
        case View::Pom:
            ModalViewPom();
            break;
        default:
            return {"invalid_view"};
        }
        const auto& look = RenderLook();
        result.data = tcp::ViewInfo{viewName(vp.viewMode),
                                    int(rect.w),
                                    int(rect.h),
                                    look.bloomEnabled,
                                    look.ssrEnabled,
                                    look.dofEnabled,
                                    look.motionBlurEnabled,
                                    look.autoExposure,
                                    look.aoMode,
                                    LiveViewViewport() == 0 && m_wysiwyg
                                        ? int(m_wysiwyg->LastFrameAaMode())
                                        : int(tour::AaMode::Off),
                                    look.tonemapMode,
                                    look.exposureEvBias,
                                    renderedTerrain()};
        return result;
    }

    const auto trace = [&](glm::vec3 origin, glm::vec3 dir) {
        tcp::RayInfo ray;
        const auto mesh = PickRay(origin, dir);
        glm::vec3 point;
        if (m_landscape.loaded() &&
            SceneTerrain::intersect(
                m_world->terrainSource.hfield, origin, dir, mesh ? mesh->t : FLT_MAX, point)) {
            ray.hit.surface = tcp::Surface::Terrain;
            ray.point = xyz(point);
            ray.distance = glm::distance(origin, point);
        } else if (mesh) {
            auto* up = NodeMeshUpload(mesh->node);
            ray.hit = {up && !up->vertices.empty() ? tcp::Surface::Mesh : tcp::Surface::Bounds,
                       mesh->node};
            ray.point = xyz(origin + dir * mesh->t);
            ray.distance = mesh->t;
        }
        return ray;
    };
    if (a.verb == Verb::Trace) {
        glm::vec3 origin{p[0], p[1], p[2]}, dir{p[3], p[4], p[5]};
        const auto length = glm::length(dir);
        if (!std::isfinite(length) || length < 1.e-10f || !std::isfinite(glm::length(origin)))
            return {"invalid_ray"};
        result.data = trace(origin, dir / length);
        return result;
    }
    if ((m_uiMode && !m_dockViewportVisible) || rect.w < 1 || rect.h < 1 ||
        vp.viewMode == ViewMode::FlatUv0 || vp.viewMode == ViewMode::FlatUv1)
        return {"no_viewport"};
    if (a.verb == Verb::Screen) {
        const auto& scene = m_world->m_hierarchy;
        auto& info = result.data.emplace<tcp::ScreenInfo>();
        info.view = viewName(vp.viewMode);
        info.frame = m_frameCounter;
        info.node = a.node;
        // A leaf uses the oriented mesh bounds just like marquee selection.
        // Frame groups by the combined world box shared with F and the gizmo.
        const uint32_t node = a.node == UINT32_MAX && m_selection.size() == 1 ? m_selected : a.node;
        const auto* row = tour::IsLiveSlot(scene, node) && scene.hierarchy[node].firstChild < 0
                              ? tour::FindMesh(scene, node)
                              : nullptr;
        picking::ProjectedBox projected;
        if (const auto* mesh = row ? m_world->GetMesh(row->mesh) : nullptr) {
            if (node >= scene.globalTransform.size())
                return {"invalid_transform"};
            projected = picking::ProjectBox(vp.viewProj * scene.globalTransform[node],
                                            mesh->geometry.aabbMin,
                                            mesh->geometry.aabbMax);
            info.mesh = true;
        } else {
            tour::Aabb box;
            if (node != UINT32_MAX)
                box = NodeBox(node);
            else if (!SelectionBox(box))
                return {"no_selection"};
            projected = picking::ProjectBox(vp.viewProj, box.mn, box.mx);
        }
        if (projected.clip == picking::ProjectedBox::Clip::Invalid)
            return {"invalid_projection"};
        info.clip = projected.status();
        if (projected.intersects()) {
            const float u = std::floor(rect.w) / rect.w, v = std::floor(rect.h) / rect.h;
            info.rect = std::array{
                projected.lo.x * u, projected.lo.y * v, projected.hi.x * u, projected.hi.y * v};
        }
        return result;
    }
    if (a.verb == Verb::Project) {
        auto& info = result.data.emplace<tcp::ProjectionInfo>();
        info.view = viewName(vp.viewMode);
        info.frame = m_frameCounter;
        // Preserve the low bits when the camera and point are far from
        // the origin. Use the same unjittered matrix as MouseRay.
        const auto c = glm::dmat4(vp.viewProj) * glm::dvec4(p[0], p[1], p[2], 1.);
        if (!tcp::projectPoint(info, {c.x, c.y, c.z, c.w}, rect.w, rect.h))
            return {"invalid_projection"};
        return result;
    }
    if (a.verb == Verb::Markers) {
        const auto& preview = m_placement.preview;
        if (rect.w < 40 || rect.h < 40)
            return {"no_viewport"};
        if (!m_placement.showOverlay)
            return {"no_overlay"};
        if (!preview.ok || preview.dirty)
            return {"not_ready"};
        auto& info = result.data.emplace<tcp::MarkerInfo>();
        info.view = viewName(vp.viewMode);
        info.limited = preview.useScatterCells && preview.scatter.limited;
        const placement::MarkerSample sample{preview.accepted.size()};
        for (const auto& point : preview.accepted) {
            const auto uv = placement::ProjectMarker(vp.viewProj, point.p);
            if (!uv || !(uv->x >= p[0] && uv->y >= p[1] && uv->x < p[2] && uv->y < p[3]))
                continue;
            ++info.accepted;
            if (!sample.includes(point.id))
                continue;
            ++info.shown;
            for (uint32_t word : point.id.w)
                info.order = (info.order ^ word) * 1099511628211ull;
        }
        return result;
    }
    if (a.verb == Verb::Box) {
        const auto nodes =
            CollectBoxNodes(vp, {p[0] * rect.w, p[1] * rect.h}, {p[2] * rect.w, p[3] * rect.h});
        return nodePage(nodes, viewName(vp.viewMode));
    }
    const smvk::Extent2D extent{uint32_t(rect.w), uint32_t(rect.h)};
    const auto screen = [&](float u, float v) {
        glm::vec3 origin;
        const auto dir = MouseRay(u * rect.w, v * rect.h, extent, vp.viewProj, origin);
        if (!transform::Finite(origin) || !transform::Finite(dir))
            return tcp::RayInfo{};
        return trace(origin, dir);
    };
    if (a.verb == Verb::Ray) {
        result.data = screen(p[0], p[1]);
    } else if (a.verb == Verb::Region) {
        auto& info = result.data.emplace<tcp::RegionInfo>();
        info.view = viewName(vp.viewMode);
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x)
                info.samples[3 * y + x] = screen(std::lerp(p[0], p[2], (x + .5f) / 3),
                                                 std::lerp(p[1], p[3], (y + .5f) / 3))
                                              .hit;
    } else
        return {"bad_request"};
    return result;
}
} // namespace editor

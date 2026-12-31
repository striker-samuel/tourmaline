// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_brush_trace.h"
#include "editor_tcp_names.h"
#include "ui/commands.h"
#include <algorithm>
#include <span>

namespace editor {
bool EditorApp::AcceptLiveInput(const tour::Event& e) {
    if (m_sessionFeed.receive)
        return false;
    if (!m_tcpOwner)
        return true;
    if (e.type == tour::EventType::KeyDown && e.key == tour::Key::Escape && !e.repeat)
        m_tcpInterrupt = true;
    return false;
}

void EditorApp::SetTcpOwner(uint64_t owner) {
    if (m_tcpOwner == owner)
        return;
    m_tcpOwner = owner;
    m_tcpInterrupt = false;
    m_brushPath.count = 0;
    if (ImGui::GetCurrentContext()) {
        auto& io = ImGui::GetIO();
        io.ClearEventsQueue();
        io.ClearInputKeys();
        io.ClearInputMouse();
        io.SetAppAcceptingEvents(owner == 0 && !m_sessionFeed.receive);
    }
}

void EditorApp::PumpTcp() {
    if (m_tcp.failed()) {
        SetTcpOwner(0);
        m_tcp.stop();
        m_tcpConfig.port.reset();
        Log("Editor TCP worker stopped unexpectedly.");
        return;
    }
    std::optional<tcp::Result> liveResult, clipResult;
    if (const auto action = m_tcp.take(m_tcpInterrupt)) {
        const bool clip = action->verb == tcp::Verb::AnimationAsset;
        auto& result = clip ? clipResult : liveResult;
        // Only the disposable replay has a TCP phase after pointer input.
        // In Mailbox a client can spend many frames checking a single PNG.
        // Keep some frames in reserve for the next authenticated request,
        // with a hard stop even if a broken test keeps sending commands.
        if (m_replay.tcpFollowup && m_replay.passed) {
            constexpr uint64_t reserve = 256, maxFrames = 8192;
            const auto deadline = std::min(InputTick() + reserve, maxFrames);
            if (deadline > uint64_t(GetFrameBudget()))
                SetFrameBudget(int(deadline));
        }
        try {
            if (auto* sample = brush_trace::current) {
                sample->command = action->traceVerb;
                const auto label = tcp::sessionName(action->session);
                std::snprintf(sample->actor.data(), sample->actor.size(), "%s", label.c_str());
                std::replace(sample->actor.begin(), sample->actor.end(), ' ', '_');
            }
            brush_trace::Span command(&brush_trace::Sample::tcp);
            result = RunTcpAction(*action);
            // Hold the action slot through the final ownership and revision check.
            if (clip && m_tcpClip.valid())
                result.reset();
        } catch (const std::exception& e) {
            if (action->mode != tcp::WorkMode::Background && m_interaction)
                CancelGesture();
            Log(std::string("Editor TCP action failed: ") + e.what());
            result = tcp::Result{"action_failed"};
        }
    }
    if (m_tcpClip.valid() &&
        m_tcpClip.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        if (auto* sample = brush_trace::current)
            std::copy_n("anim_finish", sizeof("anim_finish"), sample->command.begin());
        brush_trace::Span command(&brush_trace::Sample::tcp);
        try {
            clipResult = FinishProjectClip();
        } catch (const std::exception& e) {
            Log(std::string("Background animation failed: ") + e.what());
            clipResult = tcp::Result{"action_failed"};
        }
    }
    m_tcp.publish({TourDirty(), m_selection.size()}, std::move(liveResult), std::move(clipResult));
    SetTcpOwner(m_tcp.owner());
}

// One complete transaction per request. Never leave a mouse button or
// brush held across requests, even if the client vanishes.
const char* EditorApp::TcpStroke(const tcp::Action& a) {
    if (!BrushActive() || !BrushOnLandscape())
        return "no_brush";
    if (m_tool == Tool::Channels && !m_ecotopes.bound(m_landscape.directory))
        return "not_ready";
    // A remote stroke must not consume a locally armed eyedropper.
    if (m_tool == Tool::Channels && m_ecotopes.pickingSample())
        return "busy";
    if (m_tool == Tool::Scatter) {
        const auto& preview = m_placement.preview;
        if (preview.dirty || !preview.ok)
            return "not_ready";
        if (!preview.compiled.usesPaintMask)
            return "no_mask";
    }
    // Explicit brush operations are scoped to this transaction, just as
    // the pen eraser overrides a tip without changing the saved preset.
    struct RestoreOp {
        int& op;
        int original;
        ecotope::Mode& mode;
        ecotope::Mode originalMode;
        ~RestoreOp() {
            op = original;
            mode = originalMode;
        }
    } restore{m_paintOp, m_paintOp, m_ecotopes.liveBrush().mode, m_ecotopes.liveBrush().mode};
    if (a.stroke == tcp::Stroke::Smooth && m_tool == Tool::Channels) {
        restore.mode = ecotope::Mode::Smooth;
    } else if (a.stroke >= tcp::Stroke::Raise) {
        if (m_tool != Tool::Sculpt)
            return "wrong_tool";
        m_paintOp = a.sculptOperation(m_paintOp);
    }
    const bool eraser = a.stroke == tcp::Stroke::Erase;
    if (!a.contactCount || a.contactCount > a.contacts.size())
        return "bad_request";
    const auto path = std::span(a.contacts).first(a.contactCount);
    glm::vec3 endpoint{};
    const auto& field = m_world->terrainSource.hfield;
    if (a.verb == tcp::Verb::Paint) {
        const auto& m = field.meta;
        for (const auto& c : path)
            if (c.x < m.originX || c.x > m.originX + m.worldSize || c.y < m.originZ ||
                c.y > m.originZ + m.worldSize)
                return "outside_map";
        BeginBrush(m_tool, UINT32_MAX);
        m_mapPainting = true;
        for (const auto& c : path) {
            const auto h = smvk::terrain::SampleHeight(field, c.x, c.y);
            const auto scales = TipPressure(c.pressure);
            endpoint = {c.x, h, c.y};
            SampleBrush({endpoint, scales.strength, scales.radius, eraser});
        }
        ReleaseBrush();
        FinishMapStroke();
    } else {
        const auto& rect = m_viewports[0].rect;
        if ((m_uiMode && !m_dockViewportVisible) || rect.w < 1 || rect.h < 1)
            return "no_viewport";
        // Preflight every contact before pressing. A miss in the middle
        // must not commit a partial gesture or leave a pending history item.
        for (const auto& c : path) {
            if (!BrushHit(0, c.x * rect.w, c.y * rect.h, endpoint))
                return "miss";
        }
        BrushPointerInput pointer{};
        pointer.inViewport = true;
        pointer.eraser = eraser;
        pointer.pen = true;
        for (size_t i = 0; i < path.size(); ++i) {
            pointer.x = path[i].x * rect.w;
            pointer.y = path[i].y * rect.h;
            pointer.pressure = path[i].pressure;
            pointer.screenX = rect.x + pointer.x;
            pointer.screenY = rect.y + pointer.y;
            pointer.pressed = i == 0;
            pointer.released = i + 1 == path.size();
            pointer.held = !pointer.released;
            ApplyBrushInput(pointer, true);
        }
    }
    m_presence.mark(m_tcpScene, a.session, endpoint);
    return nullptr;
}

tcp::Result EditorApp::RunTcpAction(const tcp::Action& a) {
    using tcp::Verb;
    if (m_replayingTour || m_replay.cycles)
        return {"not_ready"};
    const auto work = [&](tcp::WorkMode mode) {
        tcp::Result result;
        result.scene = m_tcpScene;
        result.data = tcp::WorkInfo{mode, a.session, m_projectGeneration, m_assetChanges.cursor()};
        return result;
    };
    if (a.verb == Verb::End)
        return work(tcp::WorkMode::None);
    if (a.mode == tcp::WorkMode::Background && a.verb != Verb::State) {
        if (a.verb == Verb::Start) {
            if (a.scene != m_tcpScene)
                return {"stale_scene"};
            if (!m_assetDb.IsOpen())
                return {"registry_unavailable"};
            return work(a.mode);
        }
        if (a.project != m_projectGeneration || a.scene != a.project)
            return {"stale_project"};
        return TcpProject(a);
    }
    if (a.verb != Verb::State) {
        if (a.scene != m_tcpScene)
            return {"stale_scene"};
        const auto* doc = m_ecotopes.bound(m_landscape.directory);
        if (m_dialogUp || m_recoverArmed || m_recoverRequested ||
            ((m_gameSession.Active() || m_playQueue.pending || m_playQueue.stop) &&
             a.verb != Verb::Game && a.verb != Verb::Start) ||
            m_pending.active || m_gizmoDragging || m_transposeDrag || m_volumeBrushStage ||
            m_volumeBrushDragging || m_vpBoxDragging || m_mapPainting || m_brushPressed ||
            m_interaction || (doc && doc->drawing()) ||
            (m_imgui &&
             (ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive() || ImGui::IsAnyMouseDown() ||
              ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))))
            return {"busy"};
    }
    if (a.verb == Verb::Start) {
        if (m_showExitPrompt || !m_pendingDropFiles.empty() || m_input.pen().down ||
            TaskWindowBlocking())
            return {"busy"};
        for (int i = 0; i < tour::Input::KeyCount; ++i)
            if (m_input.isKeyHeld(i))
                return {"busy"};
        for (int i = 0; i < tour::Input::MouseButtonCount; ++i)
            if (m_input.isMouseButtonHeld(i))
                return {"busy"};
        return work(a.mode);
    }
    if (a.verb == Verb::Changes)
        return TcpProject(a);
    if (a.verb == Verb::Game) {
        using Op = tcp::GameOp;
        if (a.game != Op::Status && !m_playEntry && !m_cppEntry)
            return {"no_game"};
        if (a.game == Op::Stop) {
            m_playQueue.Stop();
        } else if (a.game != Op::Status) {
            const bool restart = a.game == Op::Restart;
            const auto instance = restart ? m_playActive.instance : a.gameInstance;
            if (a.game == Op::Replay &&
                (!m_playEntry || !a.recordingBytes || a.recordingBytes > a.recording.size()))
                return {"unsupported_replay"};
            if (!GameTarget(instance).document)
                return {"invalid_instance"};
            if (!QueueGamePlay(
                    instance, restart, nullptr, std::span(a.recording).first(a.recordingBytes)))
                return {"busy"};
        }
        tcp::Result result;
        result.scene = m_tcpScene;
        auto& info = result.data.emplace<tcp::GameInfo>();
        info.entry = m_playEntry ? "v1" : m_cppEntry ? "cpp" : "none";
        info.active = m_gameSession.Active();
        info.pending = m_playQueue.stop || m_playQueue.pending.has_value();
        info.instance =
            m_playQueue.pending ? m_playQueue.pending->target.instance : m_playActive.instance;
        info.nodes = m_playBridge.metrics.nodes;
        info.bytes = m_playBridge.metrics.recordingBytes;
        std::copy_n(m_playMessage.data(),
                    std::min(m_playMessage.size(), info.message.size() - 1),
                    info.message.begin());
        return result;
    }
    if (a.verb == Verb::Orient)
        return OrientCamera(a.cameraTarget, m_activeVp, a.cameraCommand);
    if (a.verb == Verb::LayerPaint)
        return TcpLayerPaint(a);
    if (a.verb == Verb::Console) {
        using C = tcp::ConsoleOp;
        if (a.consoleOp == C::Clear || a.consoleOp == C::Level) {
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            m_consoleSelecting = false;
            m_consoleSnapshot.clear();
            if (a.consoleOp == C::Clear)
                m_console.clear();
            else
                m_console.level = a.consoleLevel;
        }
        tcp::Result result;
        result.scene = m_tcpScene;
        auto& info = result.data.emplace<tcp::ConsoleInfo>();
        info.first = m_console.first();
        info.last = m_console.last();
        info.level = m_console.level;
        info.retained = uint32_t(m_console.size());
        info.shown = uint32_t(m_console.count(info.level));
        if (a.consoleOp == C::Next) {
            info.query = true;
            const auto through = a.consoleDefault ? info.level : a.consoleLevel;
            if (auto* row = m_console.after(through, uint64_t(a.cursor))) {
                info.id = row->id;
                info.level = row->level;
                info.text = row->text;
            }
        }
        return result;
    }
    if (a.verb == Verb::Thumbnail)
        return TcpThumbnail(a);
    if (a.verb == Verb::LevelPages)
        return TcpLevelPages(a);
    // Project operations and window pacing are available without a world.
    if (a.verb == Verb::Asset || a.verb == Verb::AssetId || a.verb == Verb::Pacing ||
        a.verb == Verb::Memory)
        return TcpInspect(a);
    if (a.verb == Verb::Clip || a.verb == Verb::Machine) {
        if (m_prefabRequestClose || !m_prefabRequestedPath.empty())
            return {"busy"};
        return TcpAnimation(a);
    }
    if (a.verb == Verb::Theme) {
        if (a.theme) {
            if (*a.theme >= themeNames.size())
                return {"invalid_theme"};
            SetEditorTheme(*a.theme);
        }
        tcp::Result result;
        result.scene = m_tcpScene;
        auto& info = result.data.emplace<tcp::ThemeInfo>();
        info.index = m_theme;
        info.total = std::size(m_icons);
        for (const auto& icon : m_icons)
            info.loaded += icon.imgui != 0;
        return result;
    }
    if (a.verb == Verb::WorkspaceMode || a.verb == Verb::OpenAsset || a.verb == Verb::OpenPrefab) {
        if (a.workspace && !SetWorkspace(*a.workspace))
            return {"not_ready"};
        if (a.verb == Verb::OpenAsset || a.verb == Verb::OpenPrefab) {
            namespace fs = std::filesystem;
            std::string path;
            if (!m_assetDb.PathForGuid(a.term.data(), path) || path.empty())
                return {"invalid_asset"};
            std::error_code ec;
            const auto rel = fs::relative(path, m_projectRoot, ec);
            if (ec || rel.empty() || rel.is_absolute() || *rel.begin() == ".." ||
                !fs::is_regular_file(path, ec))
                return {"invalid_asset"};
            if (a.verb == Verb::OpenPrefab) {
                if (fs::path(path).extension() != ".tour")
                    return {"invalid_asset"};
                if (m_prefab.dirty || !m_prefabRequestedPath.empty() || m_prefabRequestClose)
                    return {"busy"};
                RequestPrefabBeside(path);
            } else if (!OpenWorkspaceAsset(path))
                return {"asset_unavailable"};
        }
        tcp::Result result;
        result.scene = m_tcpScene;
        auto& info = result.data.emplace<tcp::WorkspaceInfo>();
        info.mode = m_workspace;
        info.world = bool(m_world);
        info.prefab = bool(m_prefab.world) || !m_fullPrefabParentSnapshot.empty();
        info.graphDirty = m_stateGraph.Dirty();
        std::string guid;
        if (!m_assetsSel.empty() && m_assetDb.GuidForPath(m_assetsSel, guid) &&
            smvk::cache::IsValidAssetGuid(guid))
            std::copy(guid.begin(), guid.end(), info.selected.begin());
        return result;
    }
    if (a.verb == Verb::Particle) {
        if (m_workspace != Workspace::Particles && !(m_workspace == Workspace::World && m_world))
            return {"not_ready"};
        if (a.particle.writes() && a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if (a.particle.op == particles::Op::Stage)
            return TcpParticleStage(a.particle);
        tcp::Result result;
        result.scene = m_tcpScene;
        if (auto error = ParticleAction(a.particle, result.data.emplace<particles::Info>()))
            return {error};
        return result;
    }
    if (a.verb == Verb::Effect) {
        using particles::FileOp;
        if (m_workspace != Workspace::Particles)
            return {"not_ready"};
        if (a.effect != FileOp::Status && a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if ((a.effect == FileOp::Save || a.effect == FileOp::Copy) && !m_tcpConfig.projectWrites)
            return {"project_read_only"};
        if (auto* error = EffectAction(a.effect))
            return {error};
        tcp::Result result;
        result.scene = m_tcpScene;
        auto& info = result.data.emplace<particles::FileInfo>();
        info.dirty = m_effect.dirty;
        info.external = m_effect.external;
        if (smvk::cache::IsValidAssetGuid(m_effect.guid))
            std::copy(m_effect.guid.begin(), m_effect.guid.end(), info.guid.begin());
        info.version = m_effect.source.empty() ? 0 : AssetUpdates::revision(m_effect.source);
        return result;
    }
    if (a.verb == Verb::Panel && m_workspace == Workspace::Particles &&
        std::string_view(a.term.data()) == "stage")
        return TcpPanel(a);
    if (a.verb != Verb::State && (!m_world || m_workspace != Workspace::World))
        return {"not_ready"};
    if (a.verb == Verb::Pages)
        return TcpPages(a);
    if (a.verb == Verb::Probe)
        return TcpProbe(a);
    if (a.verb == Verb::SelectMode) {
        using S = tcp::Selection;
        if (a.selection != S::Status) {
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (a.selection == S::Cycle)
                RunCommandPaletteAction(NextSelectionAction());
            else
                RunCommandPaletteAction(a.selection == S::Face     ? ui::PaletteAction::SelectFace
                                        : a.selection == S::Vertex ? ui::PaletteAction::SelectVertex
                                                                   : ui::PaletteAction::SelectMesh);
        }
        tcp::Result result;
        result.scene = m_tcpScene;
        result.data = tcp::SelectionInfo{m_selMode == SelMode::Face     ? S::Face
                                         : m_selMode == SelMode::Vertex ? S::Vertex
                                                                        : S::Mesh};
        return result;
    }
    if (a.verb == Verb::Notes)
        return TcpNotes(a);
    if (a.verb == Verb::Lighting)
        return TcpLighting(a);
    if (a.verb == Verb::Exchange)
        return TcpExchange(a);
    if (a.verb == Verb::Resolution)
        return TcpResolution(a);
    if (a.verb == Verb::Layout) {
        using tcp::Layout;
        if (a.layout != Layout::Current && a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if (a.layout != Layout::Current && m_dragVp >= 0)
            return {"busy"};
        if (a.layout == Layout::Single || a.layout == Layout::Quad || a.layout == Layout::Light) {
            const int layout = a.layout == Layout::Light ? 2 : a.layout == Layout::Quad ? 1 : 0;
            if (layout != m_vpLayout && !SetViewportLayout(layout))
                return {"busy"};
        }
        if ((a.layout == Layout::Focus && m_uiMode) || (a.layout == Layout::Panels && !m_uiMode))
            ModalUiToggle();
        if (a.layout == Layout::HelpersMain || a.layout == Layout::HelpersAll)
            m_helpersMainOnly = a.layout == Layout::HelpersMain;
        tcp::Result result;
        result.scene = m_tcpScene;
        result.data = tcp::LayoutInfo{
            m_vpLayout == 1, m_uiMode, m_activeVp, m_helpersMainOnly, m_vpLayout == 2};
        return result;
    }
    if (a.verb == Verb::Map) {
        using M = tcp::MapAction;
        using C = tour::worldmap::Command;
        using T = tour::worldmap::Tool;
        const bool visible = m_uiMode && m_showWorldMapPanel && m_worldMapVisible;
        if (a.map != M::Status) {
            if (a.mode != tcp::WorkMode::Active)
                return {"active_required"};
            if (!visible)
                return {"map_hidden"};
            if (m_mapCommand != C::None)
                return {"busy"};
        }
        switch (a.map) {
        case M::Status:
            break;
        case M::Scene:
        case M::Channels:
            SelectMapSource(a.map == M::Channels);
            break;
        case M::Fit:
            m_mapCommand = C::Fit;
            break;
        case M::Local:
            m_mapCommand = C::Local;
            break;
        case M::Follow:
            m_mapCommand = C::Follow;
            break;
        case M::Pan:
            m_mapCommand = C::Navigate;
            break;
        case M::Pin:
            m_mapCommand = C::Pin;
            break;
        case M::Ruler:
            m_mapCommand = C::Ruler;
            break;
        case M::Paint:
            if (!m_mapHasTerrain)
                return {"no_terrain"};
            m_mapCommand = C::Paint;
            ShowBrushInspector();
            break;
        case M::Clear:
            m_mapCommand = C::Clear;
            break;
        }
        const auto& state = m_ecotopes.mapActive() ? m_ecotopes.mapState() : m_map;
        const char* tool = state.tool == T::Pin      ? "pin"
                           : state.tool == T::Ruler  ? "ruler"
                           : state.tool == T::Sculpt ? "paint"
                                                     : "pan";
        tcp::Result result;
        result.scene = m_tcpScene;
        result.data = tcp::MapInfo{visible,
                                   m_ecotopes.mapActive(),
                                   visible && m_mapHasTerrain,
                                   state.view.follow,
                                   m_mapCommand != C::None,
                                   tool,
                                   state.view.center.x,
                                   state.view.center.y,
                                   state.view.scale,
                                   m_ecotopes.opacity()};
        return result;
    }
    if (a.verb == Verb::Panel)
        return TcpPanel(a);
    if (a.verb == Verb::Workshop)
        return TcpWorkshop(a);
    if (a.node != UINT32_MAX) {
        if (!tour::IsLiveSlot(m_world->m_hierarchy, a.node) || m_deletedNodes.contains(a.node) ||
            (InDisabledRefSubtree(a.node) && !m_disabledRefRoots.contains(a.node)))
            return {"invalid_node"};
    }
    const auto stampCount = [&]() -> size_t {
        const auto& stamps = m_placement.paintStamps;
        const auto it = stamps.find(m_placement.active);
        return it == stamps.end() ? 0 : it->second.size();
    };
    const bool stroke = a.verb == Verb::Stroke || a.verb == Verb::Paint;
    const auto before = stroke && m_tool == Tool::Scatter ? stampCount() : 0;
    switch (a.verb) {
    case Verb::State:
        break;
    case Verb::SelectExport: {
        const auto key = FindExportSettingsNode();
        if (key == UINT32_MAX)
            return {"not_found"};
        SelectNonDag(NonDagKind::ExportSettings, key);
        m_revealNode = UINT32_MAX;
        break;
    }
    case Verb::SelectWorld:
        SelectWorldNode();
        m_revealNode = UINT32_MAX;
        break;
    case Verb::Select:
    case Verb::Toggle:
    case Verb::Range:
        if (a.verb == Verb::Toggle)
            ToggleSelection(a.node);
        else if (a.verb == Verb::Range) {
            if (!m_showOutlinerPanel)
                return {"not_visible"};
            // A topology edit can invalidate last frame's visible order.
            m_outliner.update(m_world->m_hierarchy,
                              m_world->gpuSceneTopologyRevision,
                              m_deletedNodes,
                              m_disabledRefRoots,
                              m_filterBuf,
                              m_revealNode);
            const auto& order = m_outliner.order;
            if (m_outliner.searching() ||
                std::find(order.begin(), order.end(), a.node) == order.end() ||
                std::find(order.begin(), order.end(), m_selected) == order.end())
                return {"not_visible"};
            SelectRange(a.node);
        } else
            SetSelection(a.node);
        m_revealNode = m_selected;
        break;
    case Verb::Marquee:
    case Verb::AddMarquee: {
        const auto& vp = m_viewports[0];
        const auto& rect = vp.rect;
        if ((m_uiMode && !m_dockViewportVisible) || rect.w < 1 || rect.h < 1 ||
            vp.viewMode == ViewMode::FlatUv0 || vp.viewMode == ViewMode::FlatUv1)
            return {"no_viewport"};
        if (m_tool != Tool::Select || m_selMode != SelMode::Mesh)
            return {"not_selecting"};
        const auto& p = a.points;
        ApplyBoxSelect(vp,
                       {p[0] * rect.w, p[1] * rect.h},
                       {p[2] * rect.w, p[3] * rect.h},
                       a.verb == Verb::AddMarquee);
        break;
    }
    case Verb::Rename:
        if (m_tool != Tool::Select || m_selMode != SelMode::Mesh)
            return {"not_selecting"};
        if (m_selection.size() != 1 || m_selected != a.node)
            return {"selection_changed"};
        CommitNodeName(a.node, a.tag.data());
        break;
    case Verb::Group:
    case Verb::Parent:
    case Verb::Unparent: {
        if (m_tool != Tool::Select || m_selMode != SelMode::Mesh)
            return {"not_selecting"};
        if (m_selection.empty() || !tour::IsLiveSlot(m_world->m_hierarchy, m_selected))
            return {"no_selection"};
        const auto parent = a.verb == Verb::Group    ? UINT32_MAX
                            : a.verb == Verb::Parent ? m_selected
                                                     : 0u;
        if (!ChangeHierarchy(m_selection, parent))
            return {"invalid_hierarchy"};
        break;
    }
    case Verb::Snap:
        if (const auto error = SnapToTerrain(a.ground, a.points[0], a.points[1]))
            return {error};
        break;
    case Verb::Offset:
    case Verb::Spin:
    case Verb::Resize: {
        if (m_tool != Tool::Select || m_selMode != SelMode::Mesh)
            return {"not_selecting"};
        if (m_selection.empty() || !tour::IsLiveSlot(m_world->m_hierarchy, m_selected))
            return {"no_selection"};
        const auto& p = a.points;
        auto mode = GizmoMode::Translate;
        glm::vec3 value(p[0], p[1], p[2]);
        glm::quat rotation(1.f, 0.f, 0.f, 0.f);
        if (a.verb == Verb::Spin) {
            mode = GizmoMode::Rotate;
            const auto axis = glm::normalize(glm::dvec3(value));
            rotation = glm::angleAxis(glm::radians(std::remainder(p[3], 360.f)), glm::vec3(axis));
        } else if (a.verb == Verb::Resize) {
            mode = GizmoMode::Scale;
            value = glm::vec3(p[0]);
        }
        if (!BeginTransformSelection(GizmoPivotPoint(), false))
            return {"invalid_transform"};
        if (!PreviewTransformSelection(mode, value, rotation)) {
            CancelTransformSelection();
            return {"invalid_transform"};
        }
        FinishTransformSelection(mode);
        break;
    }
    case Verb::Clear:
        ClearSelection();
        m_revealNode = UINT32_MAX;
        break;
    case Verb::Tool:
        if (a.tool == tcp::Tool::Probe && a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if (a.tool != tcp::Tool::Select && a.tool != tcp::Tool::Probe && !m_landscape.loaded())
            return {"no_terrain"};
        switch (a.tool) {
        case tcp::Tool::Select:
            ActivateTool(Tool::Select);
            break;
        case tcp::Tool::Probe:
            ActivateTool(Tool::Probe);
            break;
        case tcp::Tool::Sculpt:
            ActivateTool(Tool::Sculpt);
            break;
        case tcp::Tool::Scatter:
            ActivateTool(Tool::Scatter);
            break;
        case tcp::Tool::Channels:
            ActivateTool(Tool::Channels);
            break;
        default:
            return {"unknown_tool"};
        }
        break;
    case Verb::Stroke:
    case Verb::Paint:
        if (const auto* err = TcpStroke(a))
            return {err};
        break;
    case Verb::Undo:
    case Verb::Redo:
        if (a.history == tcp::History::Focus) {
            a.verb == Verb::Redo ? ModalRedo() : ModalUndo();
        } else {
            if (a.history == tcp::History::Channels && !m_ecotopes.bound(m_landscape.directory))
                return {"not_ready"};
            const auto target = a.history == tcp::History::Scatter    ? Tool::Scatter
                                : a.history == tcp::History::Channels ? Tool::Channels
                                                                      : Tool::Select;
            ToolHistory(a.verb == Verb::Redo, target);
        }
        break;
    default:
        return TcpInspect(a);
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    // Only completed spatial commands supply a target. Polls, history and
    // failed actions must never refresh another edit's pointer.
    switch (a.verb) {
    case Verb::Select:
    case Verb::Toggle:
    case Verb::Range:
        if (tour::IsLiveSlot(m_world->m_hierarchy, a.node))
            m_presence.mark(
                m_tcpScene, a.session, glm::vec3(m_world->m_hierarchy.globalTransform[a.node][3]));
        break;
    case Verb::Marquee:
    case Verb::AddMarquee:
    case Verb::Group:
    case Verb::Parent:
    case Verb::Unparent:
    case Verb::Snap:
    case Verb::Offset:
    case Verb::Spin:
    case Verb::Resize:
        if (!m_selection.empty() && tour::IsLiveSlot(m_world->m_hierarchy, m_selected))
            m_presence.mark(m_tcpScene, a.session, GizmoPivotPoint());
        break;
    default:
        break;
    }
    result.selected = m_selection.size();
    result.primary = m_selected;
    switch (ActiveInspectorPage()) {
    case InspectorPage::Empty:
        break;
    case InspectorPage::Node:
        result.inspector = "node";
        break;
    case InspectorPage::ExportSettings:
        result.inspector = "export";
        break;
    case InspectorPage::World:
        result.inspector = "world";
        break;
    case InspectorPage::Asset:
        result.inspector = "asset";
        break;
    case InspectorPage::Material:
        result.inspector = "material";
        break;
    }
    result.tool = m_tool == Tool::Select     ? tcp::Tool::Select
                  : m_tool == Tool::Sculpt   ? tcp::Tool::Sculpt
                  : m_tool == Tool::Scatter  ? tcp::Tool::Scatter
                  : m_tool == Tool::Probe    ? tcp::Tool::Probe
                  : m_tool == Tool::Channels ? tcp::Tool::Channels
                                             : tcp::Tool::Other;
    result.undo = UndoDepth();
    result.redo = RedoDepth();
    result.heights = m_landscape.edited.size();
    result.stamps = stampCount();
    if (stroke && m_tool == Tool::Sculpt) {
        result.changed = m_landscape.lastStrokeSamples;
        result.raised = m_landscape.lastStrokeRaised;
    }
    if (stroke && m_tool == Tool::Scatter)
        result.changed = result.stamps - before;
    if (const auto* doc = m_ecotopes.bound(m_landscape.directory)) {
        result.masks = doc->dirtyCount();
        if (stroke && m_tool == Tool::Channels)
            result.changed = doc->lastStrokeTiles();
    }
    result.tourDirty = TourDirty();
    return result;
}
} // namespace editor

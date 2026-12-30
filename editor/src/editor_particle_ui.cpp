// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_particle_lab.h"
#include "editor_particle_stage.h"
#include <imgui_internal.h>

namespace editor {
namespace {
using particles::Kind;
using particles::Op;
using particles::Property;
using Request = particles::Command;
const char* particleTitle(Kind kind, bool asset) {
    return asset && kind == Kind::Anchor ? "Effect origin" : particles::title(kind);
}

template <bool Asset> graphui::NodeStyle particleStyle(const tour::Node& node) {
    auto kind = particles::kindOf(node.type);
    return {particleTitle(kind, Asset),
            kind == Kind::Emitter  ? IM_COL32(147, 84, 38, 255)
            : kind == Kind::Height ? IM_COL32(88, 78, 140, 255)
                                   : IM_COL32(28, 103, 103, 255)};
}

void fitGraph(graphui::CanvasState& canvas, ImVec2 size) {
    if (canvas.positions.empty())
        return;
    auto lo = canvas.positions.begin()->second, hi = lo;
    for (const auto& [id, p] : canvas.positions) {
        lo.x = std::min(lo.x, p.x);
        lo.y = std::min(lo.y, p.y);
        hi.x = std::max(hi.x, p.x);
        hi.y = std::max(hi.y, p.y);
    }
    const float w = hi.x - lo.x + 178.f, h = hi.y - lo.y + 77.f;
    canvas.zoom = std::clamp(std::min((size.x - 60) / w, (size.y - 64) / h), .4f, 1.15f);
    canvas.panX = (size.x - 18 - w * canvas.zoom) * .5f - lo.x * canvas.zoom;
    canvas.panY = (size.y - 18 - h * canvas.zoom) * .5f - lo.y * canvas.zoom;
}
} // namespace

using particles::Transport;
void EditorApp::DrawParticleStage(ImVec2 anchor, ImVec2 area) {
    auto& lab = ActiveParticleLab();
    auto& p = lab.playback;
    constexpr auto title = "Particle Preview";
    const bool asset = m_workspace == Workspace::Particles;
    const bool pinned = asset && area.x > 0 && area.y > 0;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollWithMouse;
    m_panelWindows.prepare(title, !asset);
    if (pinned) {
        // Keep the preview in the library column without consuming graph
        // width or obscuring the asset grid. Never move a native popup.
        ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
        ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
        ImGui::SetNextWindowPos(anchor);
        ImGui::SetNextWindowSize(area);
        flags |= ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    } else if (!m_panelWindows.separate(title)) {
        ImGui::SetNextWindowSize({548, 440}, ImGuiCond_FirstUseEver);
    }
    if (!ImGui::Begin(title, &lab.showStage, flags)) {
        ImGui::End();
        return;
    }
    lab.focused |= ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    auto control = [&](Transport action, uint32_t id = 0, std::array<float, 3> camera = {}) {
        Request c{Op::Stage, id};
        c.control = action;
        c.value = camera;
        particles::Info result;
        ParticleAction(c, result);
    };
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    const auto fit = [&](const char* label) {
        const auto& style = ImGui::GetStyle();
        if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + style.FramePadding.x * 2 +
                ImGui::CalcTextSize(label).x <=
            right)
            ImGui::SameLine();
    };
    const bool solo = p.mode == particles::PreviewMode::Solo;
    const auto text = solo ? "Emitter " + std::to_string(p.solo)
                      : p.mode == particles::PreviewMode::Graph ? std::string("Live graph")
                                                                : std::string("Choose source");
    ImGui::SetNextItemWidth(154);
    if (ImGui::BeginCombo("##audition", text.c_str())) {
        if (ImGui::Selectable("Live graph", p.mode == particles::PreviewMode::Graph))
            control(Transport::Graph);
        for (auto& [id, node] : lab.graph.topology.nodes) {
            if (node.type != tour::kEmitter ||
                (!lab.graph.programs.contains(id) &&
                 lab.graph.attrs.at(id).renderMode != tour::kBillboardRender))
                continue;
            const auto title = "Emitter " + std::to_string(id);
            if (ImGui::Selectable(title.c_str(), p.solo == id))
                control(Transport::Solo, id);
        }
        ImGui::EndCombo();
    }
    if (asset && ui::PanelWindows::available()) {
        const bool detached = m_panelWindows.separate(title);
        const char* action = detached ? "Dock preview" : "Detach";
        fit(action);
        if (ImGui::Button(action))
            m_panelWindows.request(title, !detached);
    }
    if (p.mode == particles::PreviewMode::Off) {
        ImGui::TextWrapped(
            "Choose an emitter to preview at the origin or inspect live graph sources.");
        ImGui::End();
        return;
    }
    fit("Pause   Step   Restart   Home      ");
    if (ImGui::Button(p.playing ? "Pause" : "Play"))
        control(p.playing ? Transport::Pause : Transport::Play);
    fit("Step");
    if (ImGui::Button("Step"))
        control(Transport::Step);
    fit("Restart");
    if (ImGui::Button("Restart"))
        control(Transport::Restart);
    fit("Home");
    if (ImGui::Button("Home"))
        control(Transport::Camera,
                0,
                p.mode == particles::PreviewMode::Solo ? particles::Playback{}.camera
                                                       : std::array<float, 3>{0, 25, 16});
    const auto space = ImGui::GetContentRegionAvail();
    const bool compact = space.x < 400 || space.y < 240;
    ImGui::TextDisabled("%.2f s    %.2f m", p.seconds, p.camera[2]);
    if (!compact) {
        ImGui::SameLine();
        ImGui::TextDisabled("RMB orbit    Ctrl + RMB zoom");
    } else
        ImGui::SetItemTooltip("Right drag orbits. Ctrl + right drag or wheel zooms.");
    if (p.mode == particles::PreviewMode::Graph && lab.rows.empty() && lab.origins.empty()) {
        ImGui::TextWrapped("No live sprites. Use the lit world view with connected point sources. "
                           "Mesh emitters use the world viewport.");
        ImGui::End();
        return;
    }
    if (p.mode == particles::PreviewMode::Graph && lab.meshes > lab.origins.size())
        ImGui::TextDisabled("World mesh bins stay in the scene.");
    const auto stats = [&] {
        if (auto id = m_particleStage->screenSink) {
            auto& s = m_particleStage->screen;
            const auto& r = s.stats();
            constexpr const char* phases[] = {"Idle", "Pending", "Frozen", "Retiring"};
            ImGui::TextDisabled("#%u   %s   %u shards   %.2f MiB   %llu dropped",
                                id,
                                phases[size_t(s.phase())],
                                r.pieces,
                                double(r.bytes) / 1048576,
                                static_cast<unsigned long long>(r.dropped));
            if (!r.warning.empty())
                ImGui::TextWrapped("%s", r.warning.c_str());
        }
        for (auto& [id, burst] : m_particleStage->bursts) {
            auto& report = burst.stats();
            const auto& c = report.counts;
            ImGui::TextDisabled("#%u   %u / %u   %u dropped   %u expired   %.1f KiB%s",
                                id,
                                c.granted,
                                c.requested,
                                c.dropped,
                                c.expired,
                                double(report.bytes) / 1024,
                                report.released ? "   Released" : "");
            if (report.hasMeasurement) {
                const auto& m = report.measured;
                ImGui::TextDisabled("GPU %u/%u   %u dropped   %u expired   %llu frames ago",
                                    m.granted,
                                    m.requested,
                                    m.dropped,
                                    m.expired,
                                    static_cast<unsigned long long>(report.measurementAge));
            }
            if (!report.warning.empty())
                ImGui::TextWrapped("%s", report.warning.c_str());
        }
    };
    if (lab.motionSink() && m_particleStage) {
        // Several mesh sinks must never push the preview itself out of the panel.
        if (compact || m_particleStage->bursts.size() + (m_particleStage->screenSink != 0) > 1) {
            fit("Stats");
            if (ImGui::SmallButton("Stats"))
                ImGui::OpenPopup("##stage_stats");
            if (ImGui::BeginPopup("##stage_stats")) {
                stats();
                ImGui::EndPopup();
            }
        } else {
            ImGui::PushTextWrapPos(0.f);
            stats();
            ImGui::PopTextWrapPos();
        }
    }
    auto room = ImGui::GetContentRegionAvail();
    float width = std::min(room.x, room.y * 1.6f);
    if (width > 32) {
        if (ImTextureID image = PrepareParticleStage()) {
            m_particleStageWanted = true;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (room.x - width) * .5f);
            ImGui::Image(image, {width, width / 1.6f});
            auto& io = ImGui::GetIO();
            const auto corner = ImGui::GetItemRectMin();
            ImGui::SetCursorScreenPos(corner);
            ImGui::InvisibleButton(
                "##orbitStage", {width, width / 1.6f}, ImGuiButtonFlags_MouseButtonRight);
            const bool compass =
                DrawCameraCompass(orientation::Target::Particles, 0, corner, {width, width / 1.6f});
            auto cam = p.camera;
            if (!compass && ImGui::IsItemActive()) {
                if (io.KeyCtrl)
                    cam[2] = std::clamp(cam[2] * DragScale(io.MouseDelta.y), .25f, 100000.f);
                else {
                    cam[0] = std::remainder(cam[0] - io.MouseDelta.x * .35f, 360.f);
                    cam[1] = std::clamp(cam[1] + io.MouseDelta.y * .35f, -89.f, 89.f);
                }
            }
            if (!compass && ImGui::IsItemHovered() && io.MouseWheel)
                cam[2] = std::clamp(cam[2] * std::pow(1.15f, -io.MouseWheel), .25f, 100000.f);
            if (cam != p.camera)
                control(Transport::Camera, 0, cam);
        } else
            ImGui::TextWrapped("The GPU particle preview is unavailable.");
    }
    ImGui::End();
}

void EditorApp::DrawParticleSourcePanel() {
    auto& lab = ActiveParticleLab();
    ImGui::SetNextWindowSize({1020, 560}, ImGuiCond_FirstUseEver);
    m_panelWindows.prepare("Particle Lab");
    if (!ImGui::Begin("Particle Lab", &m_showParticleSourcePanel)) {
        ImGui::End();
        return;
    }
    lab.focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (!m_world) {
        ImGui::TextWrapped("Open a terrain or scene to edit its particle graph.");
        ImGui::End();
        return;
    }
    DrawParticleGraphBody();
    ImGui::End();
}
void EditorApp::DrawParticleGraphBody() {
    auto& lab = ActiveParticleLab();
    auto& canvas = lab.canvas;
    const bool asset = m_workspace == Workspace::Particles;
    auto execute = [&](Request request, bool continuation = false) {
        particles::Info reply;
        return ParticleAction(
                   request, reply, continuation, request.op == Op::Move && ImGui::IsMouseDown(0)) ==
               nullptr;
    };
    particles::Info state;
    lab.apply({}, state);
    auto& topology = lab.graph.topology;
    if (ImGui::BeginCombo("##particleAdd", "Add", ImGuiComboFlags_WidthFitPreview)) {
        ImGui::SeparatorText("Point sources");
        for (auto k : {Kind::Anchor,
                       Kind::Terrain,
                       Kind::Placement,
                       Kind::Painted,
                       Kind::Height,
                       Kind::Emitter}) {
            if (k == Kind::Height)
                ImGui::SeparatorText("Processing");
            if (ImGui::Selectable(particleTitle(k, asset))) {
                Request c{Op::Add};
                c.kind = k;
                const auto selected = lab.selected();
                auto emitter = [&](uint32_t node) {
                    return topology.nodes.contains(node) &&
                           topology.nodes.at(node).type == tour::kEmitter;
                };
                if (k == Kind::Emitter)
                    c.to = emitter(selected) ? 0 : selected;
                else if (k != Kind::Height) {
                    if (emitter(selected))
                        c.to = selected;
                    else
                        for (auto& [id, node] : topology.nodes)
                            if (emitter(id)) {
                                c.to = id;
                                break;
                            }
                }
                execute(c);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!state.undo);
    if (ImGui::Button("Undo"))
        ParticleShortcut(Op::Undo);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!state.redo);
    if (ImGui::Button("Redo"))
        ParticleShortcut(Op::Redo);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Fit"))
        lab.fit = true;
    if (ImGui::GetContentRegionAvail().x > 400.f)
        ImGui::SameLine();
    if (ImGui::Button("Preview graph")) {
        Request c{Op::Stage};
        c.control = Transport::Graph;
        execute(c);
    }
    if (ImGui::GetContentRegionAvail().x > 660.f) {
        ImGui::SameLine();
        ImGui::TextDisabled("%zu nodes    %zu wires", topology.nodes.size(), topology.links.size());
    }
    if (asset && !lab.billboards && !lab.meshes) {
        ImGui::TextDisabled("Solo a billboard or connect an effect origin for preview.");
    } else if (!asset && m_previewUnlit) {
        if (ImGui::Button("Use lit viewport"))
            m_viewports[0].viewMode = ViewMode::Lit;
        ImGui::SameLine();
        ImGui::TextDisabled("Simulation paused in editing views");
    } else {
        ImGui::Text("Emitter rows    %u sprites    %u meshes    / 11", lab.billboards, lab.meshes);
    }
    if (!lab.notice.empty())
        ImGui::TextColored({1.f, .72f, .28f, 1.f}, "%s", lab.notice.c_str());
    else if (!lab.diagnostic.empty())
        ImGui::TextWrapped("%s", lab.diagnostic.c_str());
    else if (!asset && !lab.billboards && !lab.meshes)
        ImGui::TextDisabled("No points. Add an orbit target or terrain source.");
    else
        ImGui::TextDisabled("Click an output, then an input. Middle drag pans. Scroll to zoom.");
    const auto room = ImGui::GetContentRegionAvail();
    bool side = room.x >= 760.f;
    ImVec2 area{std::max(160.f, room.x - (side ? 292.f : 0)),
                std::max(160.f, room.y - (side ? 0 : 220.f))};
    if (lab.fit) {
        fitGraph(canvas, area);
        lab.fit = false;
    }
    auto event = graphui::DrawCanvas(topology,
                                     canvas,
                                     "particle graph",
                                     area,
                                     UINT32_MAX,
                                     asset ? particleStyle<true> : particleStyle<false>);
    if (event.moveNode != UINT32_MAX) {
        Request c{Op::Move, event.moveNode};
        c.value = {event.destination.x, event.destination.y};
        execute(c, !event.beginMove);
    }
    if (event.connect)
        execute({Op::Connect, event.from, event.to});
    if (side)
        ImGui::SameLine();
    if (ImGui::BeginChild(
            "##particleDetails", ImVec2(0, side ? 0 : 210.f), ImGuiChildFlags_Borders)) {
        auto node = lab.selected();
        if (canvas.selectedLink > 0 && topology.links.contains(uint32_t(canvas.selectedLink))) {
            auto link = topology.links.at(uint32_t(canvas.selectedLink));
            ImGui::Text("Wire %u", link.id);
            ImGui::TextDisabled("Points from %u to %u", link.from, link.to);
            if (ImGui::Button("Insert height filter"))
                execute({Op::Insert, link.id});
            if (ImGui::Button("Disconnect"))
                execute({Op::Disconnect, link.id});
        } else if (node && topology.nodes.contains(node)) {
            auto k = particles::kindOf(topology.nodes.at(node).type);
            ImGui::Text("%s   #%u", particleTitle(k, asset), node);
            ImGui::Separator();
            ImGui::PushID(int(node));
            auto a = lab.graph.attrs.at(node);
            auto* gestures = ImGui::GetStateStorage();
            const auto drag = ImGui::GetID("##changedControl");
            if (!ImGui::IsMouseDown(0) || ImGui::IsMouseClicked(0))
                gestures->SetInt(drag, 0);
            auto parameter =
                [&](Property prop, std::array<float, 3> values, bool continuous = true) {
                    Request c{Op::Set, node};
                    c.property = prop;
                    c.value = values;
                    // The initial press on a drag control usually changes nothing.
                    // Start history at the first successful value change.
                    auto active = continuous && ImGui::IsMouseDown(0) ? ImGui::GetActiveID() : 0;
                    particles::Info result;
                    if (!ParticleAction(c,
                                        result,
                                        active && int(active) == gestures->GetInt(drag, 0),
                                        active != 0) &&
                        result.changed)
                        gestures->SetInt(drag, int(active));
                };
            ImGui::PushItemWidth(-96);
            if (k == Kind::Emitter) {
                using particles::Motion;
                auto motion = [&](Motion op, float value = 0, bool continuous = false) {
                    Request c{Op::MotionProgram, node};
                    c.motion = op;
                    c.value[0] = value;
                    auto active = continuous && ImGui::IsMouseDown(0) ? ImGui::GetActiveID() : 0;
                    particles::Info result;
                    if (!ParticleAction(c,
                                        result,
                                        active && int(active) == gestures->GetInt(drag, 0),
                                        active != 0) &&
                        result.changed)
                        gestures->SetInt(drag, int(active));
                    return result.motion;
                };
                particles::MotionInfo info;
                if (asset) {
                    info = motion(Motion::Inspect);
                    int preset = int(info.kind) - 1;
                    if (ImGui::Combo("Behavior",
                                     &preset,
                                     "Continuous\0Assemble wall\0Follow surface\0Screen "
                                     "break\0Skinned panel\0"))
                        info = motion(Motion(preset + 1));
                }
                bool authored = info.kind != Motion::Continuous;
                if ((authored || a.renderMode == tour::kBillboardRender) &&
                    ImGui::Button("Solo emitter")) {
                    Request c{Op::Stage, node};
                    c.control = Transport::Solo;
                    execute(c);
                }
                if (authored) {
                    ImGui::SameLine();
                    if (ImGui::Button("Restart")) {
                        Request c{Op::Stage, node};
                        c.control = Transport::Solo;
                        execute(c);
                        c.control = Transport::Restart;
                        execute(c);
                    }
                    const auto flags = ImGuiSliderFlags_AlwaysClamp;
                    auto scalar =
                        [&](Motion field, const char* label, float value, float lo, float hi) {
                            if (ImGui::DragFloat(label, &value, .01f, lo, hi, "%.3f", flags))
                                motion(field, value, true);
                        };
                    auto integer =
                        [&](Motion field, const char* label, uint32_t value, int lo, int hi) {
                            int temp = int(value);
                            if (ImGui::DragInt(label, &temp, 1, lo, hi, "%d", flags))
                                motion(field, float(temp), true);
                        };
                    ImGui::SeparatorText("Spawn");
                    integer(Motion::Count, "Count", info.count, 1, 65536);
                    integer(Motion::Seed, "Seed", info.seed, 0, 16777215);
                    scalar(Motion::Life, "Life (s)", info.life, 1.f / 60, 600);
                    if (info.kind == Motion::Wall) {
                        scalar(Motion::Radius, "Scatter (m)", info.radius, 0, 1000);
                        scalar(Motion::Delay, "Row delay (s)", info.delay, 0, 600);
                        ImGui::SeparatorText("Critical spring");
                        scalar(Motion::Settle, "Settle (s)", info.settle, .001f, 600);
                    } else if (info.kind == Motion::Surface || info.kind == Motion::Skinned) {
                        ImGui::SeparatorText("Surface attachment");
                        scalar(Motion::Offset, "Offset (m)", info.offset, -100, 100);
                        scalar(Motion::Release, "Release (s)", info.release, 0, 600);
                        scalar(Motion::Limit, "Max m/s", info.limit, 0, 1000);
                    } else
                        scalar(Motion::Strength, "Impulse", info.strength, 0, 100);
                    if (info.kind != Motion::Fracture &&
                        ImGui::ColorEdit3("Tint", &a.color.x, ImGuiColorEditFlags_Float))
                        parameter(Property::Color, {a.color.x, a.color.y, a.color.z});
                    const auto& program = lab.graph.programs.at(node);
                    auto plan = tour::motion::compile("effect", node, program);
                    if (ImGui::TreeNode("Compiled program")) {
                        ImGui::TextDisabled("Kernel %llx",
                                            static_cast<unsigned long long>(info.key));
                        ImGui::TextWrapped("%s   %s", plan.target.c_str(), plan.prototype.c_str());
                        for (auto id : plan.order)
                            ImGui::BulletText(
                                "%u  %s", id, program.graph.nodes.at(id).type.c_str());
                        ImGui::TreePop();
                    }
                } else {
                    int mode = int(a.renderMode);
                    if (ImGui::Combo("Renderer", &mode, "Billboard\0Mesh\0"))
                        parameter(Property::Mesh, {mode ? float(a.meshId) : -1.f}, false);
                    if (a.renderMode == tour::kMeshRender) {
                        int bin = int(a.meshId);
                        if (ImGui::SliderInt(
                                "Mesh bin", &bin, 0, int(smvk::kMeshParticlesMaxBins) - 1))
                            parameter(Property::Mesh, {float(bin)});
                        ImGui::TextWrapped("Requires a registered placement mesh bin.");
                    }
                    constexpr auto flags = ImGuiSliderFlags_AlwaysClamp;
                    if (ImGui::DragFloat("Rate / s", &a.rate, .5f, 0, 500, "%.1f", flags))
                        parameter(Property::Rate, {a.rate});
                    if (ImGui::DragFloat("Life (s)", &a.lifetime, .05f, .1f, 20, "%.2f", flags))
                        parameter(Property::Lifetime, {a.lifetime});
                    if (ImGui::DragFloat("Radius (m)", &a.radius, .01f, 0, 100, "%.2f", flags))
                        parameter(Property::Radius, {a.radius});
                    if (ImGui::DragFloat("Speed", &a.speed, .01f, 0, 10, "%.2f", flags))
                        parameter(Property::Speed, {a.speed});
                    if (ImGui::DragFloat("Start (m)", &a.sizeStart, .01f, .001f, 5, "%.3f", flags))
                        parameter(Property::Size, {a.sizeStart, a.sizeEnd});
                    if (ImGui::DragFloat("End (m)", &a.sizeEnd, .01f, .001f, 8, "%.3f", flags))
                        parameter(Property::Size, {a.sizeStart, a.sizeEnd});
                    if (ImGui::ColorEdit3("Tint", &a.color.x, ImGuiColorEditFlags_Float))
                        parameter(Property::Color, {a.color.x, a.color.y, a.color.z});
                }
            } else if (k == Kind::Height) {
                if (ImGui::DragFloat(
                        "Min Y", &a.minY, 1.f, -1e6f, a.maxY, "%.2f", ImGuiSliderFlags_AlwaysClamp))
                    parameter(Property::Height, {a.minY, a.maxY});
                if (ImGui::DragFloat(
                        "Max Y", &a.maxY, 1.f, a.minY, 1e6f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
                    parameter(Property::Height, {a.minY, a.maxY});
            } else if (k == Kind::Anchor) {
                ImGui::TextWrapped(
                    asset
                        ? "Emit at the local effect origin."
                        : "Emit at the viewport orbit target. Focus a point to move the preview.");
            } else if (k == Kind::Placement) {
                ImGui::TextWrapped("Uses accepted points from the active scatter preview.");
            } else if (k == Kind::Terrain || k == Kind::Painted) {
                if (ImGui::InputInt("Source", &a.selector))
                    parameter(Property::Selector, {float(a.selector)}, false);
                ImGui::TextWrapped(
                    "%s",
                    k == Kind::Terrain
                        ? "Use -1 for a local 3 x 3 terrain patch around the orbit target, or "
                          "enter a terrain group ID."
                        : "Use -1 for all saved point strokes or enter a stroke ID.");
            }
            ImGui::PopItemWidth();
            if (ImGui::Button("Remove node"))
                ParticleShortcut(Op::Remove);
            ImGui::PopID();
        } else
            ImGui::TextWrapped("Select a node or wire.");
    }
    ImGui::EndChild();
}
} // namespace editor

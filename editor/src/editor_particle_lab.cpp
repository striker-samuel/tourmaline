// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include <Engine/Graph/procedural_frame.h>
#include <glm/gtc/matrix_transform.hpp>

namespace editor {
void EditorApp::UpdateDesktop() {
    if (!m_desktop.Active())
        return;
    const auto count = m_world ? unsigned(m_world->m_hierarchy.hierarchy.size()) : 0u;
    int selected = m_desktop.TakeSelection();
    if (selected >= 0 && unsigned(selected) < count &&
        tour::IsLiveSlot(m_world->m_hierarchy, unsigned(selected)))
        SetSelection(unsigned(selected));
    switch (m_desktop.TakeAction()) {
    case Desktop::Action::Lab:
        SetParticleLab(!m_desktop.control.lab);
        break;
    case Desktop::Action::Graph:
        m_proceduralGraph.show = !m_proceduralGraph.show;
        break;
    case Desktop::Action::Frame:
        if (m_world)
            FrameSelection();
        break;
    default:
        break;
    }
    m_desktop.Tree(
        m_world.get(),
        m_sceneChangeRevision,
        count,
        m_selected,
        [&](unsigned i) {
            const auto& scene = m_world->m_hierarchy;
            if (!tour::IsLiveSlot(scene, i))
                return std::string{};
            auto name = tour::getNodeName(scene, int(i));
            return name.empty() ? std::string("Node ") + std::to_string(i) : std::string(name);
        },
        [&](unsigned i) { return int(m_world->m_hierarchy.hierarchy[i].parent); });
}
void EditorApp::SetParticleLab(bool enabled) {
    auto& c = m_desktop.control;
    c.lab = enabled;
    m_proceduralGraph.previewInLab = enabled;
    if (!enabled) {
        if (m_desktop.Active() && c.lab == false)
            c.status = "Lab stopped";
        return;
    }
    m_labFailed = false;
    if (!m_desktop.Active() && !m_world)
        return; // boot request, before Initialize
    m_uiMode = m_showViewportPanel = true;
    if (m_vpLayout != 0)
        ModalVpLayoutToggle();
    m_activeVp = 0;
    ActiveViewMode() = ViewMode::Lit;
    m_desktop.ShowLab();
}

void EditorApp::UpdateLabBoundary(float dt) {
    auto& c = m_desktop.control;
    m_labRendered = false;
    c.streams = 0;
    if (!m_world || !m_prefabRectFresh || m_vpLayout != 0 || !m_uiMode || !m_dockViewportVisible ||
        m_dockStageDetached) {
        c.status = "Use the docked single Lit viewport";
        return;
    }
    if (!m_labWorld) {
        // Reuse the secondary render slot. Leave a prefab document (including its
        // unsaved undo history) intact while its renderer is parked.
        DetachSecondaryRenderer();
        m_labWorld = tour::MakeProcess<tour::World>();
        m_labWorld->ResolveAndFixup_pages();
        m_prefabCanvasSize = {};
        m_labTime = 0;
        m_labTick = 0;
    }
    auto& scene = m_labWorld->m_hierarchy;
    const auto& source = m_world->m_hierarchy;
    scene.environment = source.environment;
    scene.defaultEnvironment = source.defaultEnvironment;
    scene.envAuthored = source.envAuthored;
    scene.renderSettings = source.renderSettings;
    scene.hasRenderSettings = source.hasRenderSettings;
    if (m_labFailed)
        return;
    if (!m_prefabRenderer) {
        auto renderer = tour::MakeProcess<tour::WorldRenderer>(*this);
        auto cfg = tour::WorldRendererConfig::Minimal();
        cfg.particles = cfg.forwardPlusPrepass = cfg.forwardPlusCull = true;
        cfg.bloom = cfg.skydome = true;
        renderer->Configure(cfg, m_runConfig);
        renderer->SetBorrowedWorld(m_labWorld.get());
        renderer->SetInlineOutput(true);
        if (!renderer->onAttach()) {
            c.status = "Particle renderer unavailable";
            Log(c.status);
            m_labFailed = true;
            return;
        }
        m_prefabRenderer = std::move(renderer);
        m_prefabRendererValid = true;
        auto quality = m_renderQuality;
        quality.giMode = int(tour::AmbientMode::SkyIbl);
        quality.rayTracedSunShadowsEnabled = false;
        quality.opacityMicromapsEnabled = false;
        m_prefabRenderer->PushRenderQuality(quality);
    }
    if (c.reset) {
        m_proceduralGraph.Restart();
        m_labTime = 0;
        c.reset = false;
        c.step = true;
    }
    if (!m_desktop.Sizing())
        SizeSecondaryView();
    // Only the live scene's successful evaluation may submit a new frame.
    m_prefabRendererRenderable = false;
}
void EditorApp::PresentLab(float dt, glm::vec3 eye, glm::vec3 forward, glm::vec3 up) {
    auto& c = m_desktop.control;
    if (!m_prefabRendererValid || !m_prefabRenderer || !m_prefabRectFresh ||
        m_prefabRenderer->InlineTargetView().empty())
        return;
    auto& renderer = *m_prefabRenderer;
    const auto* frame = m_proceduralGraph.LiveFrame();
    if (!frame || !frame->spriteCount) {
        c.status = "Open a sprite or wind graph and enable Live GPU preview";
        return;
    }
    const auto rows = frame->Emitters();
    if (rows.size() > renderer.ExternalParticleCapacity()) {
        c.status = "Lab emitter capacity exceeded";
        return;
    }
    // Same producer evaluation, source inputs and emitter slots as the main graph.
    // Isolate from all other sources including the surface brush and map weather.
    renderer.SetExternalParticleEmitters({rows.begin(), rows.end()});
    renderer.SetWindLayers(frame->wind);
    renderer.Settings().Atmosphere() = m_atmosphere;
    renderer.Settings().TimeOfDay() = m_dayNight;
    renderer.Settings().TimeOfDay().playing = false;
    const float range = std::max(.1f, m_proceduralGraph.PreviewDistance());
    const auto pivot = eye + forward * range;
    auto direction =
        glm::vec3(glm::rotate(glm::mat4(1), glm::radians(c.orbit), up) * glm::vec4(forward, 0));
    const auto camera = pivot - direction * range / c.zoom;
    renderer.CameraPositioner().lookAt(camera, pivot, up);
    renderer.SetSceneFovY(45.f);
    const float step =
        c.paused ? (c.step ? 1.f / 60 : 0.f) : std::clamp(dt * c.rate, 0.f, 1.f / 30);
    c.step = false;
    m_labTime += step;
    tour::WorldRenderTiming timing{};
    timing.shaderTimeSeconds = m_labTime;
    timing.shaderDeltaSeconds = step;
    timing.presentationDeltaSeconds = dt;
    renderer.SetNextRenderTiming(timing);
    if (step > 0 && !renderer.SubmitParticleStep(step, uint32_t(++m_labTick), camera)) {
        c.status = "Simulation queue unavailable";
        return;
    }
    c.streams = unsigned(rows.size());
    c.status = (c.paused ? "Paused" : "Live") + std::string("    ") + std::to_string(c.streams) +
               " sprite stream(s)";
    if (step > 0 && m_labTick == 1)
        std::fprintf(stderr,
                     "[ParticleLab] independent GPU simulation, %u streams, source scene borrowed "
                     "by primary only\n",
                     c.streams);
    m_prefabRendererRenderable = true;
}

void EditorApp::DrawLabView() {
    const auto origin = ImGui::GetMainViewport()->Pos;
    auto right = m_dockViewportRect;
    right.x += right.w + 6;
    auto stage = StageViewportRect(right, 0, 0);
    m_prefabRectMin = {stage.x - origin.x, stage.y - origin.y};
    m_prefabRectMax = {m_prefabRectMin.x + stage.w, m_prefabRectMin.y + stage.h};
    m_prefabRectFresh = stage.w >= 48 && stage.h >= 48;
    const auto mouse = ImGui::GetMousePos();
    const auto& left = m_dockViewportRect;
    m_dockViewportHovered = !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
                            mouse.x >= left.x && mouse.x < left.x + left.w && mouse.y >= left.y &&
                            mouse.y < left.y + left.h;
    if (m_dockViewportHovered &&
        (ImGui::IsMouseClicked(0) || ImGui::IsMouseClicked(1) || ImGui::IsMouseClicked(2)))
        m_dockViewportDragCaptured = true;
    auto* dl = ImGui::GetBackgroundDrawList();
    const float y = stage.y - 24;
    dl->AddText({m_dockViewportRect.x + 5, y}, IM_COL32_WHITE, "Scene");
    dl->AddText({right.x + 5, y}, IM_COL32_WHITE, "Particle lab");
    if (!m_labRendered)
        dl->AddText({right.x + 5, stage.y + 34}, IM_COL32_WHITE, m_desktop.control.status.c_str());
}
} // namespace editor

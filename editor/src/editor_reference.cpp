// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Engine CPU-reference scene renderer: the editor is a client, not the
// owner of the tracer. The renderer consumes a fixed, detached snapshot.
#include "editor_app.h"
#include "editor_controls.h"

#include <Engine/App/world_page.h>
#include <Engine/GI/bake.h>
#include <Engine/Renderer/ReferenceSceneRenderer.h>
#include <Engine/Rendergraph/environment.h>
#include <Engine/Scene/scene.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <imgui.h>
#include <memory>
#include <span>
#include <stb_image_write.h>
#include <stdexcept>
#include <string>
#include <utility>

namespace editor {

EditorApp::~EditorApp() {
    CancelReferenceRender();
}

void EditorApp::CancelReferenceRender() {
    m_referenceCancel.store(true, std::memory_order_relaxed);
    if (m_referenceJob.valid()) {
        m_referenceJob.wait(); // worker cannot outlive EditorApp's atomics
        try {
            (void)m_referenceJob.get();
        } catch (...) {
        } // cancellation may have stopped a failing job
    }
    m_referenceRunning = false;
    m_referenceRows.store(0, std::memory_order_relaxed);
}

void EditorApp::StartReferenceRender() {
    if (!m_world || m_referenceRunning)
        return;
    CancelReferenceRender();

    auto scene = std::make_shared<tour::GiTraceScene>();
    tour::GiSceneBuildOptions opts{};
    tour::FrameUniforms frame{};
    ApplyEnvToFrame(frame, opts.env);
    // A CPU reference is always a fully lit material evaluation, even
    // when the editor viewport is temporarily in its Unlit debug mode.
    opts.env.sunIntensity = CurrentEnv().sunIntensity;
    opts.includeDynamicLights = true;
    opts.staticLights = true;
    opts.retainVertexNormals = true;
    opts.referenceMaterialSampling = true;
    // All visible meshes, not just GI-shadow-casting surfaces.
    opts.excludeDecalOverlays = false;
    // Decode the same source KTX data as the GI baker: texture samples
    // are evaluated at camera hits, not reduced to flat material factors.
    for (const auto& cluster : m_world->pages) {
        if (!cluster)
            continue;
        for (const auto& [uri, handle] : cluster->ListTextureUris()) {
            const auto* source = cluster->GetTextureSource(uri);
            if (!source || source->empty())
                continue;
            const std::span<const uint8_t> bytes(*source);
            if (auto avg = tour::GiAverageKtxTexel(bytes))
                opts.texelAvg[handle.index()] = *avg;
            if (auto data = tour::GiDecodeKtxTexelData(bytes, tour::kGiBakeTexelMaxDim))
                opts.texelData[handle.index()] = std::move(*data);
        }
    }
    std::string error;
    tour::ExtractTraceSceneFromWorld(*m_world, opts, *scene, error);
    if (!error.empty()) {
        m_referenceStatus = "Reference extraction: " + error;
        return;
    }

    tour::ReferenceCamera camera{};
    BoundCameraPose pose{};
    if (BoundCameraPoseFor(m_activeVp, pose)) {
        camera.position = pose.eye;
        camera.forward = pose.fwd;
        camera.up = pose.up;
        camera.fovYDeg = pose.fovYDeg;
        camera.orthoHalfHeight = pose.orthoHalfH;
    } else {
        const EditorCam& cam = ActiveCam();
        camera.position = EditorCamEye(cam);
        camera.forward = glm::normalize(cam.target - camera.position);
        camera.up = glm::vec3(0, 1, 0);
        camera.fovYDeg = cam.fovYDeg;
        camera.orthoHalfHeight = cam.type == EditorCam::Type::Orthographic ? cam.orthoHalfH : 0.0f;
    }
    tour::ReferenceRenderSettings settings{};
    settings.width = settings.height = uint32_t(std::clamp(m_referenceResolution, 64, 1024));
    settings.samplesPerPixel = uint32_t(std::clamp(m_referenceSpp, 1, 1024));
    settings.maxBounces = uint32_t(std::clamp(m_referenceBounces, 0, 16));
    settings.exposure = std::clamp(m_referenceExposure, 0.000001f, 1.0f);
    settings.seed = 0x2026u;
    m_referenceJobExposure = settings.exposure;

    namespace fs = std::filesystem;
    m_referencePath =
        (fs::path(ResolveVfsRoot()) / "exports" / "reference_scene.png").generic_string();
    m_referenceCancel.store(false, std::memory_order_relaxed);
    m_referenceRows.store(0, std::memory_order_relaxed);
    m_referenceStatus = "Rendering Embree CPU reference";
    m_referenceRunning = true;
    // Keep all editor/World access outside the task. A snapshot captures
    // unsaved edits and can survive a scene reload without stale pointers.
    m_referenceJob = std::async(
        std::launch::async, [this, scene = std::move(scene), camera, settings]() mutable {
            scene->Finalize();
            return tour::ReferenceSceneRenderer::Render(
                *scene, camera, settings, &m_referenceCancel, &m_referenceRows);
        });
}

void EditorApp::DrawReferencePanel() {
#ifdef EDITOR_NATIVE_TOOLS
    static std::vector<uint8_t> pixels;
    static uint64_t stamp = 0;
    static int width = 0, height = 0;
#endif
    if (m_referenceRunning && m_referenceJob.valid() &&
        m_referenceJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        m_referenceRunning = false;
        try {
            auto frame = m_referenceJob.get();
            if (frame.linearRadiance.empty()) {
                m_referenceStatus = "Reference render cancelled";
            } else {
                namespace fs = std::filesystem;
                std::error_code ec;
                fs::create_directories(fs::path(m_referencePath).parent_path(), ec);
                auto png = frame.ToRgba8(m_referenceJobExposure);
#ifdef EDITOR_NATIVE_TOOLS
                width = int(frame.width);
                height = int(frame.height);
                pixels = png;
                ++stamp;
#endif
                const bool saved = !png.empty() && stbi_write_png(m_referencePath.c_str(),
                                                                  int(frame.width),
                                                                  int(frame.height),
                                                                  4,
                                                                  png.data(),
                                                                  int(frame.width * 4)) != 0;
                const std::string hdr =
                    fs::path(m_referencePath).replace_extension(".pfm").generic_string();
                const bool savedHdr = frame.WritePfm(hdr);
                m_referenceHaveImage = saved;
                m_referenceStatus = saved && savedHdr ? "Saved PNG + linear HDR PFM"
                                                      : "Reference export failed (PNG or PFM)";
                Log("Reference scene: " + m_referenceStatus + " (" + m_referencePath + ")");
            }
        } catch (const std::exception& e) {
            m_referenceStatus = std::string("Reference failed: ") + e.what();
        }
    }
    controls::Note("CPU scene reference (Embree + GI BSDF). "
                   "Uses a snapshot of the current editor world and active viewport camera.");
    if (!m_world) {
        controls::Note("Open a scene to render.");
        return;
    }
    controls::Integer("Resolution", &m_referenceResolution, 64, 1024);
    controls::Integer("Samples/pixel", &m_referenceSpp, 1, 256);
    controls::Integer("Bounces", &m_referenceBounces, 0, 8);
    controls::Float("Exposure", &m_referenceExposure, 0.0001f, 0.000001f, 1.0f);
    if (m_referenceRunning) {
        if (controls::Button("Cancel reference render")) {
            CancelReferenceRender();
            m_referenceStatus = "Reference render cancelled";
        }
        controls::Progress(float(m_referenceRows.load(std::memory_order_relaxed)) /
                           float(std::max(m_referenceResolution, 1)));
    } else if (controls::Button("Render scene reference"))
        StartReferenceRender();
    controls::Note("%s", m_referenceStatus.c_str());
    if (m_referenceHaveImage && !m_referencePath.empty()) {
#ifdef EDITOR_NATIVE_TOOLS
        if (!pixels.empty())
            controls::Form().Image("Reference", pixels.data(), width, height, 520, stamp);
#else
        const ImTextureID texture = AssetSidecarThumb(m_referencePath);
        if (texture) {
            const float w = std::max(1.0f, ImGui::GetContentRegionAvail().x);
            ImGui::Image(texture, ImVec2(w, w));
        }
#endif
        controls::Note("%s", m_referencePath.c_str());
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::Separator();
#endif
    controls::Note("Reference limits: static geometry, no normal maps, "
                   "no refractive glass, no authored shader hooks or post-FX. "
                   "GPU image and CPU image require matching exposure to compare.");
}

} // namespace editor

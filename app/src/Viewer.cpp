// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "AudioRuntime.h"
#include "Host.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>

#include <Engine/App/RunConfig.h>
#include <Engine/Utils/shader_hot_reload.h>
#include <Engine/Utils/shader_library.h>

void app::InitializeViewer(PakAppConfig& cfg) {
    // The engine shader library mounts BEFORE any graphics
    // initialization: the exe-relative engine-shaders.pak (the
    // mandatory production source) + the dev content/shaders/
    // override. Every later shader read (renderer, render-graph,
    // debug views) serves through it.
    tour::Init();
    // TOURMALINE_SHADER_RELOAD=1 (dev): arm the watched recompile
    // service — engine/shaders/ edits recompile in-process and land
    // in the dev override tree; the renderer's frame tick consumes
    // the change log. Never on by default (production never pays).
    if (std::getenv("TOURMALINE_SHADER_RELOAD")) {
        namespace fs = std::filesystem;
        fs::path srcDir;
        if (const char* src = std::getenv("TOURMALINE_SHADER_RELOAD_SRC"))
            srcDir = fs::path(src);
        else
            srcDir = fs::path(TOURMALINE_DEV_SHADERS);
        const std::string outDir =
            (fs::current_path() / "content" / "shaders").lexically_normal().generic_string();
        std::string rErr;
        if (!smvk::shader_reload::Start(srcDir.lexically_normal().generic_string(), outDir, rErr))
            std::cerr << "[shader-reload] not armed: " << rErr << "\n";
    }
    // ---- THE SCENE-AWARE AUDIO SERVICE ---------------------------------
    // Authored audio is CONTENT: a viewer that shows the scene without
    // its bells misrepresents the package. The element stacks over the
    // renderer (the world loaded), borrowing the launch's SHARED
    // content session — every lane builds one (--project, the
    // multi-pak discovery lane, the legacy single-pak lane), so the
    // clip decodes ride the same provider selection as every other
    // content read. The clean-viewer discipline was about GAME content
    // (demo seeding), never about authored scene audio; a null session
    // (no lane carried one) skips the service.
    // Bench determinism holds: RunPakApp gates extraElements off during
    // bench (TOURMALINE_EXTRA_ELEMENT_BENCH=1 re-enables).
    cfg.extraElements.push_back([](tour::App& host,
                                   tour::WorldRenderer& renderer,
                                   std::shared_ptr<tour::World*> worldHandle,
                                   const std::shared_ptr<app::ProjectRuntime>& session)
                                    -> std::shared_ptr<tour::IAppElement> {
        if (!session)
            return nullptr; // no session: no authored audio to serve
        return app::MakeAudioRuntime(host, session, std::move(worldHandle), &renderer);
    });
}

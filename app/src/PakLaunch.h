// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "DeployCheck.h"
#include "Host.h"
#include "PakPreload.h"
#include "ProjectRuntime.h"

#include <utility>

namespace app {

// One headless bootstrap for every viewer/game launch. Direct inputs have
// already gone through host path resolution. Only the viewer may omit #ids.
inline std::shared_ptr<ProjectRuntime> OpenPakLaunch(const PakAppConfig& cfg,
                                                     const std::vector<std::string>& paths,
                                                     std::string& err) {
    err.clear();
    auto rt = cfg.cli.project.empty()
                  ? ProjectRuntime::OpenDiscovered(paths, err, bool(cfg.compiledCatalogGate))
                  : ProjectRuntime::Load(cfg.cli.project, err);
    if (!rt)
        return nullptr;
    if (rt->PakNames().empty()) {
        err = "launch requires a pak provider";
        return nullptr;
    }
    auto session = std::make_shared<ProjectRuntime>(std::move(*rt));
    if (cfg.compiledCatalogGate && !cfg.compiledCatalogGate(*session, err)) {
        err = "compiled catalog rejected: " + err;
        return nullptr;
    }
    // Every launch passes the same gate before any asynchronous preload or
    // window creation. Use the discovered source, including manifest folders.
    for (const auto& name : session->PakNames()) {
        if (!ValidatePakFile(session->PakPath(name), err)) {
            err = "deployment rejected: " + err;
            return nullptr;
        }
    }
    if (!ValidateEngineShaderSource(err)) {
        err = "deployment rejected: " + err;
        return nullptr;
    }
    if (!cfg.cli.noVfs) {
        std::string ignored;
        (void)session->AddLooseOverride("content", cfg.run.LooseContentRoot(), ignored);
    }
    return session;
}

// Resolve I/O through the session while preserving the original provider
// key. Manifest names can include directories, direct names are basenames.
inline std::future<PakPreload> PreloadProvider(const ProjectRuntime& session,
                                               const std::string& name,
                                               PakPreloadMode mode) {
    return KickPakPreload(session.PakPath(name), {}, {}, mode, name);
}

} // namespace app

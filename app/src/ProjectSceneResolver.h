// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "MapSceneStreaming.h"
#include "ProjectRuntime.h"

#include <exception>
#include <functional>
#include <map>
#include <utility>

namespace app {

// The host supplies a worker-safe decoder or prepared resource cache.
// It must select the recorded cooked name, retain independent leases and
// provide World resource remaps without mutating World or the live session.
using PrepareProjectScene = std::function<bool(const tour::ContentRecord&,
                                               const tour::PakReader&,
                                               tour::worldpartition::DirectScenePayload&,
                                               std::string&)>;

// Construct after provider adoption on the host thread. Rebuild on a
// deployment change. No registry pointer crosses the worker boundary.
inline MapSceneStreaming::ResolveScene MakeProjectSceneResolver(const ProjectRuntime& session,
                                                                PrepareProjectScene prepare) {
    struct Source {
        tour::ContentRecord row;
        std::shared_ptr<const tour::PakBackend> backend;
    };
    std::map<uint64_t, Source> sources;
    const auto& registry = session.Registry();
    for (const auto& row : registry.Records())
        if (row.kind == smvk::kCatalogKindScene)
            sources.emplace(row.id, Source{row, registry.BackendFor(row.pak)});

    return [sources = std::move(sources), prepare = std::move(prepare)](
               uint64_t id, tour::worldpartition::DirectScenePayload& out, std::string& err) {
        err.clear();
        const auto it = sources.find(id);
        if (it == sources.end()) {
            err = "unknown project scene ID " + std::to_string(id);
            return false;
        }
        const auto& source = it->second;
        if (!source.backend || source.row.sceneName.empty() || !prepare) {
            err = "scene " + source.row.path + " in " + source.row.pak +
                  " requires an adopted backend, cooked name and preparation callback";
            return false;
        }
        try {
            tour::worldpartition::DirectScenePayload ready;
            if (!prepare(source.row, source.backend->Reader(), ready, err) || !ready.scene) {
                if (err.empty())
                    err = "no prepared hierarchy for " + source.row.sceneName;
                return false;
            }
            out = std::move(ready);
            return true;
        } catch (const std::exception& ex) {
            err = "preparing " + source.row.sceneName + " failed: " + ex.what();
            return false;
        }
    };
}

} // namespace app

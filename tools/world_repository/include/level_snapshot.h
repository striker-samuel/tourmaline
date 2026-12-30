// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "world_repository.h"
#include <cstddef>
#include <map>

namespace tour::authoring {

// The current project catalog is resolved once per build. The runtime sees
// only its numeric Scene IDs in standard MapTile pages.
using SceneCatalog = std::map<std::string, uint64_t>;
SceneCatalog ReadSceneCatalog(const std::string& projectRoot, const std::string& project);

struct MapExport {
    std::string file, digest;
    size_t pages{}, nodes{}, placements{}, scenes{};
};

// Materialize a published revision for the project recipe's map directive.
// The destination is immutable. No working copy or existing map is modified.
// If expectedDigest is specified, reject different output before publication.
MapExport ExportLevelMap(const Repository& source,
                         int64_t snapshot,
                         const std::string& projectRoot,
                         const std::string& directory,
                         const std::string& expectedDigest = {});

} // namespace tour::authoring

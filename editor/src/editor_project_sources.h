// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Asset/tour.h>
#include <artifact_cache/assetdb.h>
#include <filesystem>
#include <stdexcept>

namespace editor {
// Only the IO boundary sees a source path. A stale database row must never
// let an old document overwrite a different asset now at the same location.
struct ProjectSources {
    smvk::cache::AssetDatabase& db;
    std::filesystem::path root;

    bool Contains(const std::filesystem::path& path) const {
        if (root.empty() || !db.IsOpen())
            return false;
        std::error_code ec;
        auto relative = std::filesystem::relative(path, root, ec);
        return !ec && !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
    }

    std::filesystem::path Resolve(const std::string& guid, const char* extension) const {
        std::string path, actual, error;
        if (!db.PathForGuid(guid, path) || !Contains(path) ||
            std::filesystem::path(path).extension() != extension ||
            !smvk::cache::ReadAssetMeta(path, actual, error) || actual != guid)
            throw std::runtime_error(std::string("Unresolved project asset (") + extension + ") " +
                                     guid);
        return path;
    }

    std::string Register(const std::filesystem::path& path, const char* kind) const {
        if (!Contains(path) || !std::filesystem::is_regular_file(path))
            throw std::runtime_error("Choose an asset in the open project.");
        const auto file = path.generic_string();
        std::string guid, error;
        if (!smvk::cache::ReadAssetMeta(file, guid, error)) {
            if (error != "no .meta")
                throw std::runtime_error(error);
            guid = tour::GenerateUuid();
            if (!smvk::cache::WriteAssetMeta(file, guid, kind, error))
                throw std::runtime_error(error);
        }
        std::string other;
        if (db.PathForGuid(guid, other) && !std::filesystem::equivalent(path, other))
            throw std::runtime_error("Duplicate project asset GUID " + guid);
        if (!db.AdoptFile(file, guid, kind, error))
            throw std::runtime_error(error);
        return guid;
    }
};
} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <artifact_cache/assetdb.h>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace editor {
// A read-only view over the open project's registry. UI draws read the
// same snapshot until SQLite reports a write. No second source of identity.
struct AssetBrowserIndex {
    struct Texture {
        std::string name, abs, guid;
    };
    struct CollectionItem {
        std::string path, kind;
    };
    std::unordered_map<std::string, std::string> guidByAbs;
    std::unordered_map<std::string, std::string> nameByGuid;
    std::vector<Texture> textures;
    std::vector<CollectionItem> collections;

    // Reset on project switch. A transient lock keeps the last good view.
    // Read the token before listing so a concurrent commit cannot be lost.
    bool refresh(smvk::cache::AssetDatabase& db) {
        if (!db.IsOpen()) {
            if (version)
                *this = {};
            return false;
        }
        uint64_t current;
        if (!db.ChangeToken(current) || version == current)
            return false;
        std::vector<smvk::cache::AssetRecord> rows;
        std::string error;
        if (!db.All(rows, error))
            return false;
        AssetBrowserIndex next;
        next.guidByAbs.reserve(rows.size());
        for (const auto& row : rows) {
            auto abs = db.ResolvePath(row.path);
            if (abs.empty())
                continue;
            if (row.kind == "texture")
                next.textures.push_back(
                    {std::filesystem::path(abs).filename().generic_string(), abs, row.guid});
            else if (row.kind == "gi" || row.kind == "lmcook" || row.kind == "givolume")
                next.collections.push_back({abs, row.kind});
            next.nameByGuid.emplace(row.guid, std::filesystem::path(abs).stem().generic_string());
            next.guidByAbs[std::move(abs)] = row.guid;
        }
        std::sort(next.textures.begin(), next.textures.end(), [](const auto& a, const auto& b) {
            return a.name == b.name ? a.abs < b.abs : a.name < b.name;
        });
        next.version = current;
        *this = std::move(next);
        return true;
    }

  private:
    std::optional<uint64_t> version;
};
} // namespace editor

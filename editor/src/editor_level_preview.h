// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// A Level review owns its own immutable file previews. Never send these
// paths through the editor's open, import, rendering or save handlers.
#include "editor_asset_inspect.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>
#include <world_repository.h>

namespace editor::level_review {
namespace authoring = tour::authoring;
struct Preview {
    std::string version, summary;
    BrowserFilePreview source;
};
struct Entry {
    std::string path, issue;
    std::shared_ptr<const Preview> preview;
    int64_t newest{};
};
using Inbox = std::map<std::string, Entry>;

inline std::string ModelSummary(const std::string& text) {
    // Limit this to the actual glTF manifest. Never chase image/buffer URIs.
    using Json = nlohmann::json;
    auto model = Json::parse(text, nullptr, false);
    if (!model.is_object() || !model.contains("asset") ||
        model.at("asset").value("version", "") != "2.0")
        return {};
    auto count = [&](const char* key) -> size_t {
        return model.contains(key) && model.at(key).is_array() ? model.at(key).size() : 0;
    };
    const auto plural = [](size_t n, const char* singular, const char* many) {
        return std::to_string(n) + " " + (n == 1 ? singular : many);
    };
    return plural(count("meshes"), "mesh", "meshes") + "    " +
           plural(count("nodes"), "node", "nodes") + "    " +
           plural(count("materials"), "material", "materials") + "    " +
           plural(count("textures"), "texture", "textures");
}

inline void Inspect(const std::filesystem::path& project,
                    const authoring::RegistryAsset& record,
                    Entry& entry) {
    namespace fs = std::filesystem;
    const auto relative = fs::u8path(record.path);
    if (relative.empty() || relative.has_root_path() || *relative.begin() != "content" ||
        relative.lexically_normal() != relative || record.path.find(':') != std::string::npos ||
        record.path.find('\0') != std::string::npos) {
        entry.issue = "Source is outside project content.";
        return;
    }
    const auto path = project / relative;
    if (fs::canonical(path) != path || !fs::is_regular_file(path)) {
        entry.issue = "Source is missing or redirected.";
        return;
    }
    if (record.size < 0 || uint64_t(record.size) != fs::file_size(path)) {
        entry.issue = "File size differs from the registry.";
        return;
    }
    const auto stamp = fs::last_write_time(path);
    if (std::chrono::duration_cast<std::chrono::seconds>(stamp.time_since_epoch()).count() !=
        record.mtime) {
        entry.issue = "File changed outside the registry.";
        return;
    }
    auto preview = std::make_shared<Preview>();
    preview->version = record.state.version;
    preview->source = ReadBrowserFilePreview(path);
    const auto& file = preview->source;
    if (!file.readOk || file.isDirectory || file.fileSize != uint64_t(record.size) ||
        fs::file_size(path) != file.fileSize || fs::last_write_time(path) != stamp ||
        fs::canonical(path) != path) {
        entry.issue = "Cannot read a stable preview.";
        return;
    }
    if (path.extension() == ".gltf" && !file.truncated) {
        if (!file.isText || (preview->summary = ModelSummary(file.text)).empty()) {
            entry.issue = "Invalid glTF manifest.";
            return;
        }
    } else {
        preview->summary = record.kind + (file.isText ? "    Text" : "    Binary");
    }
    entry.preview = std::move(preview);
}

// The newest notice wins per GUID. Unavailable, retired, older, or
// conflicting records never displace a usable preview. A review payload
// is at most 64 KiB, with up to 256 notices per local inbox window.
inline Inbox Prepare(const std::string& root,
                     const std::string& project,
                     const std::vector<authoring::Notice>& notices,
                     const Inbox& previous,
                     int64_t requested) {
    Inbox result;
    std::vector<std::string> ids;
    std::vector<const authoring::Notice*> latest;
    for (auto it = notices.rbegin(); it != notices.rend(); ++it) {
        const auto& id = it->event.state.guid;
        auto [row, first] = result.try_emplace(id);
        if (!first)
            continue;
        row->second.newest = it->id;
        if (auto old = previous.find(id); old != previous.end())
            row->second.preview = old->second.preview;
        latest.push_back(&*it);
        ids.push_back(id);
    }
    if (ids.empty())
        return result;
    try {
        const auto dir = std::filesystem::canonical(std::filesystem::u8path(root));
        const auto rows = authoring::ReadRegistryAssets(root, project, ids);
        std::vector<std::string> verify;
        std::vector<authoring::RegistryAsset> observed;
        for (size_t i = 0; i < rows.size(); i++) {
            const auto& record = rows[i];
            auto& row = result.at(ids[i]);
            row.path = record.path;
            const auto& notice = *latest[i];
            if (notice.event.state.availability != authoring::Availability::Available) {
                row.issue = "Unavailable in the registry.";
                continue;
            }
            if (notice.event.state != record.state) {
                row.issue = "Version mismatch. Review the current project registry.";
                continue;
            }
            if (requested != notice.id &&
                (notice.policy != authoring::Policy::Refresh ||
                 (row.preview && row.preview->version == record.state.version)))
                continue;
            try {
                auto old = row.preview;
                Inspect(dir, record, row);
                if (old != row.preview) {
                    verify.push_back(ids[i]);
                    observed.push_back(record);
                }
            } catch (const std::exception&) {
                row.issue = "Preview unavailable. Check the source file.";
            }
        }
        if (!verify.empty() && authoring::ReadRegistryAssets(root, project, verify) != observed)
            throw std::runtime_error("Registry changed during preview");
    } catch (const std::exception&) {
        for (auto& [id, row] : result) {
            auto old = previous.find(id);
            row.preview = old == previous.end() ? nullptr : old->second.preview;
            row.issue = "Registry unavailable or changed. Refresh to retry.";
        }
    }
    return result;
}
} // namespace editor::level_review

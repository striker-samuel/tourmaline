// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "level_snapshot.h"
#include <Engine/WorldPartition/LevelPageAddress.h>
#include <Engine/WorldPartition/map_text.h>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string_view>

namespace tour::authoring {
namespace {
namespace fs = std::filesystem;

// A placement keeps the same ID across reparenting, renaming and page moves.
// A collision rejects the entire export, including collisions across pages.
uint64_t placementId(const Level& level, const std::string& id) {
    const auto key = ObjectDigest("LevelNode/v1/" + level.project + "/" + level.level + "/" + id);
    uint64_t value{};
    auto end = key.data() + 16;
    auto parsed = std::from_chars(key.data(), end, value, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !value)
        throw std::runtime_error("Invalid map identity for " + id);
    return value;
}

glm::dmat4 transform(const Node& n) {
    const auto& q = n.rotation;
    auto rotation = glm::normalize(glm::dquat(q[3], q[0], q[1], q[2]));
    const auto& p = n.position;
    const auto& s = n.scale;
    auto matrix = glm::scale(glm::mat4_cast(rotation), glm::dvec3(s[0], s[1], s[2]));
    matrix[3] = glm::dvec4(p[0], p[1], p[2], 1.);
    return matrix;
}

struct Projection {
    const Level& level;
    const SceneCatalog& scenes;
    MapExport result;
    std::set<uint64_t> seen;
    SceneCatalog used;
    std::string text;

    Projection(const Level& id, const SceneCatalog& catalog) : level(id), scenes(catalog) {
        text = "map 1 " + std::to_string(id.world) + "\n# LevelMap 1 " + id.project + " " +
               id.level + "\n";
    }

    void append(const Page& nodes) {
        if (nodes.empty() || nodes.size() > (1u << 20) - result.nodes)
            throw std::runtime_error("Empty page or map exceeds the cooker node limit");
        std::map<std::string_view, uint64_t> ids;
        for (auto& n : nodes) {
            const auto stable = placementId(level, n.id);
            if (!seen.insert(stable).second)
                throw std::runtime_error("Duplicate or colliding map node " + n.id);
            ids.emplace(n.id, stable);
        }
        for (auto& n : nodes) {
            uint64_t asset{};
            if (!n.asset.empty()) {
                auto it = scenes.find(n.asset);
                if (it == scenes.end())
                    throw std::runtime_error("No active project Scene ID for " + n.asset +
                                             " on node " + n.id);
                asset = it->second;
                used.emplace(*it);
                ++result.placements;
            }
            auto parent = n.parent.empty() ? 0 : ids.at(n.parent);
            text += "# node " + n.id + "\nmatrix " + std::to_string(ids.at(n.id)) + " " +
                    std::to_string(parent) + " " + std::to_string(asset) + " 0";
            const auto local = transform(n);
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r) {
                    char buffer[48];
                    const double v = local[c][r];
                    auto value = std::to_chars(buffer, buffer + sizeof buffer, v == 0 ? 0. : v);
                    if (value.ec != std::errc{} || !std::isfinite(v))
                        throw std::runtime_error("Invalid local transform for " + n.id);
                    text += ' ';
                    text.append(buffer, value.ptr);
                }
            text += '\n';
        }
        result.nodes += nodes.size();
        ++result.pages;
    }

    void finish() {
        for (auto& [guid, id] : used)
            text += "# scene " + guid + " " + std::to_string(id) + "\n";
        result.scenes = used.size();
        // Reuse the actual recipe parser and global placement checks. A valid
        // local matrix can overflow when composed with an ancestor.
        Map map;
        std::string error;
        if (!ParseMap(text, map, error))
            throw std::runtime_error(error);
        result.digest = ObjectDigest(text);
        result.file = "level-" + result.digest + ".map";
    }
};

void publish(const fs::path& directory, const std::string& file, const std::string& text) {
    fs::create_directories(directory);
    const auto path = directory / file;
    if (!fs::exists(path)) {
        // Link the complete sibling into place without replacing an earlier
        // export or an existing authored file, including concurrent writers.
        const auto temporary = directory / (".level-" + NewAttempt() + ".tmp");
        struct Cleanup {
            fs::path path;
            ~Cleanup() {
                std::error_code ec;
                fs::remove(path, ec);
            }
        };
        std::ofstream out(temporary, std::ios::binary);
        if (!out)
            throw std::runtime_error("Could not stage map export");
        Cleanup cleanup{temporary};
        out.write(text.data(), std::streamsize(text.size()));
        out.close();
        if (!out)
            throw std::runtime_error("Could not write map export");
        std::error_code ec;
        fs::create_hard_link(temporary, path, ec);
        if (!ec)
            return;
        if (!fs::exists(path))
            throw fs::filesystem_error("Could not publish map export", path, ec);
    }
    if (fs::is_regular_file(fs::symlink_status(path)) && fs::file_size(path) == text.size()) {
        std::ifstream in(path, std::ios::binary);
        size_t pos = 0;
        char buf[16384];
        while (pos < text.size()) {
            auto n = std::min(sizeof buf, text.size() - pos);
            if (!in.read(buf, std::streamsize(n)) || text.compare(pos, n, buf, n) != 0)
                break;
            pos += n;
        }
        if (pos == text.size() && in.peek() == std::char_traits<char>::eof() && !in.bad())
            return;
    }
    throw std::runtime_error("Existing map differs from its export digest");
}
} // namespace

MapExport ExportLevelMap(const Repository& source,
                         int64_t snapshot,
                         const std::string& projectRoot,
                         const std::string& directory,
                         const std::string& expectedDigest) {
    static_assert(worldpartition::kRootCellSize == 256.);
    if (snapshot < 0 || projectRoot.empty() || directory.empty() ||
        projectRoot.find('\0') != std::string::npos || directory.find('\0') != std::string::npos)
        throw std::invalid_argument("Expected snapshot, project and output directory");
    const auto& level = source.identity();
    const auto catalog = ReadSceneCatalog(projectRoot, level.project);
    Projection map(level, catalog);
    constexpr int64_t low = INT64_MIN >> kLevelPageShift, high = INT64_MAX >> kLevelPageShift;
    auto rows = source.scan({low, low}, {high, high}, snapshot);
    std::erase_if(rows, [](auto& v) { return v.digest.empty(); });
    std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.scope < b.scope; });
    for (size_t i = 0; i < rows.size();) {
        std::vector<Scope> pages;
        for (size_t j = i; j < rows.size() && pages.size() < 1024; ++j) {
            if (j && rows[j].scope == rows[j - 1].scope)
                throw std::runtime_error("Duplicate scope in snapshot");
            pages.push_back(rows[j].scope);
        }
        auto append = [&](const std::vector<Record>& records) {
            for (auto& rec : records) {
                if (i >= rows.size() || rec.version != rows[i++] ||
                    rec.version.changedAt > snapshot)
                    throw std::runtime_error("Page revision differs from snapshot scan");
                map.append(rec.nodes);
            }
        };
        // At most four 8 MiB pages always fit. Ask for the manifest only
        // when it can reduce the number of fetches.
        const auto expected = i + pages.size();
        if (pages.size() <= 4)
            append(source.readBatch(pages, snapshot));
        else {
            auto plan = source.manifest(pages, snapshot);
            for (size_t n = 0; n < plan.ranges.size(); ++n)
                append(source.readRange(plan, n));
        }
        if (i != expected)
            throw std::runtime_error("Incomplete snapshot read");
    }
    map.finish();
    if (!expectedDigest.empty() && expectedDigest != map.result.digest)
        throw std::runtime_error("Published map does not match expected digest");
    publish(fs::u8path(directory), map.result.file, map.text);
    return map.result;
}
} // namespace tour::authoring

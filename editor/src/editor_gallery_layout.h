// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Utils/staged_output.h>
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace editor::gallery {
// Stable across platforms and compiler versions. Hash collisions only affect
// insertion order. Identity and occupancy always use the complete GUID.
inline uint64_t hash(std::string_view text) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : text)
        h = (h ^ c) * 1099511628211ull;
    return h;
}
// SaveTour adds a wall-clock comment. Generated scenes have deterministic
// content so reopening the catalog must not wake project file watchers.
inline std::string stableScene(std::string text) {
    auto line = text.find("//Last modified:");
    if (line != std::string::npos) {
        auto end = text.find('\n', line);
        if (end != std::string::npos)
            text.erase(line, end + 1 - line);
    }
    return text;
}
struct Layout {
    static constexpr int bays = 9;
    std::map<std::string, size_t> slots;
    bool read(std::string_view data) {
        auto sep = data.find('\n');
        if (sep == data.npos)
            return false;
        auto body = data.substr(sep + 1);
        if (data.substr(0, sep) != "gallery 1 " + std::to_string(hash(body)))
            return false;
        Layout loaded;
        std::istringstream input{std::string(body)};
        std::set<size_t> seen;
        std::string id;
        size_t slot;
        while (input >> id) {
            if (id.size() != 32 || id.find_first_not_of("0123456789abcdefABCDEF") != id.npos ||
                !(input >> slot) || slot >= 10000000 || !seen.insert(slot).second ||
                !loaded.slots.emplace(id, slot).second)
                return false;
        }
        slots = std::move(loaded.slots);
        return true;
    }
    std::string serialize() const {
        std::string body;
        for (auto& [key, slot] : slots)
            body += key + " " + std::to_string(slot) + "\n";
        return "gallery 1 " + std::to_string(hash(body)) + "\n" + body;
    }
    void reconcile(std::vector<std::string> ids) {
        std::sort(ids.begin(), ids.end(), [](auto& a, auto& b) {
            const auto x = hash(a), y = hash(b);
            return x == y ? a < b : x < y;
        });
        // Keep surviving slots even after removals. Fill holes before
        // allocating another page. Empty pages are omitted by the UI.
        std::map<std::string, size_t> next;
        std::set<size_t> taken;
        for (auto& id : ids)
            if (auto it = slots.find(id); it != slots.end()) {
                next.emplace(id, it->second);
                taken.insert(it->second);
            }
        constexpr int order[bays] = {4, 3, 5, 1, 7, 0, 2, 6, 8};
        size_t k = 0;
        for (auto& id : ids)
            if (!next.count(id)) {
                auto slot = [&] { return k / bays * bays + order[k % bays]; };
                while (taken.contains(slot()))
                    ++k;
                next.emplace(id, slot());
                ++k;
            }
        slots = std::move(next);
    }
};
inline bool update(const std::filesystem::path& path, const std::string& data, std::string& err) {
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) == data.size() && !ec) {
        std::ifstream in(path, std::ios::binary);
        if (std::string(std::istreambuf_iterator<char>(in), {}) == data)
            return true;
    }
    return tour::io::StagedOutput(path).WriteAndPublish(data.data(), data.size(), err);
}
} // namespace editor::gallery

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// The importer and project rescan must interpret a model family identically.
// Keep conversion, registry policy and filesystem access out of this reader.
#include <charconv>
#include <istream>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tour::sidecar {
enum class Kind { Geometry, Material, Animation };
struct Entry {
    Kind kind{};
    int sourceIndex = -1;
    std::string file, guid, name;
};
struct Manifest {
    std::string guid, source, sourceDigest, importFingerprint, stem, kind, importer;
    std::vector<Entry> entries;
};

inline bool ValidGuid(std::string_view s) {
    return s.size() == 32 && s.find_first_not_of("0123456789abcdef") == s.npos;
}

inline std::string_view Trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t");
    if (first == s.npos)
        return {};
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

// The format is "filename guid display name". Both names may contain
// spaces. Find the delimited GUID rather than splitting at the first space.
inline bool ReadEntry(std::string_view value, Entry& entry) {
    value = Trim(value);
    for (auto i = value.find_first_of(" \t"); i != value.npos;) {
        const auto start = value.find_first_not_of(" \t", i);
        if (start == value.npos)
            break;
        i = value.find_first_of(" \t", start);
        const auto token = value.substr(start, i - start);
        if (!ValidGuid(token))
            continue;
        const auto file = Trim(value.substr(0, start));
        if (file.empty() || file == "." || file == ".." ||
            file.find_first_of("/\\:") != file.npos || file.find('\0') != file.npos)
            return false;
        entry.file = file;
        entry.guid = token;
        if (i != value.npos)
            entry.name = Trim(value.substr(i));
        return true;
    }
    return false;
}

inline bool Read(std::istream& in, Manifest& out, std::string& err) {
    out = {};
    err.clear();
    Manifest m;
    std::set<std::string> ids, files;
    std::set<std::pair<Kind, int>> slots;
    bool single = false, partitioned = false;
    size_t number = 0;
    const auto fail = [&](const std::string& why) {
        err = "line " + std::to_string(number) + ": " + why;
        return false;
    };
    std::string line;
    while (std::getline(in, line)) {
        ++number;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const auto row = Trim(line);
        if (row.empty() || row.front() == '#')
            continue;
        const auto eq = row.find('=');
        const auto key = Trim(row.substr(0, eq));
        const auto value = eq == row.npos ? std::string_view{} : row.substr(eq + 1);
        if (key == "guid") {
            if (!ValidGuid(value))
                return fail("invalid source GUID");
            if (!m.guid.empty() || !ids.emplace(value).second)
                return fail("duplicate source GUID");
            m.guid = value;
        } else if (key == "source")
            m.source = value;
        else if (key == "sourcedigest")
            m.sourceDigest = value;
        else if (key == "fingerprint")
            m.importFingerprint = value;
        else if (key == "stem")
            m.stem = value;
        else if (key == "kind")
            m.kind = value;
        else if (key == "importer")
            m.importer = value;
        else {
            Entry entry;
            const auto dot = key.find('.');
            const auto prefix = key.substr(0, dot);
            if (prefix == "geometry" || key == "mesh") {
                entry.kind = Kind::Geometry;
                if (dot == key.npos)
                    single = true;
                else
                    partitioned = true;
                if (single && partitioned)
                    return fail("mixed single and partitioned geometry");
            } else if (prefix == "material")
                entry.kind = Kind::Material;
            else if (prefix == "anim")
                entry.kind = Kind::Animation;
            else
                continue; // Input plugs and other importer-specific fields.
            if (dot != key.npos) {
                const auto index = key.substr(dot + 1);
                const auto end = index.data() + index.size();
                const auto parsed = std::from_chars(index.data(), end, entry.sourceIndex);
                if (parsed.ec != std::errc{} || parsed.ptr != end || entry.sourceIndex < 0)
                    return fail("invalid index in " + std::string(key));
            } else if (entry.kind != Kind::Geometry)
                return fail("missing index in " + std::string(key));
            if (!ReadEntry(value, entry))
                return fail("expected local filename and GUID for " + std::string(key));
            if (!slots.emplace(entry.kind, entry.sourceIndex).second)
                return fail("duplicate slot " + std::string(key));
            if (!ids.emplace(entry.guid).second || !files.emplace(entry.file).second)
                return fail("duplicate file or GUID for " + entry.file);
            m.entries.push_back(std::move(entry));
        }
    }
    if (!in.eof() || in.bad())
        return fail("cannot read manifest");
    if (m.guid.empty())
        return fail("manifest carries no guid");
    out = std::move(m);
    return true;
}
} // namespace tour::sidecar

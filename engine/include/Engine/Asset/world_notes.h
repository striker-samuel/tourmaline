// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Core/utf8.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

namespace tour::notes {
inline constexpr size_t limit = 256, maxText = 384, maxBytes = 256 * 1024;
inline constexpr const char* candidatePath = "#candidate-notes";
struct Note {
    glm::vec3 point{};
    int kind = 0;
    std::string text;

    bool operator==(const Note&) const = default;

    bool valid() const {
        return glm::all(glm::lessThan(glm::abs(point), glm::vec3(1e30f))) && kind >= 0 &&
               kind < 4 && text.size() <= maxText && tour::utf8::valid(text) &&
               std::none_of(
                   text.begin(),
                   text.end(),
                   [](unsigned char ch) {
                       return ch == 127 || (ch < 32 && ch != '\n' && ch != '\r' && ch != '\t');
                   }) &&
               text.find_first_not_of(" \t\r\n") != std::string::npos;
    }
};
using List = std::vector<Note>;

inline bool parse(std::istream& in, List& notes) {
    in.imbue(std::locale::classic());
    std::string magic;
    size_t count;
    if (!(in >> magic >> count) || magic != "WorldNotes1" || count > limit)
        return false;
    List parsed(count);
    for (auto& n : parsed) {
        auto& p = n.point;
        if (!(in >> p.x >> p.y >> p.z >> n.kind >> std::ws) || in.peek() != '"' ||
            !(in >> std::quoted(n.text)) || !n.valid())
            return false;
    }
    if (!(in >> std::ws).eof() || in.bad())
        return false;
    notes.swap(parsed);
    return true;
}

inline bool load(const std::filesystem::path& path, List& notes) {
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) > maxBytes || ec)
        return false;
    std::ifstream in(path, std::ios::binary);
    return parse(in, notes);
}

inline std::string serialize(const List& notes) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "WorldNotes1 " << notes.size() << '\n' << std::setprecision(9);
    for (const auto& n : notes)
        out << n.point.x << ' ' << n.point.y << ' ' << n.point.z << ' ' << n.kind << ' '
            << std::quoted(n.text) << '\n';
    return out.str();
}

inline bool save(const std::filesystem::path& path, const List& notes) {
    if (notes.size() > limit ||
        std::any_of(notes.begin(), notes.end(), [](const Note& n) { return !n.valid(); }))
        return false;
    auto tmp = path;
    tmp += ".tmp";
    std::error_code ec;
    // Leave unexpected staging files alone, including dangling links.
    const auto status = std::filesystem::symlink_status(tmp, ec);
    if (status.type() != std::filesystem::file_type::not_found)
        return false;
    ec.clear();
    std::ofstream out(tmp, std::ios::binary);
    if (!out)
        return false;
    out << serialize(notes);
    out.close();
    if (out)
        std::filesystem::rename(tmp, path, ec);
    if (out && !ec)
        return true;
    std::filesystem::remove(tmp, ec);
    return false;
}

} // namespace tour::notes

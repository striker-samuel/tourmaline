// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Asset/animation_cue.h>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace editor {

// Preserve track precision, comments outside cue statements and unknown
// extensions. The clip index follows LoadTourAnimText, even for duplicate names.
inline std::string ReplaceClipCues(const std::string& source,
                                   size_t index,
                                   const std::vector<tour::AnimationCue>& cues) {
    std::ostringstream result;
    size_t count = 0;
    bool selected = false;
    for (size_t pos = 0; pos < source.size();) {
        const auto newline = source.find('\n', pos);
        const auto next = newline == std::string::npos ? source.size() : newline + 1;
        const auto line = source.substr(pos, next - pos);
        pos = next;
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first != std::string::npos && line.compare(first, 4, "clip") == 0) {
            selected = count++ == index;
            result << line;
            if (selected) {
                if (newline == std::string::npos)
                    result << '\n';
                tour::WriteAnimationCues(result, cues);
            }
        } else if (!selected || first == std::string::npos ||
                   (line.compare(first, 4, "cue ") && line.compare(first, 4, "cue\t"))) {
            result << line;
        }
    }
    return result.str();
}

inline bool ReadCueSource(const std::filesystem::path& path, std::string& source) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (size < 0 || uint64_t(size) > source.max_size() || !in.seekg(0))
        return false;
    source.resize(size_t(size));
    // Reject partial reads and growth during a concurrent re-export.
    return in.read(source.data(), size) && in.peek() == std::char_traits<char>::eof() && !in.bad();
}

inline std::string SaveClipCues(const std::filesystem::path& path,
                                const std::string& original,
                                size_t index,
                                const std::vector<tour::AnimationCue>& cues,
                                std::string* saved = nullptr) {
    std::string current;
    if (!ReadCueSource(path, current) || current != original)
        return "Animation changed on disk. Reload before editing.";
    auto replacement = ReplaceClipCues(original, index, cues);
    auto temp = path;
    temp += ".cues.tmp";
    std::error_code ec;
    if (std::filesystem::exists(temp, ec) || ec)
        return "Cannot create temporary file. Check for an existing .cues.tmp file.";
    std::ofstream out(temp, std::ios::binary);
    if (!out)
        return "Cannot open temporary animation file.";
    out << replacement;
    out.close();
    if (out) {
        if (!ReadCueSource(path, current) || current != original) {
            std::filesystem::remove(temp, ec);
            return "Animation changed on disk. Reload before editing.";
        }
        std::filesystem::rename(temp, path, ec);
        if (!ec) {
            if (saved)
                *saved = std::move(replacement);
            return {};
        }
    }
    std::filesystem::remove(temp, ec);
    return "Could not replace the animation file.";
}

} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Asset/animation_cue.h>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string_view>

namespace tour {

// Preserve track precision, comments outside cue statements and unknown
// extensions. The clip index follows LoadTourAnimText, even for duplicate names.
inline std::string ReplaceClipCues(const std::string& source,
                                   size_t index,
                                   const std::vector<tour::AnimationCue>& cues) {
    std::string result;
    result.reserve(source.size());
    size_t count = 0;
    bool selected = false;
    for (size_t pos = 0; pos < source.size();) {
        const auto newline = source.find('\n', pos);
        const auto next = newline == std::string::npos ? source.size() : newline + 1;
        const auto line = std::string_view(source).substr(pos, next - pos);
        pos = next;
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first != std::string::npos && line.compare(first, 4, "clip") == 0) {
            selected = count++ == index;
            result.append(line);
            if (selected && !cues.empty()) {
                // Use the take header's line ending. A round trip through
                // cue editing must not introduce mixed endings on Windows.
                const bool crlf = line.ends_with("\r\n");
                if (newline == std::string::npos)
                    result += '\n';
                std::ostringstream encoded;
                tour::WriteAnimationCues(encoded, cues);
                for (char c : encoded.str()) {
                    if (crlf && c == '\n')
                        result += '\r';
                    result += c;
                }
            }
        } else if (!selected || first == std::string::npos ||
                   (line.compare(first, 4, "cue ") && line.compare(first, 4, "cue\t"))) {
            result.append(line);
        }
    }
    return result;
}

inline bool ReadCueSource(const std::filesystem::path& path,
                          std::string& source,
                          size_t limit = std::numeric_limits<size_t>::max()) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (size < 0 || uint64_t(size) > limit || uint64_t(size) > source.max_size() || !in.seekg(0))
        return false;
    source.resize(size_t(size));
    // Reject partial reads and growth during a concurrent re-export.
    return in.read(source.data(), size) && in.peek() == std::char_traits<char>::eof() && !in.bad();
}

// Only the owner of the source snapshot commits. Background work can parse and stage an
// edit without retaining a pointer to a project, inspector or database.
class StagedClipCues {
    std::filesystem::path temp;

  public:
    StagedClipCues() = default;
    StagedClipCues(const StagedClipCues&) = delete;
    StagedClipCues& operator=(const StagedClipCues&) = delete;
    ~StagedClipCues() {
        if (!temp.empty()) {
            std::error_code ec;
            std::filesystem::remove(temp, ec);
        }
    }

    std::string stage(const std::filesystem::path& path, const std::string& replacement) {
        auto candidate = path;
        candidate += ".cues.tmp";
        if (!temp.empty())
            return "Animation already staged.";
        // Exclusive creation also guards a simultaneous save in the UI.
#ifdef _WIN32
        auto* out = _wfopen(candidate.c_str(), L"wbx");
#else
        auto* out = std::fopen(candidate.c_str(), "wbx");
#endif
        if (!out)
            return "Cannot create temporary file. Check for an existing .cues.tmp file.";
        temp = std::move(candidate);
        auto written = std::fwrite(replacement.data(), 1, replacement.size(), out);
        if (std::fclose(out) || written != replacement.size())
            return "Cannot write temporary animation file.";
        return {};
    }

    std::string commit(const std::filesystem::path& path, std::string_view original) {
        if (temp.empty())
            return "No animation file staged.";
        // Check the actual bytes again immediately before replacement. An
        // exporter can preserve both the file size and modification time.
        {
            std::ifstream in(path, std::ios::binary);
            std::array<char, 65536> chunk;
            while (!original.empty()) {
                auto count = std::min(chunk.size(), original.size());
                if (!in.read(chunk.data(), count) ||
                    original.substr(0, count) != std::string_view(chunk.data(), count))
                    return "Animation changed on disk. Reload before editing.";
                original.remove_prefix(count);
            }
            if (!in || in.peek() != std::char_traits<char>::eof() || in.bad())
                return "Animation changed on disk. Reload before editing.";
        }
        std::error_code ec;
        std::filesystem::rename(temp, path, ec);
        if (ec)
            return "Could not replace the animation file.";
        temp.clear();
        return {};
    }
};

inline std::string SaveClipCues(const std::filesystem::path& path,
                                const std::string& original,
                                size_t index,
                                const std::vector<tour::AnimationCue>& cues,
                                std::string* saved = nullptr) {
    auto replacement = ReplaceClipCues(original, index, cues);
    StagedClipCues staged;
    if (auto error = staged.stage(path, replacement); !error.empty())
        return error;
    if (auto error = staged.commit(path, original); !error.empty())
        return error;
    if (saved)
        *saved = std::move(replacement);
    return {};
}

} // namespace tour

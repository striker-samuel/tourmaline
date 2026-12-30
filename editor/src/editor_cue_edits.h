// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/animation_cue.h>
#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace editor {
inline std::string_view CueLabel(std::string_view text) {
    constexpr auto space = " \t";
    const auto first = text.find_first_not_of(space);
    if (first == std::string_view::npos)
        return {};
    text = text.substr(first, text.find_last_not_of(space) - first + 1);
    // Accept names pasted from either lane without duplicating prefixes.
    if (text.starts_with("st_") || text.starts_with("et_"))
        text.remove_prefix(3);
    return text;
}
inline std::string CueTag(tour::CueKind kind, std::string_view name) {
    const auto body = CueLabel(name);
    if (body.find_first_not_of(" \t") == std::string_view::npos)
        return {};
    return (kind == tour::CueKind::Sound ? "st_" : "et_") + std::string(body);
}
inline bool SameCue(const tour::AnimationCue& a, const tour::AnimationCue& b) {
    return a.tag == b.tag && a.kind == b.kind && a.time == b.time;
}

// Only touched takes are copied. Source bytes are retained once per dirty
// file to protect both switching assets and concurrent external re-exports.
struct CueChanges {
    using Cues = std::vector<tour::AnimationCue>;
    struct Take {
        Cues before, after;
        bool changed(const tour::AnimationCue& cue) const {
            return std::none_of(before.begin(), before.end(), [&](const auto& saved) {
                return SameCue(saved, cue);
            });
        }
    };
    std::string original;
    std::map<size_t, Take> takes;
    void update(size_t index, const Cues& old, const Cues& next) {
        auto [it, added] = takes.try_emplace(index);
        if (added)
            it->second.before = old;
        const auto& base = it->second.before;
        if (std::equal(base.begin(), base.end(), next.begin(), next.end(), SameCue))
            takes.erase(it);
        else
            it->second.after = next;
    }
};
} // namespace editor

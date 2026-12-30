// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/tour.h>
#include <string_view>

namespace tour {
// In a project a prefab occurrence and a variant base carry only the
// repository GUID. A resolved source is transient (display and host I/O).
// Model artifacts have a separate, path-bearing cook contract.
inline bool PrefabById(const ReferenceCmd& r) {
    if (r.asset || r.guid.empty())
        return false;
    const auto& s = r.source;
    if (s.empty())
        return true;
    if (s.size() < 5)
        return false;
    constexpr std::string_view ext = ".tour";
    for (size_t i = 0; i < ext.size(); ++i) {
        char c = s[s.size() - ext.size() + i];
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
        if (c != ext[i])
            return false;
    }
    return true;
}

inline bool ValidPrefabId(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
}
} // namespace tour

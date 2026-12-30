// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <string_view>

namespace tour {
inline bool ValidPlacementSoundPath(std::string_view path) {
    return path.size() < 256 && path.starts_with("content/") && path.ends_with(".wav") &&
           path.find("..") == path.npos && path.find("//") == path.npos &&
           path.find("/./") == path.npos && path.find_first_of("|\\:\";\r\n\t") == path.npos &&
           path.find(char(0)) == path.npos;
}
} // namespace tour

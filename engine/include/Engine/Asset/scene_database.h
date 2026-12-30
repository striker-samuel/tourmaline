// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <string>
#include <string_view>

namespace tour {
// One SQLite database per scene. Conversion preserves the original byte stream,
// including unrecognized commands, whitespace and comments.
bool IsSceneDatabase(const std::string& path);
bool ReadSceneDatabase(const std::string& path, std::string& text, std::string& error);
bool WriteSceneDatabase(const std::string& path, std::string_view text, std::string& error);
} // namespace tour

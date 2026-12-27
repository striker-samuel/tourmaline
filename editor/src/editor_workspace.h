// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <string_view>

namespace editor {
enum class Workspace { World, Assets, Animation, Graph };
inline constexpr std::array<std::string_view, 4> workspaceNames{"world",
                                                                "assets",
                                                                "animation",
                                                                "graph"};
} // namespace editor

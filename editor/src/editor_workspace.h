// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <string_view>

namespace editor {
// Stored IDs are independent of translated menu labels.
inline constexpr std::array<std::string_view, 4> themeNames{"graphite",
                                                            "light",
                                                            "midnight",
                                                            "evergreen"};
enum class Workspace { World, Assets, Animation, Graph, Particles };
inline constexpr std::array<std::string_view, 5> workspaceNames{"world",
                                                                "assets",
                                                                "animation",
                                                                "graph",
                                                                "particles"};
} // namespace editor

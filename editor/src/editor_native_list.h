// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#ifdef _WIN32
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace editor::native {
// Selection events carry the record key from the displayed snapshot.
struct Column {
    std::string label;
    int width;
    bool operator==(const Column&) const = default;
};
struct Row {
    std::string key;
    std::vector<std::string> cells;
    bool enabled = true;
    bool operator==(const Row&) const = default;
};
struct Selection {
    std::string key;
    std::string selected; // Current visible row, including frames without a fresh event.
    bool changed = false, activate = false, context = false, ctrl = false, shift = false;
    int column = -1;
    int dropX = 0, dropY = 0;
    bool dropped = false, rename = false, remove = false;
};
bool SceneDrop(const Selection&, int x, int y, int width, int height);
} // namespace editor::native
#endif

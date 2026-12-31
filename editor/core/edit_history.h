// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <utility>
#include <vector>

namespace editor {
// The next edit after undo replaces the abandoned redo tail in both hosts.
template <class Edit>
void AppendEdit(std::vector<Edit>& history, size_t& cursor, Edit&& command) {
    history.erase(history.begin() + cursor, history.end());
    history.push_back(std::move(command));
    cursor = history.size();
}
} // namespace editor

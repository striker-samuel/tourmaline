// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/world_notes.h>
#include <cstdint>
#include <cstdio>

namespace editor {
// One document at a time, shared by the panel and active TCP controller.
// Ordinals are valid only within a revision. The revision is process local,
// monotonic across tour changes, reloads and successful writes.
struct ReviewNotes {
    using Note = tour::notes::Note;
    using List = tour::notes::List;
    std::string path;
    List list;
    uint64_t revision = 0;
    bool loadError = false, conflict = false, exists = false;
    int selected = -1;
    glm::vec3 point{};
    int kind = 0;
    char text[tour::notes::maxText + 1]{};
    const char* error = nullptr;
    glm::vec3 initialPoint{};
    int initialKind = 0;

    void select(int row, glm::vec3 target) {
        selected = row;
        const Note* source = row >= 0 ? &list[size_t(row)] : nullptr;
        initialPoint = point = source ? source->point : target;
        initialKind = kind = source ? source->kind : 0;
        std::snprintf(text, sizeof(text), "%s", source ? source->text.c_str() : "");
        error = nullptr;
    }
    bool dirty() const {
        return point != initialPoint || kind != initialKind ||
               (selected < 0 ? text[0] != 0 : list[size_t(selected)].text != text);
    }
    bool read(List& out, bool& present) const {
        std::error_code ec;
        present = std::filesystem::exists(path, ec);
        return !ec && (!present || tour::notes::load(path, out));
    }
    void bind(std::string file, glm::vec3 target, bool reload = false) {
        if (!reload && path == file)
            return;
        ++revision;
        path = std::move(file);
        list.clear();
        conflict = exists = false;
        loadError = !path.empty() && !read(list, exists);
        select(-1, target);
    }

    // row == -1 appends. A missing replacement erases an existing row.
    // Recheck the file only on commit. A changed or unreadable companion
    // must not be clobbered even when the editor still has the old list.
    const char* commit(uint64_t expected, int row, const Note* replacement) {
        if (path.empty() || loadError)
            return "notes_unavailable";
        if (revision != expected)
            return "stale_notes";
        if (row < -1 || row >= int(list.size()) || (row < 0 && !replacement))
            return "bad_note_index";
        if (replacement && !replacement->valid())
            return "invalid_note";
        if (row < 0 && list.size() >= tour::notes::limit)
            return "notes_full";
        List next;
        bool present = false;
        if (conflict || !read(next, present) || present != exists || next != list) {
            conflict = true;
            return "notes_changed";
        }
        if (row < 0)
            next.push_back(*replacement);
        else if (replacement)
            next[size_t(row)] = *replacement;
        else
            next.erase(next.begin() + row);
        if (!tour::notes::save(path, next))
            return "notes_write_failed";
        ++revision;
        exists = true;
        list.swap(next);
        select(-1, point);
        return nullptr;
    }
};
} // namespace editor

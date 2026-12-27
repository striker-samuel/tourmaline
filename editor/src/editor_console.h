// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>

namespace editor::console {
enum class Level : uint8_t { Error, Warning, Info, Trace };
inline constexpr std::array<std::string_view, 4> levels{"error", "warning", "info", "trace"};
inline constexpr std::string_view name(Level v) {
    return levels[size_t(v)];
}
struct Line {
    uint64_t id;
    Level level;
    std::string text;
};

// All access (including TCP) runs on the editor thread. Keep sequence numbers
// monotonic through Clear so clients can distinguish an empty log from a reset.
class History {
  public:
    static constexpr size_t capacity = 512, maxBytes = 4096;
    Level level = Level::Info;
    void append(Level severity, std::string_view message) {
        while (!message.empty()) {
            auto end = message.find_first_of("\r\n");
            auto line = message.substr(0, end);
            if (!line.empty())
                push(severity, line);
            if (end == message.npos)
                break;
            message.remove_prefix(end + 1);
        }
    }
    void clear() {
        lines.clear();
        for (auto& bin : index)
            bin.clear();
    }
    size_t count(Level through) const {
        return index[size_t(through)].size();
    }
    size_t size() const {
        return lines.size();
    }
    uint64_t last() const {
        return serial;
    }
    uint64_t first() const {
        return lines.empty() ? serial + 1 : lines.front().id;
    }
    const Line& at(Level through, size_t row) const {
        return lines[size_t(index[size_t(through)][row] - first())];
    }
    const Line* after(Level through, uint64_t cursor) const {
        const auto& ids = index[size_t(through)];
        auto it = std::upper_bound(ids.begin(), ids.end(), cursor);
        return it == ids.end() ? nullptr : &lines[size_t(*it - first())];
    }
    std::string snapshot(Level through) const {
        std::string text;
        for (size_t i = 0; i < count(through); ++i) {
            const auto& line = at(through, i);
            text += '[';
            text += name(line.level);
            text += "] ";
            text += line.text;
            text += '\n';
        }
        return text;
    }

  private:
    uint64_t serial{};
    std::deque<Line> lines;
    std::array<std::deque<uint64_t>, levels.size()> index;
    void push(Level severity, std::string_view text) {
        if (lines.size() == capacity) {
            for (auto& bin : index)
                if (!bin.empty() && bin.front() == lines.front().id)
                    bin.pop_front();
            lines.pop_front();
        }
        size_t length = std::min(text.size(), maxBytes);
        if (length < text.size()) {
            length -= 3;
            while (length && (uint8_t(text[length]) & 0xc0) == 0x80)
                --length;
        }
        auto& row = lines.emplace_back(++serial, severity, std::string(text.substr(0, length)));
        if (length < text.size())
            row.text += "...";
        std::replace(row.text.begin(), row.text.end(), '\0', ' ');
        for (size_t i = size_t(severity); i < index.size(); ++i)
            index[i].push_back(row.id);
    }
};
} // namespace editor::console

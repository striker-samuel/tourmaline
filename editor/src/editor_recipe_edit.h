// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <string_view>

namespace editor {

// The Configure tab edits an already parsed recipe. Match whole tokens on
// one line so a bare "bake gi" also matches before CRLF or a comment.
inline std::string WithRecipeDirective(const std::string& source,
                                       std::string_view pakId,
                                       std::string_view key,
                                       const std::string& value) {
    using View = std::string_view;
    const auto trim = [](View s) {
        const auto first = s.find_first_not_of(" \t\r");
        if (first == View::npos)
            return View{};
        return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
    };
    const auto token = [&trim](View& text) {
        const auto word = text.substr(0, text.find_first_of(" \t"));
        text = trim(text.substr(word.size()));
        return word;
    };
    const auto matches = [&](View line) {
        auto wanted = key;
        while (!wanted.empty())
            if (token(line) != token(wanted))
                return false;
        return true;
    };
    bool selected = pakId.empty();
    size_t at = 0;
    while (at < source.size()) {
        const auto eol = source.find('\n', at);
        const auto next = eol == std::string::npos ? source.size() : eol + 1;
        const View raw = View(source).substr(at, eol - at);
        bool quoted = false;
        size_t end = 0;
        for (; end < raw.size(); ++end) {
            if (raw[end] == '"')
                quoted = !quoted;
            if (!quoted && raw[end] == '#')
                break;
        }
        const View line = trim(raw.substr(0, end));
        if (line.starts_with('[') && line.ends_with(']')) {
            if (selected)
                break;
            auto section = trim(line.substr(1, line.size() - 2));
            if (token(section) == "pak") {
                if (section.size() >= 2 && section.front() == '"' && section.back() == '"')
                    section = section.substr(1, section.size() - 2);
                selected = section == pakId;
            }
        } else if (selected && !line.empty() && matches(line)) {
            if (value.empty())
                return source.substr(0, at) + source.substr(next);
            const auto offset = size_t(line.data() - source.data());
            return source.substr(0, offset) + std::string(key) + " " + value +
                   source.substr(offset + line.size());
        }
        at = next;
    }
    if (!selected || value.empty())
        return source;
    const char* newline = source.find("\r\n") == std::string::npos ? "\n" : "\r\n";
    return source.substr(0, at) + (at && source[at - 1] != '\n' ? newline : "") +
           std::string(key) + " " + value + newline + source.substr(at);
}

} // namespace editor

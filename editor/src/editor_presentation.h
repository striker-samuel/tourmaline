// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <charconv>
#include <optional>
#include <string_view>

namespace editor::presentation {

// Wire and CLI spelling. The editor checks the indices against the RHI
// where it consumes them. Protocol clients do not need a renderer.
inline constexpr std::array<std::string_view, 4> names{"fifo", "mailbox", "immediate", "relaxed"};

// Match the App host's interactive limits. Zero removes the CPU cap.
inline std::optional<unsigned> ParseLimit(std::string_view text) {
    if (text.empty())
        return std::nullopt;
    unsigned limit;
    auto end = text.data() + text.size();
    auto [last, error] = std::from_chars(text.data(), end, limit);
    if (last != end || error != std::errc{} || limit > 1000)
        return std::nullopt;
    return limit;
}

inline std::optional<unsigned> Parse(std::string_view name) {
    for (unsigned i = 0; i < names.size(); ++i)
        if (names[i] == name)
            return i;
    return std::nullopt;
}

} // namespace editor::presentation

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <string_view>

namespace tour::utf8 {
// Length of one Unicode scalar, or zero for malformed/truncated UTF-8.
inline size_t scalarLength(std::string_view text) {
    if (text.empty())
        return 0;
    const auto first = static_cast<unsigned char>(text.front());
    if (first < 0x80)
        return 1;
    if (first < 0xc2 || first > 0xf4)
        return 0;
    const size_t count = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
    if (text.size() < count)
        return 0;
    for (size_t i = 1; i < count; ++i)
        if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80)
            return 0;
    const auto second = static_cast<unsigned char>(text[1]);
    if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
        (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
        return 0;
    return count;
}

inline bool valid(std::string_view text) {
    while (!text.empty()) {
        const size_t count = scalarLength(text);
        if (!count)
            return false;
        text.remove_prefix(count);
    }
    return true;
}
} // namespace tour::utf8

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace editor::recovery {
// Keep the document name for SaveTour's header. A stable directory per
// absolute target prevents e.g. two projects' Main.tour files colliding.
// No filesystem lookup is required for a document that has never been saved.
inline std::filesystem::path Slot(const std::filesystem::path& root,
                                  const std::filesystem::path& target) {
    if (root.empty() || target.empty() || !target.has_filename())
        return {};
    std::error_code ec;
    auto absolute = std::filesystem::absolute(target, ec);
    if (ec)
        return {};
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : absolute.lexically_normal().generic_u8string()) {
#ifdef _WIN32
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
#endif
        hash = (hash ^ c) * 1099511628211ull;
    }
    std::string key(16, '0');
    for (auto it = key.rbegin(); it != key.rend(); ++it, hash >>= 4)
        *it = "0123456789abcdef"[hash & 15];
    return root / key / target.filename();
}

inline bool Newer(const std::filesystem::path& slot, const std::filesystem::path& target) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (target.empty() || slot.empty() || !fs::is_regular_file(slot, ec))
        return false;
    const auto saved = fs::last_write_time(slot, ec);
    if (ec)
        return false;
    const auto original = fs::last_write_time(target, ec);
    return ec == std::errc::no_such_file_or_directory || (!ec && saved > original);
}
} // namespace editor::recovery

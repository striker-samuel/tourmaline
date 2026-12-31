// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstdint>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace editor::picker {
enum class Type { Sound, Texture, Material, Layer };

inline std::string nameOf(std::string_view input) {
    input.remove_prefix(input.find_last_of("/\\") + 1);
    // Imported labels like "Oak.003" are names, not file references.
    const auto suffix =
        input.substr(input.rfind('.') == input.npos ? input.size() : input.rfind('.'));
    for (std::string_view ext : {".wav",
                                 ".texture",
                                 ".material",
                                 ".png",
                                 ".jpg",
                                 ".jpeg",
                                 ".ktx2",
                                 ".dds",
                                 ".tga",
                                 ".geometry",
                                 ".tour",
                                 ".spriteset"})
        if (suffix == ext)
            return std::string(input.substr(0, input.size() - ext.size()));
    return std::string(input);
}

struct Item {
    std::string name, value, context;
    uint32_t slot = UINT32_MAX;
};

// Only keep a result set for the open popup. Display names never serve as keys.
inline void sortItems(std::vector<Item>& items) {
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.name != b.name)
            return a.name < b.name;
        if (a.value != b.value)
            return a.value < b.value;
        return a.slot < b.slot;
    });
    for (size_t i = 0; i < items.size(); ++i) {
        auto& row = items[i];
        if ((i && items[i - 1].name == row.name) ||
            (i + 1 < items.size() && items[i + 1].name == row.name)) {
            const auto directory =
                std::string_view(row.value).substr(0, row.value.find_last_of("/\\"));
            if (row.slot == UINT32_MAX && directory != row.value)
                row.context = std::string(directory.substr(directory.find_last_of("/\\") + 1));
            if (!row.context.empty())
                row.context += "  ";
            row.context += "#" + std::to_string(row.slot == UINT32_MAX ? i + 1 : row.slot);
        }
    }
}

inline bool matches(const Item& item, std::string_view query) {
    const auto contains = [query](std::string_view text) {
        const auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : int(c); };
        return std::search(
                   text.begin(), text.end(), query.begin(), query.end(), [&](char a, char b) {
                       return fold(a) == fold(b);
                   }) != text.end();
    };
    return query.empty() || contains(item.name) || contains(item.context);
}

struct Browser {
    std::vector<Item> rows;
    std::vector<int> matches;
    char search[96]{};
    std::future<std::vector<Item>> scan;
    std::string scanRoot;
    std::string clip;
};
} // namespace editor::picker

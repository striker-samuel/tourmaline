// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Renderer/ray_hulls.h>
#include <string_view>
#include <utility>

namespace tool {
struct HullMaterials {
    unsigned exact{}, relative{}, missing{};
};

// Editor sources can be project-relative while the cooked world uses
// content-relative mesh IDs. Only strip the configured directory when
// the resulting complete URI exists in the destination mesh table.
template <class HasMesh>
bool BindHullMaterials(std::vector<uint8_t>& bytes,
                       std::string_view prefix,
                       HasMesh hasMesh,
                       HullMaterials& report) {
    using namespace tour::ray_hulls;
    Asset asset;
    if (!Decode(bytes, asset))
        return false;
    HullMaterials counts;
    for (auto& range : asset.ranges) {
        auto& uri = range.uri;
        if (uri.empty())
            continue;
        if (hasMesh(uri)) {
            ++counts.exact;
        } else if (!prefix.empty() && prefix.back() == '/' && uri.starts_with(prefix) &&
                   uri.size() > prefix.size() && hasMesh(uri.substr(prefix.size()))) {
            uri.erase(0, prefix.size());
            ++counts.relative;
        } else {
            ++counts.missing;
        }
    }
    if (counts.relative) {
        // Decoded runs are already in layer order. Assign one slot per
        // range to preserve those runs and their index order exactly.
        Bake bake;
        bake.stats = asset.stats;
        bake.vertices = std::move(asset.vertices);
        bake.indices = std::move(asset.indices);
        std::vector<std::string> palette;
        uint32_t first = 0;
        for (auto& range : asset.ranges) {
            bake.runs.push_back({uint32_t(palette.size()), first, range.count, range.upper});
            palette.push_back(std::move(range.uri));
            first += range.count;
        }
        if (!Encode(bake, asset.plan, palette, bytes))
            return false;
    }
    report = counts;
    return true;
}
} // namespace tool

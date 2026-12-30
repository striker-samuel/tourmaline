// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <string_view>

namespace editor {
// View zero is the normal live renderer. Cell zero disables hull
// display. Other indices edit the next offline bake.
struct RayInspection {
    static constexpr std::array
        views{"lit", "layers", "base", "probe", "diffuse", "metallic", "roughness", "emissive"};
    static constexpr std::array cells{"off", "auto", "2", "4", "8"};
    int view = 0, cell = 0, openings = 15, radius = 7;
    bool operator==(const RayInspection&) const = default;
    static int index(const auto& names, std::string_view text) {
        for (size_t i = 0; i < names.size(); ++i)
            if (names[i] == text)
                return int(i);
        return -1;
    }
    bool valid() const {
        return view >= 0 && view < int(views.size()) && cell >= 0 && cell < int(cells.size()) &&
               openings >= 0 && openings <= 100 && radius >= 0 && radius <= 32;
    }
};
} // namespace editor

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cmath>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

namespace tour {
// Source layout only. Boxes never create evaluation dependencies or runtime nodes.
struct GraphAnnotation {
    float x = 0, y = 0, width = 300, height = 180;
    std::string text = "Group";
    bool note = false;
    unsigned color = 0;
    static constexpr unsigned MaxText = 1024, MaxCount = 256, Colors = 6;
};

inline void to_json(nlohmann::json& j, const GraphAnnotation& a) {
    j = {{"rect", {a.x, a.y, a.width, a.height}},
         {"text", a.text},
         {"note", a.note},
         {"color", a.color}};
}

inline void from_json(const nlohmann::json& j, GraphAnnotation& a) {
    const auto& rect = j.at("rect");
    const auto& color = j.at("color");
    if (j.size() != 4 || !rect.is_array() || rect.size() != 4 || !color.is_number_unsigned() ||
        color.get<uint64_t>() >= GraphAnnotation::Colors)
        throw std::runtime_error("invalid graph annotation");
    a = {rect.at(0).get<float>(),
         rect.at(1).get<float>(),
         rect.at(2).get<float>(),
         rect.at(3).get<float>(),
         j.at("text").get<std::string>(),
         j.at("note").get<bool>(),
         color.get<unsigned>()};
    if (!(std::abs(a.x) <= 1e6f && std::abs(a.y) <= 1e6f && a.width >= 120 && a.width <= 2e6f &&
          a.height >= 60 && a.height <= 2e6f) ||
        a.text.size() > GraphAnnotation::MaxText || a.text.find('\0') != std::string::npos)
        throw std::runtime_error("invalid graph annotation bounds or text");
}
inline std::vector<GraphAnnotation> ReadAnnotations(const nlohmann::json& rows) {
    if (!rows.is_array() || rows.size() > GraphAnnotation::MaxCount)
        throw std::runtime_error("invalid graph annotations");
    return rows.get<std::vector<GraphAnnotation>>();
}
} // namespace tour

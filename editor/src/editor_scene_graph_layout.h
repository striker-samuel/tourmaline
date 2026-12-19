// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_graph_canvas.h"
#include <Engine/Asset/tour.h>
namespace editor::graphui {
inline void SaveLayout(tour::Doc& doc, const std::string& key, const CanvasState& canvas) {
    if (canvas.positions.empty() && canvas.annotations.empty())
        return;
    auto positions = nlohmann::json::array();
    for (const auto& [id, p] : canvas.positions)
        positions.push_back({id, p.x, p.y});
    doc.editorSettings.emplace_back(
        key, nlohmann::json{{"positions", positions}, {"annotations", canvas.annotations}}.dump());
}
inline void LoadLayout(const tour::Doc& doc, const std::string& key, CanvasState& canvas) {
    canvas = {};
    canvas.fit = true;
    for (const auto& [name, value] : doc.editorSettings)
        if (name == key) {
            try {
                auto data = nlohmann::json::parse(value);
                auto& positions = data.at("positions");
                if (!positions.is_array())
                    return;
                canvas.annotations = tour::ReadAnnotations(data.at("annotations"));
                for (const auto& row : positions) {
                    auto id = row.at(0).get<uint32_t>();
                    CanvasPosition p{row.at(1).get<float>(), row.at(2).get<float>()};
                    if (id && std::abs(p.x) <= 1e6f && std::abs(p.y) <= 1e6f)
                        canvas.positions[id] = p;
                }
            } catch (const std::exception&) {
                // Discard damaged presentation metadata independently of typed scene data.
                canvas = {};
                canvas.fit = true;
            }
            break;
        }
}
inline bool FinishLayoutEdit(const CanvasEvent& e, CanvasState& canvas) {
    if (canvas.drag != CanvasState::Drag::None || (!e.moved && !canvas.changed))
        return false;
    canvas.changed = false;
    return true;
}
} // namespace editor::graphui

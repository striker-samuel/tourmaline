// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_app.h"
#include "editor_gallery_layout.h"
#include "editor_nav_pages.h"
#include <Engine/Asset/tour.h>
#include <cfloat>
namespace editor {
struct EditorApp::Workshop {
    nav::Recipe recipe;
    nav::Bake bake;
    tour::NavPageWindow window;
    tour::NavTile tile;
    int radius = 0;
    tour::NavConnection link{};
    bool end = false;
    std::vector<tour::NavPoint> route;
    std::filesystem::path source;
    std::string baked, status, saved, generation;
    std::vector<std::pair<tour::NavPoint, tour::NavPoint>> spans;
    std::vector<smvk::cache::AssetRecord> records;
    std::vector<size_t> visible, bays, pages;
    gallery::Layout layout;
    std::filesystem::path directory, sceneFile;
    std::vector<int> positions;
    bool persist = true;
    std::vector<int> roots;
    tour::Doc gallery;
    struct Bounds {
        glm::vec3 lo{FLT_MAX}, hi{-FLT_MAX};
        bool valid() const {
            return lo.x <= hi.x;
        }
    };
    std::vector<Bounds> bounds;
    enum class Frame { None, Pick, All };
    Frame framing = Frame::None;
    void camera(EditorApp& app, ImVec2 size, bool hovered);
    bool available(int index) const {
        return index >= 0 && size_t(index) < bounds.size() && bounds[index].valid();
    }
    int page = 0, pick = -1;
    bool spatial = true, indexed = false;
    char filter[128]{};
    std::string message;
    static constexpr int pageSize = 9;
    bool stream();
    bool save();
    bool reload();
    std::filesystem::path output() const;
};
} // namespace editor

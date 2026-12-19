// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_graph_canvas.h"
#include "editor_project_sources.h"
#include <Engine/Asset/audiograph.h>
namespace editor {
class AudioGraphEditor {
  public:
    bool show = false;
    bool Open(const ProjectSources&, const std::filesystem::path&);
    bool Save(const ProjectSources&);
    bool Draw(const ProjectSources&);
    bool Dirty() const {
        return dirty;
    }

  private:
    bool Parse(std::string text, bool loadLayout);
    std::string Write() const;
    tour::AudioGraphDoc graph;
    graphui::CanvasState canvas;
    std::string guid, label, error, original;
    std::vector<char> source;
    bool dirty = false, sourceEdited = false;
};
} // namespace editor

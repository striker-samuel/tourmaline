// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_graph_canvas.h"
#include "editor_particle_actions.h"
#include <Engine/Particles/effect_document.h>
#include <deque>

namespace editor::particles {
struct Stage;

inline constexpr const char* anchor = tour::motion::origin;
Kind kindOf(const std::string& type);
const char* title(Kind kind);
struct Lab {
    using Position = graphui::CanvasPosition;
    using Positions = std::map<uint32_t, Position>;
    tour::Graph graph;
    std::map<uint32_t, tour::Point> origins;
    uint32_t motionSink() const;
    float tickFraction{};
    graphui::CanvasState canvas;
    bool focused{}, fit = true, pendingSave{};
    std::string notice, diagnostic;
    Info::Preview preview{};
    Playback playback;
    bool showStage{};
    uint64_t revision{};
    std::vector<smvk::ParticleEmitterGpu> rows;
    // The isolated renderer can use a copy of the live rows or audition
    // a single billboard at the origin, independent of world lighting.
    std::vector<smvk::ParticleEmitterGpu> isolatedRows() const;
    float advance(float delta);
    const char* transport(const Command& request);
    uint32_t billboards{}, meshes{};
    Lab() {
        load(tour::Graph::Default());
    }
    void load(tour::Graph model, Positions positions = {});
    void update(const tour::Result& evaluated);
    void clearPreview();
    // Each drag records its initial value once. A failed operation
    // leaves layout, graph, selection and both histories untouched.
    const char* apply(const Command&, Info&, bool continuation = false);
    void select(uint32_t id);
    uint32_t selected() const {
        return canvas.selectedNode > 0 ? uint32_t(canvas.selectedNode) : 0;
    }

  private:
    struct Snapshot {
        tour::Graph graph;
        Positions positions;
        int node, link;
    };
    std::deque<Snapshot> past, future;
    Snapshot snapshot() const;
    void restore(Snapshot&&);
    void checkpoint();
    void place(uint32_t id);
};
} // namespace editor::particles

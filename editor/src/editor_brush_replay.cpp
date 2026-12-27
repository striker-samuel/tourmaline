// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_brush_trace.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace editor {
// Diagnostic only. Use the existing hidden benchmark window so the
// application receives no desktop pointer events during a replay.
bool EditorApp::ConfigureBrushReplay(const char* text) {
    if (!text || !*text)
        return true;
    // "tcp" runs the pointer test first, then gives the authenticated
    // test client the remaining hidden frames on the same document.
    m_replay.penPath = std::string_view(text) == "tcp-path";
    m_replay.tcpFollowup = m_replay.penPath || std::string_view(text) == "tcp";
    if (m_replay.tcpFollowup) {
        if (m_tcpConfig.token.empty())
            return false;
        text = "1";
    }
    const auto* end = text + std::strlen(text);
    int n = 0;
    const auto parsed = std::from_chars(text, end, n);
    const char* prefs = std::getenv("TOURMALINE_EDITOR_PREFS_DIR");
    if (parsed.ec != std::errc{} || parsed.ptr != end || n < 1 || n > 1000 || !prefs || !*prefs)
        return false;
    m_discardOnExit = true;
    m_replay.cycles = n;
    SetFrameBudget(1600 + 210 * n);
    SetBenchmarkHidden(true);
    return true;
}

// All picking, spacing, tool activation, publication, history and
// autosaves use the interactive path. Use a private preferences directory.
bool EditorApp::ReplayBrush(BrushPointerInput& pointer) {
    const int cycles = m_replay.cycles;
    if (!cycles)
        return false;
    pointer = {};
    const auto stop = [&](const char* result) {
        std::fprintf(stderr,
                     "[BrushReplay] %s frame=%llu\n",
                     result,
                     static_cast<unsigned long long>(m_frameCounter));
        RequestClose();
        return true;
    };
    if (m_frameCounter < 100)
        return true;
    if (!m_world || !m_landscape.loaded() || !m_wysiwyg || !m_dockViewportVisible)
        return stop("FAILED: requires live terrain in the primary viewport");

    constexpr Tool tools[] = {Tool::Sculpt, Tool::Scatter, Tool::Channels};
    constexpr const char* names[] = {"sculpt", "scatter", "channels"};
    if (m_replay.step == 3) {
        m_replay.passed = m_replay.failures == 0;
        if (m_replay.passed && m_replay.tcpFollowup) {
            ActivateTool(Tool::Select);
            m_replay.cycles = 0;
            std::fprintf(stderr, "[BrushReplay] PASS ready for TCP\n");
            std::fflush(stderr);
            return true;
        }
        return stop(m_replay.passed ? "PASS" : "FAILED");
    }
    auto& run = m_replay;
    const auto tool = tools[run.step];
    const auto* name = names[run.step];
    auto mark = [&](const char* action) {
        if (auto* sample = brush_trace::current) {
            sample->tool = name;
            sample->action = action;
        }
    };
    if (run.tick == 0) {
        mark("activate");
        ActivateTool(tool);
        // Keep the workload independent of UI default tuning.
        m_paintRadius = m_scatterBrushRadius = 25.f;
        m_paintStrength = 1.f;
    }
    auto* doc = m_ecotopes.bound(m_landscape.directory);
    // Let the overlay settle after asynchronous channel binding. Capture
    // the same visualization on both sides of the transaction.
    if (tool == Tool::Channels && run.tick >= 1 && !doc) {
        if (++run.wait > 1200)
            return stop("FAILED: channel source unavailable");
        return true;
    }
    const auto count = [&]() -> size_t {
        if (tool == Tool::Sculpt)
            return m_landscape.edited.size();
        if (tool == Tool::Channels)
            return doc->dirtyCount();
        const auto it = m_placement.paintStamps.find(m_placement.active);
        return it == m_placement.paintStamps.end() ? 0 : it->second.size();
    };
    const int tick = run.tick++;
    if (tick < 20)
        return true;
    const int i = (tick - 20) % 70;
    const int cycle = (tick - 20) / 70;
    if (i == 0)
        run.before = count();
    // Pressure and direction change on separate input frames. Replay the
    // same contacts as one request in tests/editor_tcp_replay.py.
    static constexpr tcp::PenContact pen[] = {
        {.3f, .51f, 1.f}, {.44f, .6f, .45f}, {.53f, .49f, .8f}, {.7f, .59f, .25f}};
    const int last = run.penPath ? int(std::size(pen)) - 1 : run.tcpFollowup ? 1 : 24;
    if (i <= last) {
        const auto& rect = m_viewports[0].rect;
        const float u = float(i) / last;
        const float offset = .025f * (cycle % 4);
        pointer.x = std::lerp(.3f, .7f, u) * rect.w;
        pointer.y = (offset + std::lerp(.51f, .59f, u)) * rect.h;
        if (run.penPath) {
            pointer.pen = true;
            pointer.pressure = pen[i].pressure;
            pointer.x = pen[i].x * rect.w;
            pointer.y = pen[i].y * rect.h;
        }
        pointer.screenX = rect.x + pointer.x;
        pointer.screenY = rect.y + pointer.y;
        pointer.inViewport = true;
        pointer.pressed = i == 0;
        pointer.held = i < last;
        pointer.released = i == last;
    }
    if (i == 32 || i == 48) {
        if (i == 32) {
            run.after = count();
            // The follow-up client can compare actual values, even when two
            // strokes happen to touch the same number of samples or tiles.
            if (run.tcpFollowup) {
                const auto& rect = m_viewports[0].rect;
                glm::vec3 hit;
                if (!BrushHit(0, .3f * rect.w, .51f * rect.h, hit))
                    return stop("FAILED: cannot sample the painted terrain");
                if (tool == Tool::Sculpt)
                    std::fprintf(
                        stderr, "[BrushContact] sculpt %.9g %.9g %.9g\n", hit.x, hit.z, hit.y);
                else if (tool == Tool::Scatter) {
                    const auto sample = m_placement.scatterAt({hit.x, hit.z});
                    if (!sample || sample->outsidePreview)
                        return stop("FAILED: scatter preview unavailable");
                    std::fprintf(stderr,
                                 "[BrushContact] scatter %.9g %.9g %.9g,%u,%u\n",
                                 hit.x,
                                 hit.z,
                                 sample->weight,
                                 sample->accepted,
                                 sample->candidates);
                } else {
                    const auto pixel = doc->sample({hit.x, hit.z});
                    std::fprintf(stderr,
                                 "[BrushContact] channels %.9g %.9g %u,%u,%u,%u\n",
                                 hit.x,
                                 hit.z,
                                 unsigned(pixel.r),
                                 unsigned(pixel.g),
                                 unsigned(pixel.b),
                                 unsigned(pixel.a));
                }
            }
        }
        mark("undo");
        ModalUndo();
    }
    if (i == 40) {
        run.restored = count() == run.before;
        mark("redo");
        ModalRedo();
    }
    if (i == 47)
        run.restored &= count() == run.after;
    if (i == 69) {
        const bool ok = run.after > run.before && run.restored && count() == run.before;
        std::fprintf(stderr,
                     "[BrushReplay] tool=%s cycle=%d before=%zu after=%zu restored=%zu %s\n",
                     name,
                     cycle,
                     run.before,
                     run.after,
                     count(),
                     ok ? "ok" : "FAILED");
        run.failures += !ok;
        if (cycle + 1 == cycles) {
            ++run.step;
            run.tick = 0;
        }
    }
    return true;
}
} // namespace editor

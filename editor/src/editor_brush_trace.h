// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace editor::brush_trace {
// Optional CPU frame trace. Nested spans (e.g. save inside commit) are
// inclusive. Only the editor thread owns a frame, never preview workers.
using Clock = std::chrono::steady_clock;
struct Sample {
    const char* tool = "idle";
    const char* action = "idle";
    double acquire{}, present{}, hit{}, dab{}, commit{}, preview{}, save{}, masks{}, heights{};
    double demand{}, streaming{}, ui{}, live{};
    double fence{}, readback{}, image{}, tcp{};
    double recreate{}, capture{}, png{}, pixels{};
    std::array<char, 16> command{};
    std::array<char, 48> actor{};
    double retiredGpu = -1; // Most recently completed flight, not the current CPU frame.
    size_t tiles{}, samples{};
};
inline thread_local Sample* current = nullptr;

inline int level() {
    static const int trace = [] {
        const char* e = std::getenv("TOURMALINE_EDITOR_BRUSH_TRACE");
        return e ? std::atoi(e) : 0;
    }();
    return trace;
}
inline bool enabled() {
    return level() > 0;
}

// WorldLayer publishes the last stroke before DrawFrame acquires a swap
// image. Carry that time into this frame while keeping input and publication
// separate. Dropping a frame must never leak its spans into the next one.
inline thread_local Sample update;
inline thread_local double updateMs{};
struct Update {
    Update() {
        if (enabled()) {
            update = {};
            current = &update;
            start = Clock::now();
        }
    }
    ~Update() {
        if (current) {
            updateMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            current = nullptr;
        }
    }
    Clock::time_point start;
};

struct Frame {
    explicit Frame(uint64_t index) : index(index) {
        if (enabled()) {
            start = Clock::now();
            sample = update;
            current = &sample;
        }
    }
    ~Frame() {
        if (!current)
            return;
        current = nullptr;
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        std::fprintf(stderr,
                     "[BrushFrame] frame=%llu tool=%s action=%s cpu=%.3f acquire=%.3f present=%.3f "
                     "hit=%.3f dab=%.3f commit=%.3f preview=%.3f save=%.3f masks=%.3f "
                     "heights=%.3f tiles=%zu samples=%zu update=%.3f draw=%.3f demand=%.3f "
                     "stream=%.3f ui=%.3f live=%.3f retiredGpu=%.3f "
                     "fence=%.3f readback=%.3f image=%.3f recreate=%.3f capture=%.3f png=%.3f "
                     "pixels=%.3f cmd=%s tcp=%.3f actor=%s\n",
                     static_cast<unsigned long long>(index),
                     sample.tool,
                     sample.action,
                     ms + updateMs,
                     sample.acquire,
                     sample.present,
                     sample.hit,
                     sample.dab,
                     sample.commit,
                     sample.preview,
                     sample.save,
                     sample.masks,
                     sample.heights,
                     sample.tiles,
                     sample.samples,
                     updateMs,
                     ms,
                     sample.demand,
                     sample.streaming,
                     sample.ui,
                     sample.live,
                     sample.retiredGpu,
                     sample.fence,
                     sample.readback,
                     sample.image,
                     sample.recreate,
                     sample.capture,
                     sample.png,
                     sample.pixels,
                     sample.command[0] ? sample.command.data() : "none",
                     sample.tcp,
                     sample.actor[0] ? sample.actor.data() : "none");
        update = {};
        updateMs = 0;
    }
    uint64_t index;
    Clock::time_point start;
    Sample sample;
};

struct Span {
    explicit Span(double Sample::* field) : target(current ? &(current->*field) : nullptr) {
        if (target)
            start = Clock::now();
    }
    ~Span() {
        if (target)
            *target += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }
    double* target;
    Clock::time_point start;
};
} // namespace editor::brush_trace

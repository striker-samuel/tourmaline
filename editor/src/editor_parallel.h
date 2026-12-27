// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <future>
#include <thread>

namespace editor::parallel {

// Short, synchronous CPU work. Keep the editor thread on one partition
// and join before any renderer, history or preview consumer can run.
// Mask strokes and scene name scans can span millions of rows. Leave
// about a quarter of larger machines available for rendering and streaming.
// Callers limit the requested count by the amount of independent work.
inline constexpr size_t maxParts = 24;
inline size_t partCount(size_t requested) {
    static const size_t available = [] {
        const size_t threads = std::max(1u, std::thread::hardware_concurrency());
        return std::min(threads, std::clamp(threads - threads / 4, size_t{8}, maxParts));
    }();
    return std::min(requested, available);
}

template <class Run> void runParts(size_t count, const Run& run) {
    if (count <= 1) {
        run(0);
        return;
    }
    std::array<std::future<void>, maxParts - 1> workers;
    for (size_t i = 1; i < count; ++i)
        workers[i - 1] = std::async([&, i] { run(i); });
    run(0);
    for (size_t i = 1; i < count; ++i)
        workers[i - 1].get();
}

} // namespace editor::parallel

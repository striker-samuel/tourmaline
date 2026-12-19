// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/RHI/swapchain.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tour {

struct GpuPassCost {
    std::string name;
    size_t samples = 0, missing = 0;
    double totalMs = 0, meanMs = 0, p95Ms = 0, maxMs = 0;
};

// One sample per active label per retired frame, even when a graph emits
// several mip levels or cascades with the same name. Timestamps on different
// queues can overlap. Never derive frame time by adding the rows.
class GpuPassCosts {
  public:
    void AddFrame(std::span<const smvk::GpuPassTiming> passes) {
        for (const auto& pass : passes) {
            auto& series = series_[pass.name];
            series.active = true;
            if (pass.valid && std::isfinite(pass.milliseconds) && pass.milliseconds >= 0)
                series.frameMs += pass.milliseconds;
            else
                series.incomplete = true;
        }
        for (auto& [name, series] : series_) {
            if (!series.active)
                continue;
            // A partial sum would understate the cost of a repeated pass.
            if (series.incomplete)
                ++series.missing;
            else {
                series.times.push_back(series.frameMs);
                series.totalMs += series.frameMs;
            }
            series.frameMs = 0;
            series.active = series.incomplete = false;
        }
    }

    // Consume a time window. Rank by work over the window so a rare pass
    // doesn't displace expensive steady work. Statistics use active frames.
    std::vector<GpuPassCost> Finish() {
        std::vector<GpuPassCost> rows;
        rows.reserve(series_.size());
        for (auto& [name, series] : series_) {
            auto& times = series.times;
            const size_t n = times.size();
            if (!n && !series.missing)
                continue;
            GpuPassCost row{name, n, series.missing, series.totalMs};
            if (n) {
                row.meanMs = row.totalMs / double(n);
                row.maxMs = *std::max_element(times.begin(), times.end());
                const auto p95 = times.begin() + (n - 1 - n / 20); // ceil(0.95 * n) - 1
                std::nth_element(times.begin(), p95, times.end());
                row.p95Ms = *p95;
            }
            rows.push_back(std::move(row));
            times.clear();
            series.missing = 0;
            series.totalMs = 0;
        }
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            if (a.totalMs != b.totalMs)
                return a.totalMs > b.totalMs;
            if (bool(a.samples) != bool(b.samples))
                return bool(a.samples);
            return a.name < b.name;
        });
        return rows;
    }

  private:
    struct Series {
        std::vector<double> times;
        double totalMs = 0, frameMs = 0;
        size_t missing = 0;
        bool active = false, incomplete = false;
    };
    std::unordered_map<std::string, Series> series_;
};

} // namespace tour

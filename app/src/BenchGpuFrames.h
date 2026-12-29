// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

namespace app {

// Feed exactly once per measured acquisition. The frame that retired is
// the previous use of this flight slot, even after a gap in GPU timings.
class BenchGpuFrames {
  public:
    explicit BenchGpuFrames(uint32_t budget) {
        m_ms.reserve(std::min(budget, 65536u));
    }

    void InvalidateFlights() {
        m_submitted.clear();
    }

    // Zero denotes a warmup submission, a new slot or a missing measurement.
    uint32_t Record(size_t slot, double retiredMs) {
        if (slot >= m_submitted.size())
            m_submitted.resize(slot + 1);
        const auto retired = std::exchange(m_submitted[slot], ++m_measured);
        if (!retired || !(retiredMs > 0) || !std::isfinite(retiredMs))
            return 0;
        m_ms.push_back(retiredMs);
        return retired;
    }

    uint32_t Measured() const {
        return m_measured;
    }

    struct Stats {
        size_t count = 0;
        double mean = 0, p50 = 0, p95 = 0, p99 = 0, maximum = 0;
    };

    // Called after the last measured frame. Use the same nearest-rank
    // convention as the CPU loop and leave pending frames out of the sample.
    Stats Finish() {
        if (m_ms.empty())
            return {};
        std::sort(m_ms.begin(), m_ms.end());
        const auto n = m_ms.size();
        return {n,
                std::accumulate(m_ms.begin(), m_ms.end(), 0.0) / double(n),
                m_ms[(n - 1) / 2],
                m_ms[(95 * n - 1) / 100],
                m_ms[(99 * n - 1) / 100],
                m_ms.back()};
    }

  private:
    uint32_t m_measured = 0;
    std::vector<uint32_t> m_submitted;
    std::vector<double> m_ms;
};

} // namespace app

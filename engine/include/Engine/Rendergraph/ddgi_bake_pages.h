// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <tuple>

namespace smvk::ddgi {

// CPU-side scheduling only. World-space keys remain stable as the camera
// moves. The GPU owner retains the published page until a replacement is
// complete and retired; this queue never owns or overwrites GPU memory.
struct BakePageKey {
    int32_t x = 0, y = 0, z = 0;
    bool operator<(const BakePageKey& rhs) const {
        return std::tie(x, y, z) < std::tie(rhs.x, rhs.y, rhs.z);
    }
};

class BakePageQueue {
  public:
    struct Job {
        BakePageKey key;
        uint64_t revision;
        uint32_t iteration;
    };

    // Register only resident/author-selected pages. An unbounded world
    // edit cannot implicitly allocate an unbounded number of pages.
    void Register(BakePageKey key) {
        pages_.try_emplace(key);
    }
    void Clear() {
        pages_.clear();
    }

    // Total registered pages.
    uint32_t Size() const {
        return static_cast<uint32_t>(pages_.size());
    }
    // Pages still needing bake iterations (completed < iterations). The
    // convergence threshold is the caller's Acquire budget, so it is passed in.
    uint32_t DirtyCount(uint32_t iterations) const {
        uint32_t n = 0;
        for (const auto& [key, page] : pages_)
            if (page.completed < iterations)
                ++n;
        return n;
    }

    // Invalidate both old and new edit bounds at the call site. Expand
    // by the configured transport influence distance; use InvalidateAll
    // for sky/sun changes or when a conservative local bound is unknown.
    void InvalidateRegion(const std::array<float, 3>& low,
                          const std::array<float, 3>& high,
                          float pageSize,
                          float influence) {
        if (!std::isfinite(pageSize) || pageSize <= 0.0f || !std::isfinite(influence) ||
            influence < 0.0f) {
            InvalidateAll();
            return;
        }
        for (unsigned a = 0; a < 3; ++a)
            if (!std::isfinite(low[a]) || !std::isfinite(high[a]) || low[a] > high[a]) {
                InvalidateAll();
                return;
            }
        for (auto& [key, page] : pages_) {
            const int32_t c[3] = {key.x, key.y, key.z};
            bool intersects = true;
            for (unsigned a = 0; a < 3; ++a) {
                const double start = double(c[a]) * pageSize;
                const double end = start + pageSize;
                intersects = intersects && end >= double(low[a]) - influence &&
                             start <= double(high[a]) + influence;
            }
            if (intersects)
                Dirty(page);
        }
    }

    void InvalidateAll() {
        for (auto& [key, page] : pages_)
            Dirty(page);
    }

    // A single iteration is a bounded GPU dispatch budget. Prefer visible
    // or nearby pages, but give every page a turn before refining a page.
    // The owner decides the per-frame number of calls and submits no more
    // work than fits its GPU budget.
    std::optional<Job> Acquire(BakePageKey focus, uint32_t iterations) {
        if (iterations == 0)
            return std::nullopt;
        auto best = pages_.end();
        double bestDistance = std::numeric_limits<double>::infinity();
        for (auto it = pages_.begin(); it != pages_.end(); ++it) {
            const auto& p = it->second;
            if (p.inFlight || p.completed >= iterations)
                continue;
            const double dx = double(it->first.x) - focus.x;
            const double dy = double(it->first.y) - focus.y;
            const double dz = double(it->first.z) - focus.z;
            const double distance = dx * dx + dy * dy + dz * dz;
            if (best == pages_.end() || p.completed < best->second.completed ||
                (p.completed == best->second.completed && distance < bestDistance)) {
                best = it;
                bestDistance = distance;
            }
        }
        if (best == pages_.end())
            return std::nullopt;
        auto& p = best->second;
        p.inFlight = true;
        p.flightRevision = p.revision;
        return Job{best->first, p.revision, p.completed};
    }

    // Call only after GPU completion. A scene edit during the dispatch
    // discards the obsolete result and restarts that page at iteration 0.
    // True means the caller may publish this iteration as a preview.
    bool Complete(const Job& job, bool success) {
        auto it = pages_.find(job.key);
        if (it == pages_.end())
            return false;
        auto& p = it->second;
        if (!p.inFlight || p.flightRevision != job.revision)
            return false;
        p.inFlight = false;
        if (!success || p.revision != job.revision || p.completed != job.iteration)
            return false;
        ++p.completed;
        return true;
    }

  private:
    struct Page {
        uint64_t revision = 1, flightRevision = 0;
        uint32_t completed = 0;
        bool inFlight = false;
    };
    static void Dirty(Page& p) {
        ++p.revision;
        p.completed = 0;
    }
    std::map<BakePageKey, Page> pages_;
};

} // namespace smvk::ddgi

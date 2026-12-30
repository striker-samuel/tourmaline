// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>

#include <Engine/Rendergraph/ddgi_types.h>

namespace smvk::ddgi {

// Each key spans seven intervals. The two wider levels let an offline
// survey cover districts and mountains without filling the air above them.
inline constexpr std::array<float, 4> kBakeScale{1.f, 2.f, 8.f, 96.f};
inline constexpr float BakeTraceDistance(float localDistance, float spacing) {
    // Visibility moments must reach the far corner of an interpolation cell.
    return std::max(localDistance, 2.f * spacing);
}

// A path can reach a blocker on the sun ray from its last diffuse hit.
// One cell covers probe relocation and the small per-hit ray offsets.
inline constexpr float BakeInfluenceRadius(float maxDistance, uint32_t bounces, float spacing) {
    // Include the 200 m minimum directional shadow ray from the final hit.
    return (1.0f + float(bounces)) * maxDistance + std::max(maxDistance, 200.f) + spacing;
}

// CPU-side scheduling only. World-space keys remain stable as the camera
// moves. The GPU owner retains the published page until a replacement is
// complete and retired; this queue never owns or overwrites GPU memory.
struct BakePageKey {
    int32_t x = 0, y = 0, z = 0;
    uint32_t cascade = 0;
    bool operator<(const BakePageKey& rhs) const {
        return std::tie(cascade, x, y, z) < std::tie(rhs.cascade, rhs.x, rhs.y, rhs.z);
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
    bool Register(BakePageKey key) {
        if (pages_.contains(key))
            return true;
        if (!Reserve(key))
            return false;
        pages_.try_emplace(key);
        return true;
    }
    // Loaded snapshots also occupy slots. Reserving them does not implicitly
    // enqueue a rebake, and registering a loaded key needs no extra slot.
    bool Reserve(BakePageKey key) {
        if (key.cascade >= kBakeScale.size())
            return false;
        if (slots_.size() >= kDdgiMaxBakedPages)
            return slots_.contains(key);
        slots_.insert(key);
        return true;
    }
    void Clear() {
        pages_.clear();
        slots_.clear();
    }

    size_t ReservedCount() const {
        return slots_.size();
    }
    bool Reserved(BakePageKey key) const {
        return slots_.contains(key);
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
                          float influence,
                          float baseSpacing = 0.f,
                          float maxDistance = 0.f,
                          uint32_t bounces = 0) {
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
            const auto scale = kBakeScale[key.cascade];
            const double side = scale * pageSize;
            const float spacing = scale * baseSpacing;
            const double radius =
                maxDistance > 0.f
                    ? BakeInfluenceRadius(BakeTraceDistance(maxDistance, spacing), bounces, spacing)
                    : influence + (scale - 1.f) * baseSpacing;
            bool intersects = true;
            for (unsigned a = 0; a < 3; ++a) {
                const double start = double(c[a]) * side;
                const double end = start + side;
                intersects = intersects && end >= double(low[a]) - radius &&
                             start <= double(high[a]) + radius;
            }
            if (intersects)
                Dirty(page);
        }
    }

    void InvalidateAll() {
        for (auto& [key, page] : pages_)
            Dirty(page);
    }

    bool Current(const Job& job) const {
        const auto it = pages_.find(job.key);
        return it != pages_.end() && it->second.inFlight && it->second.revision == job.revision &&
               it->second.completed == job.iteration;
    }

    // Finish a partially baked page first. The renderer has just one working
    // volume and switching keys would erase the previous iterations.
    // Resolve the page before uploading climate and lighting uniforms.
    // Looking ahead must never acquire work if the frame has no ray scene.
    std::optional<Job> Peek(BakePageKey focus, uint32_t iterations) const {
        if (iterations == 0)
            return std::nullopt;
        auto best = pages_.end();
        double bestDistance = std::numeric_limits<double>::infinity();
        for (auto it = pages_.begin(); it != pages_.end(); ++it) {
            const auto& p = it->second;
            if (p.inFlight || p.completed >= iterations)
                continue;
            const double scale = kBakeScale[it->first.cascade];
            const double focusScale =
                focus.cascade < kBakeScale.size() ? kBakeScale[focus.cascade] : 1.0;
            const double dx = double(it->first.x) * scale - focus.x * focusScale;
            const double dy = double(it->first.y) * scale - focus.y * focusScale;
            const double dz = double(it->first.z) * scale - focus.z * focusScale;
            const double distance = dx * dx + dy * dy + dz * dz;
            if (best == pages_.end() || p.completed > best->second.completed ||
                (p.completed == best->second.completed && distance < bestDistance)) {
                best = it;
                bestDistance = distance;
            }
        }
        if (best == pages_.end())
            return std::nullopt;
        return Job{best->first, best->second.revision, best->second.completed};
    }

    std::optional<Job> Acquire(BakePageKey focus, uint32_t iterations) {
        auto job = Peek(focus, iterations);
        if (job) {
            auto& p = pages_.find(job->key)->second;
            p.inFlight = true;
            p.flightRevision = p.revision;
        }
        return job;
    }

    // Intermediate iterations advance when recorded in queue order. Hold
    // the final job until readback and publication succeed. An intervening
    // edit invalidates the job and restarts its page at iteration zero.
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
    std::set<BakePageKey> slots_;
};

} // namespace smvk::ddgi

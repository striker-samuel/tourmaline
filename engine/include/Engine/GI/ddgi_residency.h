// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/GI/ddgi_page.h>
#include <compare>

#include <array>
#include <cmath>
#include <map>
#include <vector>

namespace tour::gi {

// The archive is indexed independently of the shader's descriptor limit.
// One 112 m cell contains 4x4 coarse or 8x8 fine page columns. Negative
// coordinates share the same floor convention as the baker.
class DdgiResidency {
  public:
    static constexpr uint32_t Capacity = 32; // at most 195 MiB with ten solar keys
    static constexpr uint32_t Empty = UINT32_MAX;
    struct Slot {
        uint32_t page = Empty;
        uint32_t readers = 0;
        bool active = false;
    };
    struct Request {
        uint32_t slot = Empty;
        uint32_t page = Empty;
    };
    void Add(const smvk::ddgi::BakePageHeader& h, uint32_t page) {
        const std::array<float, 3> lo{h.origin[0], h.origin[1], h.origin[2]};
        cells_[{Cell(lo[0]), Cell(lo[2])}].push_back({lo, (kDdgiPageDim - 1) * h.spacing, page});
    }
    const auto& Slots() const {
        return slots_;
    }

    // UI availability is a spatial query. It must not retire readers or
    // require the inspection pass to have already uploaded a page.
    bool HasCandidate(std::array<float, 3> eye, float radius) const {
        return VisitNearby(eye, radius, [](Hit) { return true; });
    }

    // Only the flight whose previous commands have retired releases a read.
    // Stage at most one new immutable page. The caller commits after upload.
    Request Select(std::array<float, 3> eye, float radius, uint32_t flight) {
        hits_.clear();
        for (auto& s : slots_) {
            s.readers &= ~(1u << flight);
            s.active = false;
        }
        VisitNearby(eye, radius, [&](Hit hit) {
            hits_.push_back(hit);
            return false;
        });
        // Keep the fine page at the eye ahead of coarse fallbacks. Rank
        // spatially first so a distant fine grid cannot starve the near field.
        const auto n = std::min(hits_.size(), slots_.size());
        std::partial_sort(hits_.begin(), hits_.begin() + n, hits_.end());
        uint32_t missing = Empty;
        for (size_t i = 0; i < n; ++i) {
            const auto page = hits_[i].page;
            auto at = std::find_if(
                slots_.begin(), slots_.end(), [page](const Slot& s) { return s.page == page; });
            if (at != slots_.end())
                at->active = true;
            else if (missing == Empty)
                missing = page;
        }
        if (missing != Empty)
            for (uint32_t slot = 0; slot < Capacity; ++slot)
                if (!slots_[slot].active && !slots_[slot].readers)
                    return {slot, missing};
        return {};
    }
    void Commit(Request r) {
        slots_[r.slot] = {r.page, 0, true};
    }
    void Publish(uint32_t flight) {
        for (auto& s : slots_)
            if (s.active)
                s.readers |= 1u << flight;
    }

  private:
    struct Page {
        std::array<float, 3> lo;
        float size;
        uint32_t id;
    };
    struct Hit {
        float distance, size;
        uint32_t page;
        auto operator<=>(const Hit&) const = default;
    };
    template <class Visitor>
    bool VisitNearby(std::array<float, 3> eye, float radius, Visitor visit) const {
        if (!(radius > 0) ||
            !std::all_of(eye.begin(), eye.end(), [](float f) { return std::isfinite(f); }))
            return false;
        const float reach = std::min(radius, 2048.f);
        // Include the cell to the left when the eye touches a closed page edge.
        for (auto z = Cell(eye[2] - reach) - 1; z <= Cell(eye[2] + reach); ++z)
            for (auto x = Cell(eye[0] - reach) - 1; x <= Cell(eye[0] + reach); ++x) {
                auto it = cells_.find({x, z});
                if (it == cells_.end())
                    continue;
                for (const auto& page : it->second) {
                    float distance = 0;
                    for (int i = 0; i < 3; ++i) {
                        auto delta =
                            eye[i] - std::clamp(eye[i], page.lo[i], page.lo[i] + page.size);
                        distance += delta * delta;
                    }
                    if (distance <= reach * reach && visit(Hit{distance, page.size, page.id}))
                        return true;
                }
            }
        return false;
    }
    static int64_t Cell(double v) {
        return int64_t(std::clamp(std::floor(v / 112.), -2147483648., 2147483647.));
    }
    std::map<std::pair<int64_t, int64_t>, std::vector<Page>> cells_;
    std::vector<Hit> hits_;
    std::array<Slot, Capacity> slots_{};
};
} // namespace tour::gi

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
// Index each level at its own pitch so a mountain page is found even at
// its far corner. Negative coordinates use the same floor as the baker.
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
        const auto level = DdgiPageCascade(h);
        const float span = (kDdgiPageDim - 1) * h.spacing;
        const float pitch = std::max(span, 112.f);
        cells_[level][{Cell(lo[0], pitch), Cell(lo[2], pitch)}].push_back({lo, span, page});
    }
    const auto& Slots() const {
        return slots_;
    }

    // UI availability is a spatial query. It must not retire readers or
    // require the inspection pass to have already uploaded a page.
    bool HasCandidate(std::array<float, 3> eye, float radius, bool fineOnly = false) const {
        return VisitNearby(eye, radius, fineOnly, [](Hit) { return true; });
    }

    // Only the flight whose previous commands have retired releases a read.
    // Stage at most one new immutable page. The caller commits after upload.
    Request Select(std::array<float, 3> eye, float radius, uint32_t flight, bool fineOnly = false) {
        hits_.clear();
        outer_.clear();
        for (auto& s : slots_) {
            s.readers &= ~(1u << flight);
            s.active = false;
        }
        VisitNearby(eye, radius, fineOnly, [&](Hit hit) {
            (hit.size >= WorldSpan ? outer_ : hits_).push_back(hit);
            return false;
        });
        // Keep a small outer ring even in a dense local bake. Load a
        // covering world page first. The shader still prefers the finest
        // valid sample at the receiver, independent of upload order.
        const auto n = std::min(hits_.size(), slots_.size());
        std::partial_sort(hits_.begin(), hits_.begin() + n, hits_.end());
        if (!outer_.empty()) {
            const size_t reserve = std::min<size_t>(outer_.size(), 10);
            std::partial_sort(outer_.begin(), outer_.begin() + reserve, outer_.end());
            hits_.resize(std::min(n, Capacity - reserve));
            hits_.insert(hits_.begin(), outer_.front());
            hits_.insert(hits_.end(), outer_.begin() + 1, outer_.begin() + reserve);
        } else {
            hits_.resize(n);
        }
        uint32_t missing = Empty;
        for (const auto& hit : hits_) {
            const auto page = hit.page;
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
    bool VisitNearby(std::array<float, 3> eye, float radius, bool fineOnly, Visitor visit) const {
        if (!(radius > 0) ||
            !std::all_of(eye.begin(), eye.end(), [](float f) { return std::isfinite(f); }))
            return false;
        for (size_t level = 0; level < (fineOnly ? 1u : cells_.size()); ++level) {
            const auto& cells = cells_[level];
            if (cells.empty())
                continue;
            const auto span = (kDdgiPageDim - 1) * DdgiPageSpacing(uint32_t(level));
            const float pitch = std::max(112.f, span);
            const float reach =
                std::min(std::max(radius, span >= WorldSpan ? 1.5f * span : 0.f), 2048.f);
            for (auto z = Cell(eye[2] - reach, pitch) - 1; z <= Cell(eye[2] + reach, pitch); ++z)
                for (auto x = Cell(eye[0] - reach, pitch) - 1; x <= Cell(eye[0] + reach, pitch);
                     ++x) {
                    auto it = cells.find({x, z});
                    if (it == cells.end())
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
        }
        return false;
    }
    static constexpr float WorldSpan = (kDdgiPageDim - 1) * DdgiPageSpacing(3);
    static int64_t Cell(double v, float pitch) {
        return int64_t(std::clamp(std::floor(v / pitch), -2147483648., 2147483647.));
    }
    using Cells = std::map<std::pair<int64_t, int64_t>, std::vector<Page>>;
    std::array<Cells, smvk::ddgi::kBakeScale.size()> cells_;
    std::vector<Hit> outer_;
    std::vector<Hit> hits_;
    std::array<Slot, Capacity> slots_{};
};
// A streamed flight has at most 32 descriptors. Give each a bit in
// three periodic world-space interval tables so a fragment can reject
// most rows with three reads. Aliases can only add work. The exact AABB
// and validity tests still run in descriptor order. Include both ends:
// two pages can supply the probe at a shared face, edge or corner.
struct DdgiPageMasks {
    static constexpr uint32_t Buckets = 128;
    static constexpr float Pitch = 32.f;
    static_assert(DdgiResidency::Capacity <= 32);
    uint32_t axes[3][Buckets]{};

    static uint32_t Bucket(float coordinate) {
        return uint32_t(int64_t(std::floor(coordinate / Pitch))) & (Buckets - 1);
    }
    void Add(const smvk::ddgi::VolumeDesc& d, uint32_t row) {
        for (unsigned a = 0; a < 3; ++a) {
            const float length = float(d.dims[a] - 1) * d.spacing;
            const auto first = Bucket(d.origin[a]);
            const auto last = Bucket(d.origin[a] + length);
            const auto steps =
                length >= (Buckets - 1) * Pitch ? Buckets - 1 : (last - first) & (Buckets - 1);
            for (uint32_t i = 0; i <= steps; ++i)
                axes[a][(first + i) & (Buckets - 1)] |= 1u << row;
        }
    }
};
static_assert(sizeof(DdgiPageMasks) == 3 * 128 * 4);

} // namespace tour::gi

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Host policy for the four-way tile emitted by tour_grid.py. Node IDs are
// opaque to this selector. A complete group has one coarse root OR 16
// individual exteriors. Clipped groups always retain their individual cells.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace app::bistro {

struct Pose {
    int x, z, yaw;
};

inline constexpr uint32_t None = UINT32_MAX;
inline constexpr std::array<Pose, 4> Tile{{{0, 0, 0}, {77, -38, 3}, {38, 77, 1}, {115, 39, 2}}};

inline Pose Cell(int x, int z, unsigned i) {
    const auto p = Tile[i % 4];
    const int u = (i / 4) % 2, v = i / 8;
    return {x + p.x + 154 * u + 55 * v, z + p.z - 55 * u + 154 * v, p.yaw};
}

class DetailGrid {
    struct Group {
        int x, z;
        std::array<uint32_t, 16> singles;
        uint32_t coarse = None;
        Group(int x, int z) : x(x), z(z) {
            singles.fill(None);
        }
    };
    struct Slot {
        uint32_t node, cell = None;
    };
    using Distance = std::pair<float, uint32_t>;
    std::map<std::pair<int, int>, uint32_t> index_;
    std::vector<Group> groups_;
    std::vector<Slot> slots_;
    std::vector<uint32_t> complete_, clipped_, donors_, receivers_;
    std::vector<Distance> ranking_, wanted_;
    size_t nearCount_ = 0;
    bool first_ = true;

    Group& Get(int x, int z) {
        auto [it, added] = index_.try_emplace({x, z}, uint32_t(groups_.size()));
        if (added)
            groups_.emplace_back(x, z);
        return groups_[it->second];
    }

  public:
    // Invert the 4x4 group basis exactly. Negative indices need no rounding.
    bool Add(Pose p, uint32_t node, bool coarse) {
        for (unsigned i = 0; i < (coarse ? 1u : 16u); ++i) {
            const auto offset = Cell(0, 0, i);
            if (offset.yaw != p.yaw)
                continue;
            const int x = p.x - offset.x, z = p.z - offset.z;
            if ((154LL * x - 55LL * z) % 53482 || (55LL * x + 154LL * z) % 53482)
                continue;
            auto& g = Get(x, z);
            if (coarse ? (g.coarse != None || std::any_of(g.singles.begin(),
                                                          g.singles.end(),
                                                          [](auto id) { return id != None; }))
                       : (g.coarse != None || g.singles[i] != None))
                return false;
            (coarse ? g.coarse : g.singles[i]) = node;
            return true;
        }
        return false;
    }

    bool Start(const std::vector<uint32_t>& detailRoots) {
        if (detailRoots.empty() || !slots_.empty())
            return false;
        for (auto node : detailRoots)
            slots_.push_back({node});
        for (uint32_t i = 0; i < groups_.size(); ++i) {
            const auto& g = groups_[i];
            if (g.coarse == None) {
                if (std::find(g.singles.begin(), g.singles.end(), None) != g.singles.end()) {
                    clipped_.push_back(i);
                    continue;
                }
                ++nearCount_;
            }
            complete_.push_back(i);
        }
        ranking_.reserve(complete_.size());
        wanted_.reserve(slots_.size() + 1);
        index_.clear();
        return nearCount_ && nearCount_ < complete_.size();
    }

    uint32_t Active() const {
        return uint32_t(
            std::count_if(slots_.begin(), slots_.end(), [](auto s) { return s.cell != None; }));
    }

    // Only the symmetric difference writes transforms. Stable slot ownership
    // matters: reordering all 2,909 meshes of a block is expensive.
    template <class Apply> bool Update(float x, float z, float radius, Apply apply) {
        auto distance = [&](float cx, float cz) {
            return (cx - x) * (cx - x) + (cz - z) * (cz - z);
        };
        ranking_.clear();
        for (uint32_t i : complete_) {
            const auto& g = groups_[i];
            // The average of the sixteen pivots in a group.
            ranking_.emplace_back(distance(g.x + 162.f, g.z + 69.f), i);
        }
        std::nth_element(ranking_.begin(), ranking_.begin() + nearCount_, ranking_.end());
        donors_.clear();
        receivers_.clear();
        for (size_t i = 0; i < ranking_.size(); ++i) {
            const auto id = ranking_[i].second;
            if (i < nearCount_ && groups_[id].coarse != None)
                receivers_.push_back(id);
            if (i >= nearCount_ && groups_[id].coarse == None)
                donors_.push_back(id);
        }
        for (size_t k = 0; k < donors_.size(); ++k) {
            auto& from = groups_[donors_[k]];
            auto& to = groups_[receivers_[k]];
            std::swap(from.coarse, to.coarse);
            std::swap(from.singles, to.singles);
            apply(from.coarse, Pose{from.x, from.z, 0}, true);
            for (unsigned j = 0; j < 16; ++j)
                apply(to.singles[j], Cell(to.x, to.z, j), true);
        }

        // Pick the closest in-radius pivots within the authored pool budget.
        // Ties use the stable cell index, independent of nth_element order.
        wanted_.clear();
        auto consider = [&](uint32_t id) {
            const auto& g = groups_[id];
            for (uint32_t j = 0; j < 16; ++j) {
                if (g.singles[j] == None)
                    continue;
                const auto p = Cell(g.x, g.z, j);
                const Distance d{distance(float(p.x), float(p.z)), id * 16 + j};
                if (d.first > radius * radius ||
                    (wanted_.size() == slots_.size() && d >= wanted_.back()))
                    continue;
                wanted_.insert(std::lower_bound(wanted_.begin(), wanted_.end(), d), d);
                if (wanted_.size() > slots_.size())
                    wanted_.pop_back();
            }
        };
        if (radius > 0) {
            for (size_t i = 0; i < nearCount_; ++i)
                consider(ranking_[i].second);
            for (auto id : clipped_)
                consider(id);
        }
        bool changed = first_ || !donors_.empty();
        for (auto& s : slots_) {
            if (s.cell == None)
                continue;
            auto it = std::find_if(
                wanted_.begin(), wanted_.end(), [&](auto d) { return d.second == s.cell; });
            if (it != wanted_.end()) {
                wanted_.erase(it);
                continue;
            }
            const auto& g = groups_[s.cell / 16];
            const unsigned j = s.cell % 16;
            if (g.coarse == None)
                apply(g.singles[j], Cell(g.x, g.z, j), true);
            s.cell = None;
            apply(s.node, Pose{}, false);
            changed = true;
        }
        for (auto& s : slots_) {
            if (s.cell != None)
                continue;
            if (wanted_.empty()) {
                if (first_)
                    apply(s.node, Pose{}, false);
                continue;
            }
            s.cell = wanted_.back().second;
            wanted_.pop_back();
            const auto& g = groups_[s.cell / 16];
            const unsigned j = s.cell % 16;
            const auto p = Cell(g.x, g.z, j);
            apply(g.singles[j], p, false);
            apply(s.node, p, true);
            changed = true;
        }
        first_ = false;
        return changed;
    }
};

} // namespace app::bistro

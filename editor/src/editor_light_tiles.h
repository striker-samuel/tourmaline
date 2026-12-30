// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace editor::lighting {
enum class Mode { Off, Cost, Affected, Compare, Visibility };
constexpr uint32_t missing = UINT32_MAX;
struct Tile {
    uint32_t approximate{}, accurate{}, final{};
    bool member{};
    int64_t difference() const {
        return int64_t(approximate) - accurate;
    }
};
// Each production counter is capped at 96 by the DS phase that writes it.
// Conversion happens once here. Arithmetic and test inputs are full width.
inline Tile unpack(uint32_t w) {
    return {w & 255u, (w >> 8) & 255u, (w >> 16) & 255u, bool(w & (1u << 24))};
}
struct View {
    uint64_t scene{}, settings{};
    uint32_t node{missing}, component{missing}, generation{};
    std::string uuid;
    std::array<float, 16> projection{};
    uint32_t width{}, height{};
    uint32_t columns() const {
        return (width + 7) / 8;
    }
    uint32_t count() const {
        return columns() * ((height + 7) / 8);
    }
    const char* contextMismatch(const View& other) const {
        if (scene != other.scene)
            return "Scene changed";
        if (node != other.node || generation != other.generation || component != other.component ||
            uuid != other.uuid)
            return "Selection changed";
        if (width != other.width || height != other.height)
            return "Render size changed";
        if (settings != other.settings)
            return "Pipeline settings changed";
        return nullptr;
    }
    const char* mismatch(const View& other) const {
        if (const auto* why = contextMismatch(other))
            return why;
        if (projection != other.projection)
            return "Camera or projection changed";
        return nullptr;
    }
};
struct Token {
    View view;
    uint64_t frame{}, revision{};
    uint32_t sorted{missing};
    // A tile comparison needs the same camera. GPU time is useful precisely
    // while flying, provided the workload and selected light stay the same.
    bool sameTimingContext(const Token& other) const {
        return frame && other.frame && revision == other.revision && scoped() == other.scoped() &&
               !view.contextMismatch(other.view);
    }
    bool scoped() const {
        return view.node != missing && view.component != missing && sorted != missing;
    }
};
struct Summary {
    uint64_t pairs{};
    uint32_t tiles{}, affected{}, overlap{}, p95{}, peak{}, negative{};
    double mean() const {
        return tiles ? double(pairs) / tiles : 0;
    }
    double percent() const {
        return tiles ? double(affected) * 100 / tiles : 0;
    }
};
struct Delta {
    uint32_t added{}, removed{}, retained{};
    int net() const {
        return int(added) - int(removed);
    }
};
struct Snapshot {
    Token token;
    Summary stats;
    std::vector<uint32_t> bits;
    bool contains(uint32_t i) const {
        return i < stats.tiles && !bits.empty() && (bits[i / 32] & (1u << (i % 32)));
    }
};
template <class T>
inline bool summarize(Snapshot& to,
                      const Token& token,
                      std::span<const T> rows,
                      const Snapshot* baseline,
                      Delta& delta) {
    const auto n = token.view.count();
    if (!n || rows.size() != n)
        return false;
    const bool scoped = token.scoped();
    to.token = token;
    to.bits.assign(scoped ? (n + 31) / 32 : 0, 0);
    to.stats = {};
    auto& s = to.stats;
    s.tiles = n;
    delta = {};
    std::array<uint32_t, 256> histogram{};
    auto tile = [](T v) -> Tile {
        if constexpr (std::is_same_v<T, Tile>)
            return v;
        else
            return unpack(v);
    };
    for (uint32_t i = 0; i < n; ++i) {
        const auto t = tile(rows[i]);
        s.pairs += t.final;
        s.peak = std::max(s.peak, t.final);
        s.negative += t.approximate < t.accurate;
        if (t.final < histogram.size())
            ++histogram[t.final];
        if (scoped && t.member) {
            to.bits[i / 32] |= 1u << (i % 32);
            ++s.affected;
            s.overlap += t.final >= 2;
            if (baseline)
                delta.retained += baseline->contains(i);
        }
    }
    if (baseline && scoped) {
        delta.added = s.affected - delta.retained;
        delta.removed = baseline->stats.affected - delta.retained;
    }
    const uint32_t rank = n - n / 20;
    uint32_t total = 0;
    for (uint32_t i = 0; i < histogram.size(); ++i) {
        total += histogram[i];
        if (total >= rank) {
            s.p95 = i;
            return true;
        }
    }
    // A producer with wider counters can exceed the fast histogram.
    std::vector<uint32_t> wide;
    for (auto& row : rows)
        wide.push_back(tile(row).final);
    auto p = wide.begin() + rank - 1;
    std::nth_element(wide.begin(), p, wide.end());
    s.p95 = *p;
    return true;
}
struct Session {
    Snapshot live, base;
    Token current;
    Delta delta;
    std::string reason;
    uint64_t skipped{}, published{}, version{}, epoch{};
    bool pinned() const {
        return base.stats.tiles != 0;
    }
    void clear() {
        base = {};
        delta = {};
        ++version;
    }
    void reset(const char* why) {
        if (pinned())
            clear();
        live = {};
        current = {};
        reason = why;
        ++epoch;
    }
    void begin(const Token& next) {
        if (!current.frame)
            reason.clear();
        if (current.frame) {
            if (const auto* why = current.view.mismatch(next.view))
                reset(why);
            else if (current.scoped() != next.scoped())
                reset("Light unavailable");
            else if (current.revision != next.revision) {
                live = {};
                delta = {};
                ++epoch;
            }
        }
        current = next;
    }
    bool pin() {
        if (!live.stats.tiles || !live.token.scoped())
            return false;
        base = live;
        delta = {0, 0, base.stats.affected};
        reason.clear();
        ++version;
        return true;
    }
    bool matches(const Token& stamp, uint64_t serial) const {
        return current.frame && serial == epoch && stamp.revision == current.revision &&
               !stamp.view.mismatch(current.view) && stamp.scoped() == current.scoped() &&
               stamp.frame > live.token.frame && stamp.frame <= current.frame;
    }
    template <class T> bool accept(const Token& stamp, uint64_t serial, std::span<const T> words) {
        if (!matches(stamp, serial) ||
            !summarize(live, stamp, words, pinned() ? &base : nullptr, delta)) {
            ++skipped;
            return false;
        }
        ++published;
        return true;
    }
};
struct Timing {
    double median{}, p95{};
    size_t count{};
    uint64_t latest{};
};
// Include the shared passes that actually draw placement. Their times also
// include the rest of the scene, so never label their sum "placement cost".
inline bool proceduralInterval(std::string_view name) {
    return name.starts_with("Placement") || name.starts_with("Canopy") ||
           name.starts_with("Terrain") || name.starts_with("ShadowCascade") ||
           name.starts_with("GPUSceneCascadeBuild") || name == "Main";
}
struct History {
    static constexpr size_t capacity = 120;
    struct Row {
        std::array<double, capacity> samples{};
        std::array<uint64_t, capacity> frames{};
        Timing stats(uint64_t newest) const {
            std::array<double, capacity> sorted;
            size_t n = 0;
            uint64_t last = 0;
            for (size_t i = 0; i < capacity; ++i)
                if (frames[i] && frames[i] <= newest && newest - frames[i] < capacity) {
                    sorted[n++] = samples[i];
                    last = std::max(last, frames[i]);
                }
            if (!n)
                return {};
            std::sort(sorted.begin(), sorted.begin() + n);
            return {(sorted[n / 2] + sorted[(n - 1) / 2]) * 0.5, sorted[n - n / 20 - 1], n, last};
        }
    };
    uint64_t newest{};
    std::map<std::string, Row, std::less<>> rows;
    void add(uint64_t frame, const std::string& name, double ms) {
        if (!frame || !(ms >= 0) || !std::isfinite(ms) || newest > frame)
            return;
        newest = frame;
        auto& row = rows[name];
        const auto i = frame % capacity;
        // The graph can record several instances of one pass (e.g. one
        // cascade build per split). Count the frame once and sum its valid
        // intervals before computing percentiles, as in the benchmark.
        if (row.frames[i] == frame)
            row.samples[i] += ms;
        else {
            row.frames[i] = frame;
            row.samples[i] = ms;
        }
    }
};
} // namespace editor::lighting

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>

// Experimental, one immutable texture revision per cache. Page numbers are
// dense feedback bit indices, local to that revision. See virtual_texture.hlsli.
namespace tour::vt {
inline constexpr uint32_t Interior = 128;
inline constexpr uint32_t Pitch = Interior + 2;
inline constexpr uint32_t Missing = UINT32_MAX;

struct Page {
    uint32_t mip, x, y;
};

struct Address {
    uint32_t page, layer;
    float u, v;
};

class Layout {
    struct Level {
        uint32_t width, height, columns, first;
    };
    Level levels[10]{};
    uint32_t last = 0, count = 0;

  public:
    Layout(uint32_t width, uint32_t height) {
        // Bound table size and float addressing error. Stop at the first
        // single-page level. This is a magnification/detail cache.
        if (!width || !height || width > 65536 || height > 65536)
            return;
        for (;;) {
            uint32_t cols = (width + Interior - 1) / Interior;
            uint32_t rows = (height + Interior - 1) / Interior;
            levels[last] = {width, height, cols, count};
            count += cols * rows;
            if (cols * rows == 1)
                break;
            ++last;
            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
        }
    }

    uint32_t PageCount() const {
        return count;
    }
    uint32_t FeedbackWords() const {
        return (count + 31) / 32;
    }
    uint32_t LastMip() const {
        return last;
    }
    uint32_t Root() const {
        return count ? count - 1 : Missing;
    }

    bool Decode(uint32_t id, Page& page) const {
        if (id >= count)
            return false;
        uint32_t mip = last;
        while (id < levels[mip].first)
            --mip;
        const auto& l = levels[mip];
        uint32_t local = id - l.first;
        page = {mip, local % l.columns, local / l.columns};
        return true;
    }

    // Extract from the complete source mip, including real neighbor texels
    // across internal edges. Only the image boundary replicates edge texels.
    template <class Texel>
    bool Extract(uint32_t id, const Texel* mip, size_t texels, Texel* dst, size_t capacity) const {
        Page p;
        if (!Decode(id, p) || !mip || !dst || capacity < Pitch * Pitch)
            return false;
        const auto& l = levels[p.mip];
        if (uint64_t(l.width) * l.height != texels)
            return false;
        for (uint32_t y = 0; y < Pitch; ++y) {
            uint32_t sy = std::clamp(p.y * Interior + y, 1u, l.height) - 1;
            for (uint32_t x = 0; x < Pitch; ++x) {
                uint32_t sx = std::clamp(p.x * Interior + x, 1u, l.width) - 1;
                dst[y * Pitch + x] = mip[size_t(sy) * l.width + sx];
            }
        }
        return true;
    }

    // Recompute from UV at every level. Dividing page coordinates by two
    // can pick a nonexistent parent on odd-sized images.
    Address Locate(float u, float v, uint32_t mip) const {
        if (!count || !std::isfinite(u) || !std::isfinite(v))
            return {Missing, Missing, 0, 0};
        const auto& l = levels[std::min(mip, last)];
        float x = std::clamp(u, 0.f, 1.f) * float(l.width);
        float y = std::clamp(v, 0.f, 1.f) * float(l.height);
        uint32_t col = std::min(uint32_t(x), l.width - 1) / Interior;
        uint32_t row = std::min(uint32_t(y), l.height - 1) / Interior;
        return {l.first + row * l.columns + col,
                Missing,
                (x - float(col * Interior) + 1) / Pitch,
                (y - float(row * Interior) + 1) / Pitch};
    }
};

struct Ticket {
    uint64_t revision, serial;
    uint32_t page, layer;
};

struct Stats {
    uint32_t hits = 0, misses = 0, issued = 0, evictions = 0;
};

// Single render-thread owner. Fixed storage after creation. Layer zero is
// reserved for the root. Publishing and retiring use separate timelines:
// Finish follows writer completion, Snapshot records the last possible reader.
class Cache {
    enum class State { Free, Writing, Resident, Retiring };
    struct Slot {
        State state = State::Free;
        uint32_t page = Missing;
        uint64_t serial = 0, touched = 0, reader = 0;
    };
    Layout layout;
    uint64_t revision, serial = 0, tick = 0, submitted = 0;
    uint32_t capacity;
    std::unique_ptr<Slot[]> slots;
    std::unique_ptr<uint32_t[]> table;
    std::unique_ptr<bool[]> writing;
    std::unique_ptr<uint32_t[]> candidates;

    Cache(Layout l, uint64_t rev, uint32_t layers)
        : layout(l), revision(rev), capacity(layers), slots(new (std::nothrow) Slot[layers]),
          table(new (std::nothrow) uint32_t[l.PageCount()]),
          writing(new (std::nothrow) bool[l.PageCount()]{}),
          candidates(new (std::nothrow) uint32_t[layers]) {}

    Ticket Begin(uint32_t page, uint32_t layer) {
        writing[page] = true;
        slots[layer] = {State::Writing, page, ++serial, tick, 0};
        return {revision, serial, page, layer};
    }

  public:
    static std::unique_ptr<Cache> Create(Layout l, uint64_t rev, uint32_t layers) {
        if (!l.PageCount() || !rev || !layers || layers > l.PageCount())
            return {};
        std::unique_ptr<Cache> c(new (std::nothrow) Cache(l, rev, layers));
        if (!c || !c->slots || !c->table || !c->writing || !c->candidates)
            return {};
        std::fill_n(c->table.get(), l.PageCount(), Missing);
        return c;
    }

    // On failure the writer must also be quiescent before returning its slot.
    bool Finish(Ticket t, bool success) {
        if (t.revision != revision || t.layer >= capacity)
            return false;
        auto& s = slots[t.layer];
        if (s.state != State::Writing || s.serial != t.serial || s.page != t.page)
            return false;
        writing[t.page] = false;
        if (success) {
            s.state = State::Resident;
            table[t.page] = t.layer;
        } else {
            s = {};
        }
        return true;
    }

    bool Snapshot(uint64_t fence, uint32_t* dst, size_t entries) {
        if (!dst || entries < layout.PageCount() || fence <= submitted ||
            table[layout.Root()] == Missing)
            return false;
        submitted = fence;
        std::copy_n(table.get(), layout.PageCount(), dst);
        for (uint32_t i = 0; i < capacity; ++i)
            if (slots[i].state == State::Resident)
                slots[i].reader = fence;
        return true;
    }

    Address Resolve(float u, float v, uint32_t mip) const {
        for (mip = std::min(mip, layout.LastMip()); mip <= layout.LastMip(); ++mip) {
            auto a = layout.Locate(u, v, mip);
            if (a.page == Missing)
                break;
            a.layer = table[a.page];
            if (a.layer != Missing)
                return a;
        }
        return {Missing, Missing, 0, 0};
    }

    // One bit per requested page. Replay demand every frame. Output capacity
    // is the upload budget in pages. Never displace this batch's hits.
    Stats Plan(uint64_t rev,
               const uint32_t* bits,
               size_t words,
               uint64_t completed,
               Ticket* out,
               size_t budget) {
        Stats stats;
        if (rev != revision || !bits || words != layout.FeedbackWords() || completed > submitted ||
            (budget && !out))
            return stats;
        ++tick;
        if (slots[0].state == State::Free && budget)
            out[stats.issued++] = Begin(layout.Root(), 0);
        if (slots[0].state != State::Resident)
            return stats;

        uint32_t retiring = 0, deferred = 0, available = 0;
        for (uint32_t i = 0; i < capacity; ++i) {
            auto& s = slots[i];
            if (s.state == State::Retiring) {
                if (s.reader <= completed)
                    s = {};
                else
                    ++retiring;
            }
            if (s.state == State::Resident && (bits[s.page / 32] & (1u << (s.page % 32)))) {
                s.touched = tick;
                ++stats.hits;
            } else if (i && (s.state == State::Free || s.state == State::Resident)) {
                candidates[available++] = i;
            }
        }

        // Free slots have timestamp zero. Build once per batch, then pay
        // logarithmic cost per replacement even if all feedback bits are set.
        auto newer = [&](uint32_t a, uint32_t b) { return slots[a].touched > slots[b].touched; };
        auto* heap = candidates.get();
        std::make_heap(heap, heap + available, newer);

        // Higher IDs put coarse levels first. Skip empty words and bound
        // the expensive victim searches even for saturated feedback.
        for (size_t w = words; w-- > 0;) {
            uint32_t mask = bits[w];
            while (mask) {
                uint32_t bit = std::bit_width(mask) - 1;
                mask ^= 1u << bit;
                uint32_t id = uint32_t(w) * 32 + bit;
                if (id >= layout.PageCount() || table[id] != Missing)
                    continue;
                ++stats.misses;
                if (writing[id] || !available || stats.issued + deferred >= budget)
                    continue;
                uint32_t victim = heap[0];
                auto& s = slots[victim];
                // Count already retiring storage toward outstanding misses
                // before unmapping more pages on consecutive frames.
                if (s.state == State::Resident && retiring) {
                    --retiring;
                    continue;
                }
                std::pop_heap(heap, heap + available, newer);
                --available;
                if (s.state == State::Resident) {
                    table[s.page] = Missing;
                    ++stats.evictions;
                    if (s.reader > completed) {
                        s.state = State::Retiring;
                        ++deferred;
                        continue;
                    }
                }
                out[stats.issued++] = Begin(id, victim);
            }
        }
        return stats;
    }
};
} // namespace tour::vt

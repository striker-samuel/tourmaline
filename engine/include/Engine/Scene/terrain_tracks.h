// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <unordered_map>

namespace tour {

// Sparse signed compression, in centimetres. Keep the CPU imprint after
// leaving the camera window. Each flight owns a toroidal window of pages in
// its existing terrain patch buffer. See terrain_tracks.hlsli for the layout.
class TerrainTracks {
  public:
    static constexpr int Rate = 8, Page = 128, Side = 16, Slots = Side * Side;
    using Samples = std::array<int8_t, Page * Page>;
    struct Directory {
        int32_t x, z;
        float bumps;
        float snowLine;
        std::array<uint32_t, Slots> offsets;
    };
    static_assert(sizeof(Directory) == 16 + Slots * 4);
    static constexpr size_t Bytes = sizeof(Directory) + sizeof(Samples) * Slots;
    struct Cache {
        std::array<uint64_t, Slots> revision{};
    };

    float bumpHeight = 0;
    float snowLine = 0;
    void Clear() {
        pages_.clear();
        // Keep revision increasing, including on a replay at the same origin.
    }
    size_t Pages() const {
        return pages_.size();
    }

    // Sweep the contact footprint, retaining the deepest impression. Displaced
    // material piles up at the sides but never fills another roller's rut.
    void Stamp(glm::vec2 a, glm::vec2 b, float radius, float depth, float clumpiness = 0.f) {
        if (!(radius > 0 && radius <= 16 && depth > 0 && std::isfinite(depth) &&
              glm::all(glm::lessThan(glm::abs(a), glm::vec2(1e6f))) &&
              glm::all(glm::lessThan(glm::abs(b - a), glm::vec2(64.f)))))
            return;
        const float reach = std::max(radius * 1.45f, .22f);
        const glm::ivec2 lo(glm::floor((glm::min(a, b) - reach) * float(Rate)));
        const glm::ivec2 hi(glm::floor((glm::max(a, b) + reach) * float(Rate)));
        const auto axis = b - a;
        const float inv = 1.f / std::max(glm::dot(axis, axis), .000001f);
        const float width = std::max(.15f, radius);
        const float cm = std::min(depth * 100.f, 127.f);
        for (int pz = Cell(lo.y); pz <= Cell(hi.y); ++pz) {
            for (int px = Cell(lo.x); px <= Cell(hi.x); ++px) {
                auto& page = pages_[Key(px, pz)];
                const glm::ivec2 base(px * Page, pz * Page);
                auto first = glm::max(lo - base, glm::ivec2(0));
                auto last = glm::min(hi - base, glm::ivec2(Page - 1));
                bool changed = false;
                for (int z = first.y; z <= last.y; ++z) {
                    for (int x = first.x; x <= last.x; ++x) {
                        auto d = (glm::vec2(base + glm::ivec2(x, z)) + .5f) / float(Rate) - a;
                        d -= axis * std::clamp(glm::dot(d, axis) * inv, 0.f, 1.f);
                        float r2 = glm::dot(d, d) / (width * width);
                        if (r2 > 2.1f)
                            continue;
                        // World-space clumps stay put as successive sweeps overlap a bank.
                        uint32_t h = (uint32_t(base.x + x) >> 2) * 1597334677u +
                                     (uint32_t(base.y + z) >> 2) * 3812015801u;
                        h = (h ^ (h >> 16)) * 2246822519u;
                        const float clump = (float(h >> 24) / 127.5f - 1.f) * clumpiness;
                        r2 *= 1.f + .10f * clump;
                        float ridge = std::max(0.f, 1.f - std::abs(r2 - 1.46f) * 1.68f);
                        ridge *= (.32f + .18f * clump);
                        const int value =
                            int(std::round(cm * (glm::smoothstep(0.f, 1.f, 1.f - r2) - ridge)));
                        auto& old = page.data[z * Page + x];
                        if ((value > 0 && value > old) || (value < 0 && old <= 0 && value < old)) {
                            old = int8_t(value);
                            changed = true;
                        }
                    }
                }
                if (changed)
                    page.revision = ++clock_;
            }
        }
    }

    template <class Upload> void Publish(glm::vec2 eye, Cache& cache, Upload upload) const {
        const glm::ivec2 center(glm::floor(eye * (float(Rate) / Page)));
        Directory table{center.x - Side / 2, center.y - Side / 2, bumpHeight, snowLine, {}};
        for (int z = table.z; z < table.z + Side; ++z) {
            for (int x = table.x; x < table.x + Side; ++x) {
                const auto it = pages_.find(Key(x, z));
                if (it == pages_.end() || !it->second.revision)
                    continue;
                const auto& page = it->second;
                const uint32_t slot =
                    (uint32_t(z) & (Side - 1)) * Side + (uint32_t(x) & (Side - 1));
                const uint32_t offset = uint32_t(sizeof(Directory) + sizeof(Samples) * slot);
                table.offsets[slot] = offset;
                if (cache.revision[slot] != page.revision) {
                    upload(offset, page.data.data(), sizeof(Samples));
                    cache.revision[slot] = page.revision;
                }
            }
        }
        upload(0, &table, sizeof(table));
    }

  private:
    struct Tile {
        Samples data{};
        uint64_t revision = 0;
    };
    static int Cell(int i) {
        return i >= 0 ? i / Page : -1 - ((-1 - i) / Page);
    }
    static uint64_t Key(int x, int z) {
        return (uint64_t(uint32_t(x)) << 32u) | uint32_t(z);
    }
    std::unordered_map<uint64_t, Tile> pages_;
    uint64_t clock_ = 0;
};

} // namespace tour

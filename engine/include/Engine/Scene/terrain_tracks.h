// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldFields/StampPalette.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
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
        // Count mapped pages, including unchanged pages already on this flight.
        uint32_t mapped = 0;
        uint32_t reserved[3]{};
    };
    static_assert(offsetof(Directory, mapped) == 1040 && sizeof(Directory) == 1056);
    static constexpr size_t Bytes = sizeof(Directory) + sizeof(Samples) * Slots;
    struct Cache {
        std::array<uint64_t, Slots> revision{};
    };

    float bumpHeight = 0;
    float snowLine = 0;
    void Clear() {
        pages_.clear();
        retired_.clear();
        // Keep revision increasing, including on a replay at the same origin.
    }
    // A replay invalidates the directory immediately. Keep at most one
    // old run of CPU tiles, invisible to both Stamp and Publish. The clock
    // stays monotonic so a flight cache cannot reuse stale track contents.
    void RetirePages() {
        retired_.clear();
        retired_.swap(pages_);
    }
    size_t ReleaseRetiredPages(size_t budget) {
        while (budget && !retired_.empty()) {
            retired_.erase(retired_.begin());
            --budget;
        }
        return retired_.size();
    }
    size_t Pages() const {
        return pages_.size();
    }

    // A continuous sweep avoids gaps even when the body travels further
    // than its diameter between updates.
    void Stamp(glm::vec2 a, glm::vec2 b, float radius, float depth, float clumpiness = 0.f) {
        Sweep(a, b, radius, depth, clumpiness, nullptr, 0.f);
    }

    // A rolling mask runs across the width of the contact and repeats along
    // the path. Pass cumulative distance at a to keep the phase continuous.
    void StampSweep(const StampPalette& palette,
                    StampPalette::Id id,
                    glm::vec2 a,
                    glm::vec2 b,
                    float radius,
                    float depth,
                    float distance,
                    float period) {
        const auto* mask = palette.Resolve(id);
        if (mask && std::isfinite(distance) && period > 0.f && std::isfinite(period))
            Sweep(a, b, radius, depth, 0.f, mask, distance / period, 1.f / period);
    }

    // Oriented individual imprints. A negative depth deposits material,
    // respecting the same deepest-contact rule as swept compression.
    void StampTexture(const StampPalette& palette,
                      StampPalette::Id id,
                      glm::vec2 center,
                      glm::vec2 forward,
                      glm::vec2 size,
                      float depth) {
        const auto* mask = palette.Resolve(id);
        const float length = glm::length(forward);
        if (!mask || !(length > 1e-6f && std::isfinite(length) && size.x > 0.f && size.y > 0.f &&
                       size.x <= 32.f && size.y <= 32.f))
            return;
        forward /= length;
        const glm::vec2 right(-forward.y, forward.x);
        const auto reach = .5f * (glm::abs(right) * size.x + glm::abs(forward) * size.y);
        const auto u = right / size.x, v = forward / size.y;
        Raster(center, center, reach, depth, [&](glm::vec2 p, glm::ivec2) {
            const auto d = p - center;
            return std::copysign(mask->Sample(.5f + glm::dot(d, u), .5f + glm::dot(d, v)), depth);
        });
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
                ++table.mapped;
                if (cache.revision[slot] != page.revision) {
                    upload(offset, page.data.data(), sizeof(Samples));
                    cache.revision[slot] = page.revision;
                }
            }
        }
        upload(0, &table, sizeof(table));
    }

  private:
    void Sweep(glm::vec2 a,
               glm::vec2 b,
               float radius,
               float depth,
               float clumpiness,
               const StampPalette::Mask* profile,
               float phase,
               float frequency = 0.f) {
        if (!(radius > 0.f && radius <= 16.f && depth > 0.f && std::isfinite(clumpiness) &&
              std::isfinite(phase) && std::isfinite(frequency)))
            return;
        const auto axis = b - a;
        const float length = glm::length(axis);
        const auto along = length > 1e-6f ? axis / length : glm::vec2(0, -1);
        const glm::vec2 across(-along.y, along.x);
        const float width = std::max(.15f, radius);
        const float scale = 1.f / (width * width);
        const glm::vec2 reach(std::max(radius * 1.45f, .22f));
        Raster(a, b, reach, depth, [&](glm::vec2 p, glm::ivec2 cell) {
            const auto d = p - a;
            const float s = glm::dot(d, along);
            const auto delta = d - along * std::clamp(s, 0.f, length);
            float r2 = glm::dot(delta, delta) * scale;
            if (r2 > 2.1f)
                return 0.f;
            if (profile) {
                // Sample caps at the extension of the same travel phase.
                // Repeated contacts must not erase the imprint between steps.
                const float v = phase + s * frequency;
                const float side = std::copysign(std::sqrt(r2), glm::dot(d, across));
                const float pressure = profile->Sample(.5f + .5f * side, v - std::floor(v));
                const float lip = std::max(0.f, 1.f - std::abs(r2 - 1.42f) * 2.2f);
                return pressure - .15f * lip * lip;
            }
            uint32_t h =
                (uint32_t(cell.x) >> 2) * 1597334677u + (uint32_t(cell.y) >> 2) * 3812015801u;
            h = (h ^ (h >> 16)) * 2246822519u;
            const float clump = (float(h >> 24) / 127.5f - 1.f) * clumpiness;
            r2 *= 1.f + .10f * clump;
            float ridge = std::max(0.f, 1.f - std::abs(r2 - 1.46f) * 1.68f);
            ridge *= (.32f + .18f * clump);
            return glm::smoothstep(0.f, 1.f, 1.f - r2) - ridge;
        });
    }

    template <class Pressure>
    void Raster(glm::vec2 a, glm::vec2 b, glm::vec2 reach, float depth, Pressure pressure) {
        if (!(depth != 0.f && std::isfinite(depth) &&
              glm::all(glm::lessThan(glm::abs(a), glm::vec2(1e6f))) &&
              glm::all(glm::lessThan(glm::abs(b - a), glm::vec2(64.f)))))
            return;
        const glm::ivec2 lo(glm::floor((glm::min(a, b) - reach) * float(Rate)));
        const glm::ivec2 hi(glm::floor((glm::max(a, b) + reach) * float(Rate)));
        // 127 cm cap: keep in sync with TerrainTrackBumpPad's track pad in
        // engine/src/Rendergraph/terrain.cpp (the CPU cull must contain this).
        const float cm = std::min(std::abs(depth) * 100.f, 127.f);
        for (int pz = Cell(lo.y); pz <= Cell(hi.y); ++pz) {
            for (int px = Cell(lo.x); px <= Cell(hi.x); ++px) {
                auto& page = pages_[Key(px, pz)];
                const glm::ivec2 base(px * Page, pz * Page);
                auto first = glm::max(lo - base, glm::ivec2(0));
                auto last = glm::min(hi - base, glm::ivec2(Page - 1));
                bool changed = false;
                for (int z = first.y; z <= last.y; ++z) {
                    for (int x = first.x; x <= last.x; ++x) {
                        const auto cell = base + glm::ivec2(x, z);
                        const auto point = (glm::vec2(cell) + .5f) / float(Rate);
                        const float amount = pressure(point, cell);
                        if (amount == 0.f)
                            continue;
                        const int value = int(std::round(cm * amount));
                        if (!value)
                            continue;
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
    std::unordered_map<uint64_t, Tile> pages_, retired_;
    uint64_t clock_ = 0;
};

} // namespace tour

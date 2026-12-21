// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tour {

// Named R8 linear pressure masks. Resolve an id once per stroke, never
// look up names or sample source assets in the raster loop.
class StampPalette {
  public:
    struct Id {
        uint32_t owner = 0, slot = 0;
        explicit operator bool() const {
            return owner != 0;
        }
        bool operator==(const Id&) const = default;
    };
    StampPalette() = default;
    StampPalette(const StampPalette&) = delete;
    StampPalette& operator=(const StampPalette&) = delete;

    static constexpr uint32_t MaxSide = 1024, MaxEntries = 256, MaxBytes = 4 * 1024 * 1024;

    [[nodiscard]] Id Find(std::string_view name) const {
        const auto it = names_.find(name);
        return it == names_.end() ? Id{} : Id{owner_, it->second};
    }

    // Row pitch allows importing subrectangles of one image. The palette
    // owns the texels, so appending another entry keeps earlier views valid.
    [[nodiscard]] Id Add(std::string_view name,
                         uint32_t width,
                         uint32_t height,
                         std::span<const uint8_t> pixels,
                         size_t pitch = 0) {
        if (!pitch)
            pitch = width;
        if (name.empty() || Find(name) || !width || !height || width > MaxSide ||
            height > MaxSide || pitch < width || pixels.size() < width ||
            height - 1 > (pixels.size() - width) / pitch || maps_.size() >= MaxEntries ||
            width * height > MaxBytes - bytes_)
            return {};
        const auto slot = uint32_t(maps_.size());
        auto& map = maps_.emplace_back();
        map.width = width;
        map.height = height;
        map.data.resize(width * height);
        for (size_t y = 0; y < height; ++y)
            std::copy_n(pixels.data() + y * pitch, width, map.data.data() + y * width);
        bytes_ += width * height;
        names_.emplace(name, slot);
        return {owner_, slot};
    }

    size_t SizeBytes() const {
        return bytes_;
    }

    struct Mask {
        uint32_t width{}, height{};
        std::vector<uint8_t> data;
        // Coordinates span the first through last texel centres.
        float Sample(float u, float v) const {
            if (!(u >= 0 && u <= 1 && v >= 0 && v <= 1) || data.empty())
                return 0.f;
            const float x = u * (width - 1), y = v * (height - 1);
            const auto ix = uint32_t(x), iy = uint32_t(y);
            const auto jx = std::min(ix + 1, width - 1), jy = std::min(iy + 1, height - 1);
            const auto row = [&](uint32_t j) {
                const auto* p = data.data() + j * width;
                return float(p[ix]) + (x - ix) * (float(p[jx]) - float(p[ix]));
            };
            const float a = row(iy);
            return (a + (y - iy) * (row(jy) - a)) * (1.f / 255.f);
        }
    };
    const Mask* Resolve(Id id) const {
        return id.owner == owner_ && id.slot < maps_.size() ? &maps_[id.slot] : nullptr;
    }

  private:
    inline static std::atomic<uint32_t> nextOwner_{1};
    const uint32_t owner_ = nextOwner_.fetch_add(1, std::memory_order_relaxed);
    std::map<std::string, uint32_t, std::less<>> names_;
    std::deque<Mask> maps_;
    uint32_t bytes_ = 0;
};

} // namespace tour

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <glm/glm.hpp>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tour {
struct StampPaletteStorage;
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
    static constexpr uint32_t MaxSide = 1024, MaxEntries = 256, MaxWords = 1024 * 1024;
    [[nodiscard]] Id Find(std::string_view name) const {
        auto it = names_.find(name);
        return it == names_.end() ? Id{} : Id{owner_, it->second};
    }
    // Append-only. Rows start at the toe. Values encode linear pressure.
    // Passing a pitch lets several named entries share one source image.
    [[nodiscard]] Id Add(std::string_view name,
                         uint32_t width,
                         uint32_t height,
                         std::span<const uint8_t> pixels,
                         size_t pitch = 0) {
        if (!pitch)
            pitch = width;
        if (name.empty() || Find(name) || !width || !height || width > MaxSide ||
            height > MaxSide || pitch < width || pixels.size() < width ||
            height - 1 > (pixels.size() - width) / pitch || maps_.size() >= MaxEntries)
            return {};
        const auto first = uint32_t(atlas_.size());
        const auto words = (width * height + 3) / 4;
        if (first + words > MaxWords)
            return {};
        atlas_.resize(first + words);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t i = y * width + x;
                atlas_[first + i / 4] |= uint32_t(pixels[size_t(y) * pitch + x]) << ((i % 4) * 8);
            }
        const auto slot = uint32_t(maps_.size());
        maps_.push_back({{}, first * 4, width, height, 0});
        names_.emplace(name, slot);
        return {owner_, slot};
    }
    size_t SizeBytes() const {
        return atlas_.size() * sizeof(uint32_t);
    }

  private:
    friend class SurfaceCompression;
    friend class SurfaceCompressionGpu;
    friend struct StampPaletteStorage;
    friend class StampDecals;
    friend class StampDecalView;
    struct Map {
        glm::vec4 axes{};
        uint32_t first = 0, width = 0, height = 0, pad = 0;
    };
    static_assert(sizeof(Map) == 32 && offsetof(Map, first) == 16);
    inline static std::atomic<uint32_t> nextOwner_{1};
    const uint32_t owner_ = nextOwner_.fetch_add(1, std::memory_order_relaxed);
    std::map<std::string, uint32_t, std::less<>> names_;
    std::vector<uint32_t> atlas_;
    std::vector<Map> maps_;
    mutable std::weak_ptr<StampPaletteStorage> storage_;
};
} // namespace tour

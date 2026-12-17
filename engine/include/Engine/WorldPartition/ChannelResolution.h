// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace tour::worldchannels {
// A divisor applies to the number of cells per axis. The world footprint
// never changes. Grids with a shared end vertex add it after scaling.
enum class Resolution : uint8_t { Inherit = 0, Full = 1, Half = 2, Quarter = 4 };
constexpr bool ValidResolution(Resolution r) {
    return r == Resolution::Full || r == Resolution::Half || r == Resolution::Quarter;
}
constexpr uint32_t ScaleCells(uint32_t cells, Resolution r) {
    if (!ValidResolution(r))
        return 0;
    return cells / uint32_t(r) + (cells % uint32_t(r) != 0);
}

enum class Surface : uint8_t { Height, Ecotope, Density, Coverage, Navigation, Count };
// Tightly packed, linear UNORM texture payloads. Logical lanes are
// independent of physical swizzles. A three-lane group uses RG8 + R8
// instead of requiring a padded fourth byte or a Vulkan RGB8 sampler.
enum class TextureFormat : uint8_t { R8_UNorm, RG8_UNorm, RGBA8_UNorm, R16_UNorm };
struct TexturePlane {
    TextureFormat format{};
    uint32_t side = 0;
    size_t offset = 0;
    constexpr size_t Bytes() const {
        return size_t(side) * side *
               (format == TextureFormat::RGBA8_UNorm ? 4
                : format == TextureFormat::R8_UNorm  ? 1
                                                     : 2);
    }
};
struct MaskTextures {
    std::array<TexturePlane, 3> planes{};
    size_t count = 0;
    constexpr size_t Bytes() const {
        return count ? planes[count - 1].offset + planes[count - 1].Bytes() : 0;
    }
    constexpr void Add(TextureFormat format, uint32_t side) {
        const auto start = Bytes();
        planes[count++] = {format, side, start};
    }
};
struct ResolutionProfile {
    static constexpr std::array<std::string_view, size_t(Surface::Count)> names{
        "terrain.height",
        "surface.ecotope",
        "placement.density",
        "terrain.coverage",
        "navigation.walkable"};
    Resolution world = Resolution::Full;
    std::array<Resolution, names.size()> overrides{};
    constexpr bool operator==(const ResolutionProfile&) const = default;
    constexpr Resolution Get(Surface channel) const {
        const auto value = overrides[size_t(channel)];
        return value == Resolution::Inherit ? world : value;
    }
    constexpr bool Valid() const {
        if (!ValidResolution(world))
            return false;
        for (auto v : overrides)
            if (v != Resolution::Inherit && !ValidResolution(v))
                return false;
        return true;
    }
    constexpr uint32_t Cells(Surface channel, uint32_t full) const {
        return ScaleCells(full, Get(channel));
    }
    static constexpr std::string_view Label(Resolution r) {
        switch (r) {
        case Resolution::Full:
            return "full";
        case Resolution::Half:
            return "half";
        case Resolution::Quarter:
            return "quarter";
        default:
            return "inherit";
        }
    }
    constexpr TexturePlane HeightTexture(uint32_t full = 1024) const {
        return {TextureFormat::R16_UNorm, Cells(Surface::Height, full), 0};
    }
    constexpr MaskTextures Textures(uint32_t full = 256) const {
        MaskTextures result;
        const auto e = Cells(Surface::Ecotope, full);
        const auto d = Cells(Surface::Density, full);
        const auto a = Cells(Surface::Coverage, full);
        if (e == d && d == a)
            result.Add(TextureFormat::RGBA8_UNorm, e);
        else {
            result.Add(TextureFormat::RG8_UNorm, e);
            if (d == a)
                result.Add(TextureFormat::RG8_UNorm, d);
            else {
                result.Add(TextureFormat::R8_UNorm, d);
                result.Add(TextureFormat::R8_UNorm, a);
            }
        }
        return result;
    }
    constexpr size_t MaskBytes(uint32_t full = 256) const {
        return Textures(full).Bytes();
    }
    // Logical order at the render and placement boundary is
    // heath, density, wetland, coverage. Avoid building a layout per tap.
    constexpr std::array<size_t, 4> MaskOffsets(uint32_t x, uint32_t z, uint32_t full) const {
        if (Get(Surface::Ecotope) == Resolution::Full &&
            Get(Surface::Density) == Resolution::Full &&
            Get(Surface::Coverage) == Resolution::Full) {
            const size_t j = 4 * (size_t(z) * full + x);
            return {j, j + 1, j + 2, j + 3};
        }
        auto index = [&](Surface channel) {
            const auto div = uint32_t(Get(channel));
            return size_t(z / div) * Cells(channel, full) + x / div;
        };
        const size_t e = Cells(Surface::Ecotope, full), d = Cells(Surface::Density, full);
        const auto i = index(Surface::Ecotope);
        if (d == Cells(Surface::Coverage, full)) {
            if (d == e)
                return {4 * i, 4 * i + 1, 4 * i + 2, 4 * i + 3};
            const auto j = 2 * e * e + 2 * index(Surface::Density);
            return {2 * i, j, 2 * i + 1, j + 1};
        }
        return {2 * i,
                2 * e * e + index(Surface::Density),
                2 * i + 1,
                2 * e * e + d * d + index(Surface::Coverage)};
    }
};
} // namespace tour::worldchannels

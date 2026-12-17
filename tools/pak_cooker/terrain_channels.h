// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/WorldPartition/ChannelResolution.h>
#include <span>
#include <vector>

namespace terraincook {
// Source images remain full resolution. Quantize once, after averaging
// both bytes of the height together. The B/A height lanes are reserved.
inline std::vector<uint8_t> CookHeights(std::span<const uint8_t> rgba,
                                        uint32_t full,
                                        const tour::worldchannels::ResolutionProfile& profile) {
    using namespace tour::worldchannels;
    const unsigned step = unsigned(profile.Get(Surface::Height));
    if (!profile.Valid() || !full || full % step || rgba.size() != size_t(full) * full * 4)
        return {};
    if (step == 1)
        return {rgba.begin(), rgba.end()};
    const unsigned side = full / step;
    std::vector<uint8_t> out(size_t(side) * side * 4);
    for (unsigned z = 0; z < full; z += step)
        for (unsigned x = 0; x < full; x += step) {
            unsigned sum = 0;
            const size_t start = (size_t(z) * full + x) * 4;
            for (unsigned dz = 0; dz < step; ++dz)
                for (unsigned dx = 0; dx < step; ++dx) {
                    const size_t i = start + (dz * full + dx) * 4;
                    sum += (unsigned(rgba[i]) << 8) | rgba[i + 1];
                }
            const auto v = (sum + step * step / 2) / (step * step);
            const size_t j = (size_t(z / step) * side + x / step) * 4;
            out[j] = uint8_t(v >> 8);
            out[j + 1] = uint8_t(v);
            out[j + 2] = rgba[start + 2];
            out[j + 3] = rgba[start + 3];
        }
    return out;
}

// Shadow rasterization and tile bounds use the original RG convention.
// Drop B/A and order the two bytes for native R16_UNORM on publication.
inline void PackHeightTexture(std::vector<uint8_t>& bytes) {
    for (size_t i = 0; i < bytes.size() / 4; ++i) {
        const auto hi = bytes[i * 4];
        bytes[i * 2] = bytes[i * 4 + 1];
        bytes[i * 2 + 1] = hi;
    }
    bytes.resize(bytes.size() / 2);
}

inline std::vector<uint8_t> CookMasks(std::span<const uint8_t> rgba,
                                      uint32_t full,
                                      const tour::worldchannels::ResolutionProfile& profile) {
    using namespace tour::worldchannels;
    if (!profile.Valid() || !full || full % 4 || rgba.size() != size_t(full) * full * 4)
        return {};
    if (profile.MaskBytes(full) == rgba.size())
        return {rgba.begin(), rgba.end()};
    std::vector<uint8_t> out(profile.MaskBytes(full));
    constexpr Surface channels[]{
        Surface::Ecotope, Surface::Density, Surface::Ecotope, Surface::Coverage};
    for (unsigned c = 0; c < 4; ++c) {
        const auto step = unsigned(profile.Get(channels[c]));
        for (unsigned z = 0; z < full; z += step)
            for (unsigned x = 0; x < full; x += step) {
                unsigned sum = 0, least = 255;
                for (unsigned dz = 0; dz < step; ++dz)
                    for (unsigned dx = 0; dx < step; ++dx) {
                        auto v = unsigned(rgba[((z + dz) * full + x + dx) * 4 + c]);
                        sum += v;
                        least = std::min(v, least);
                    }
                // A hole or an excluded building site must stay excluded.
                const auto o = profile.MaskOffsets(x, z, full);
                auto value = (sum + step * step / 2) / (step * step);
                if (c == 3 || (c == 1 && !least))
                    value = least;
                // R and B are complementary ecotope weights. Avoid a one
                // byte overshoot from two independent rounding operations.
                if (c == 2 && step > 1)
                    value = std::min(value, 255u - out[o[0]]);
                out[o[c]] = uint8_t(value);
            }
    }
    return out;
}
} // namespace terraincook

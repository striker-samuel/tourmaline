// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/WorldPartition/CloudCoverChannel.h>

namespace tour::clouds {

// Generate one seamless tile at world load. R stores billows, GB store
// their slopes for relighting and A stores small-scale edge breakup.
inline constexpr uint32_t Side = 256;
inline std::vector<uint8_t> ShapeTile() {
    const auto at = [](uint32_t x, uint32_t y) { return (y % Side) * Side + x % Side; };
    const auto octave = [](float x, float y, uint32_t n) {
        const auto corner = [n](uint32_t i, uint32_t j) {
            uint32_t h = (i % n) * 0x8da6b343u ^ (j % n) * 0xd8163841u ^ n * 0xcb1ab31fu;
            h ^= h >> 16;
            h *= 0x7feb352du;
            h ^= h >> 15;
            return float(h & 65535u) / 65535.f - .5f;
        };
        const auto fade = [](float t) { return t * t * (3.f - 2.f * t); };
        const auto i = uint32_t(x), j = uint32_t(y);
        const float u = fade(x - float(i)), v = fade(y - float(j));
        return std::lerp(std::lerp(corner(i, j), corner(i + 1, j), u),
                         std::lerp(corner(i, j + 1), corner(i + 1, j + 1), u),
                         v);
    };
    std::vector<float> height(Side * Side);
    std::vector<uint8_t> tile(4 * Side * Side);
    const auto pack = [](float v) { return uint8_t(std::clamp(v, 0.f, 1.f) * 255.f + .5f); };
    for (uint32_t y = 0; y < Side; ++y) {
        for (uint32_t x = 0; x < Side; ++x) {
            const float u = float(x) / Side, v = float(y) / Side;
            const float warp = octave(u * 5, v * 5, 5) * .12f;
            const float s = u + warp + 1, t = v - warp + 1;
            const float h = .5f + .56f * octave(s * 5, t * 5, 5) +
                            .34f * octave(s * 11, t * 11, 11) + .23f * octave(s * 23, t * 23, 23);
            const float detail =
                .60f * octave(s * 43, t * 43, 43) + .42f * octave(u * 97, v * 97, 97);
            const auto i = at(x, y);
            height[i] = h + .09f * detail;
            tile[4 * i] = pack(h);
            tile[4 * i + 3] = pack(.5f + detail);
        }
    }
    for (uint32_t y = 0; y < Side; ++y) {
        for (uint32_t x = 0; x < Side; ++x) {
            const auto i = at(x, y);
            tile[4 * i + 1] = pack(.5f + 3.f * (height[at(x - 1, y)] - height[at(x + 1, y)]));
            tile[4 * i + 2] = pack(.5f + 3.f * (height[at(x, y - 1)] - height[at(x, y + 1)]));
        }
    }
    return tile;
}

inline CloudLayerParams Upload(smvk::ResourceManager& rm,
                               const worldchannels::CloudCoverChannel& channel,
                               smvk::Holder<smvk::TextureHandle>& coverage,
                               smvk::Holder<smvk::TextureHandle>& shape) {
    const auto& map = channel.Map();
    smvk::ImageCreateInfo ci{};
    ci.extent = {map.side, map.side, 1};
    ci.usage = smvk::ImageUsage::Sampled | smvk::ImageUsage::TransferDst;
    ci.format = smvk::Format::R8_UNorm;
    ci.name = "world/cloudCover";
    coverage = rm.CreateTexture(ci, map.coverage.data());
    ci.extent = {Side, Side, 1};
    ci.format = smvk::Format::RGBA8_UNorm;
    ci.name = "sky/cloudShape";
    shape = rm.CreateTexture(ci, ShapeTile().data());
    if (coverage.empty() || shape.empty())
        return {};
    // Map the first and last authored points to texel centres.
    const float step = 1.f / float(map.side);
    const float scale = (1.f - step) / float(channel.Descriptor().cellSizeMeters);
    smvk::SamplerCreateInfo sampler{};
    sampler.minFilter = sampler.magFilter = smvk::Filter::Linear;
    sampler.addressU = sampler.addressV = sampler.addressW = smvk::AddressMode::ClampToEdge;
    return {rm.GetTextureBindlessIndex(coverage),
            rm.GetTextureBindlessIndex(shape),
            scale,
            0.f,
            map.windX,
            map.windZ,
            map.lowerY,
            map.upperY,
            .5f * step - channel.OriginX() * scale,
            .5f * step - channel.OriginZ() * scale,
            rm.GetOrCreateSampler(sampler)};
}

} // namespace tour::clouds

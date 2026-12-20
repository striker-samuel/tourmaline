// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "CloudNoise.h"
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/WorldPartition/CloudCoverChannel.h>

namespace tour::clouds {

inline CloudLayerParams Upload(smvk::ResourceManager& rm,
                               const worldchannels::CloudCoverChannel& channel,
                               smvk::Holder<smvk::TextureHandle>& coverage,
                               smvk::Holder<smvk::TextureHandle>& shape) {
    const auto& map = channel.Map();
    std::vector<uint8_t> weather(2 * map.coverage.size());
    for (size_t i = 0; i < map.coverage.size(); ++i) {
        weather[2 * i] = map.coverage[i];
        weather[2 * i + 1] = map.convection.empty() ? worldchannels::CloudCover::DefaultConvection
                                                    : map.convection[i];
    }
    smvk::ImageCreateInfo ci{};
    ci.extent = {map.side, map.side, 1};
    ci.usage = smvk::ImageUsage::Sampled | smvk::ImageUsage::TransferDst;
    ci.format = smvk::Format::RG8_UNorm;
    ci.name = "world/cloudCover";
    coverage = rm.CreateTexture(ci, weather.data());
    ci.type = smvk::ImageType::Image3D;
    ci.extent = {Side, Side, Side};
    ci.format = smvk::Format::RGBA8_UNorm;
    ci.name = "sky/cloudDensity";
    shape = rm.CreateTexture(ci, ShapeVolume().data());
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

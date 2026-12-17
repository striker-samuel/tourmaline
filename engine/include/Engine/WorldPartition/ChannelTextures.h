// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/RHI/resource_manager.h>
#include <Engine/WorldPartition/ChannelResolution.h>
#include <span>

namespace tour::worldchannels {

// A sampled view for game/compute consumers of cooked mask pages. Build
// once per resident page. Keep the owner alive through the last flight.
// Terrain patch raster already fetches a packed word alongside height
// and does not need a second resident copy of these textures.
class ChannelTextures {
  public:
    enum class Lane : uint8_t { Heath, Density, Wetland, Coverage };
    struct Binding {
        smvk::TextureHandle texture{};
        uint32_t component = 0;
    };

    // Upload the cooker's subimages directly. Each logical channel maps
    // to the same image and component for every page of the world.
    bool UploadMasks(smvk::ResourceManager& rm,
                     const ResolutionProfile& profile,
                     std::span<const uint8_t> bytes,
                     uint32_t full = 256) {
        if (!profile.Valid() || !full || full % 4 || full > 16384)
            return false;
        const auto layout = profile.Textures(full);
        if (bytes.size() != layout.Bytes())
            return false;
        const auto offsets = profile.MaskOffsets(0, 0, full);
        ChannelTextures next;
        for (size_t i = 0; i < layout.count; ++i) {
            const auto& plane = layout.planes[i];
            smvk::ImageCreateInfo ci{};
            ci.extent = {plane.side, plane.side, 1};
            ci.name = "world/channels";
            ci.usage |= smvk::ImageUsage::TransferSrc;
            switch (plane.format) {
            case TextureFormat::R8_UNorm:
                ci.format = smvk::Format::R8_UNorm;
                break;
            case TextureFormat::RG8_UNorm:
                ci.format = smvk::Format::RG8_UNorm;
                break;
            case TextureFormat::RGBA8_UNorm:
                ci.format = smvk::Format::RGBA8_UNorm;
                break;
            default:
                return false;
            }
            auto& owner = next.owners_[i];
            owner = rm.CreateTexture(ci, bytes.data() + plane.offset);
            if (owner.empty())
                return false;
            for (size_t j = 0; j < offsets.size(); ++j)
                if (offsets[j] >= plane.offset && offsets[j] < plane.offset + plane.Bytes())
                    next.bindings_[j] = {owner, uint32_t(offsets[j] - plane.offset)};
        }
        *this = std::move(next);
        return true;
    }

    Binding Get(Lane lane) const {
        return bindings_[size_t(lane)];
    }

  private:
    std::array<smvk::Holder<smvk::TextureHandle>, 3> owners_{};
    std::array<Binding, 4> bindings_{};
};

} // namespace tour::worldchannels

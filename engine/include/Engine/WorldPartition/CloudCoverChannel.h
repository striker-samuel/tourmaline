// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/WorldChannels.h>

namespace tour::worldchannels {

// A single resident weather map. Each row runs west to east, starting at
// minimum world Z. The border continues out over the open sea. The wind
// translates cloud detail, leaving the authored climate in place.
struct CloudCover {
    float lowerY = 2400.f, upperY = 5400.f;
    float windX = 12.f, windZ = -4.f;
    uint32_t side = 0;
    std::vector<uint8_t> coverage;
    // Optional second lane. Low values favour stratus, high values favour
    // tall cumulus. Weather can deepen the profile in a storm.
    std::vector<uint8_t> convection;
    static constexpr uint8_t DefaultConvection = 175;

    bool Valid() const {
        return side >= 2 && side <= 256 && coverage.size() == size_t(side) * side &&
               (convection.empty() || convection.size() == coverage.size()) &&
               std::abs(lowerY) <= 1e6f && std::abs(upperY) <= 1e6f && upperY > lowerY &&
               std::abs(windX) <= 200.f && std::abs(windZ) <= 200.f;
    }
};

class CloudCoverChannel final : public IWorldChannel {
  public:
    static constexpr ChannelId Id = 0x434c4f5544434f56ull; // CLOUDCOV

    static bool Install(WorldChannels& registry, float x, float z, float size, CloudCover map) {
        if (!map.Valid() || !std::isfinite(x) || !std::isfinite(z) || !(size >= 1.f) ||
            !std::isfinite(size))
            return false;
        return registry.Register(std::unique_ptr<CloudCoverChannel>(
            new CloudCoverChannel(registry.World(), x, z, size, std::move(map))));
    }
    const ChannelDesc& Descriptor() const noexcept override {
        return desc_;
    }
    const CloudCover& Map() const noexcept {
        return map_;
    }
    float OriginX() const {
        return x_;
    }
    float OriginZ() const {
        return z_;
    }

    // Same bilinear interpolation as the GPU's linear clamp sampler.
    float Coverage(double x, double z) const {
        return Sample(map_.coverage, x, z);
    }
    float Convection(double x, double z) const {
        if (map_.convection.empty())
            return float(CloudCover::DefaultConvection) / 255.f;
        return Sample(map_.convection, x, z);
    }

  private:
    float Sample(const std::vector<uint8_t>& field, double x, double z) const {
        if (!std::isfinite(x) || !std::isfinite(z))
            return 0.f;
        const auto n = map_.side;
        const auto coord = [&](double delta) {
            return std::clamp(delta / desc_.cellSizeMeters, 0., 1.) * (n - 1);
        };
        const double u = coord(x - x_), v = coord(z - z_);
        const auto i = std::min(uint32_t(u), n - 2), j = std::min(uint32_t(v), n - 2);
        const auto row = [&](uint32_t r) {
            const auto* p = &field[r * n + i];
            return std::lerp(double(p[0]), double(p[1]), u - i);
        };
        return float(std::lerp(row(j), row(j + 1), v - j) / 255.);
    }

    CloudCoverChannel(WorldId world, float x, float z, float size, CloudCover map)
        : desc_{Id,
                world,
                "cloudCover",
                Domain::Surface2D,
                ValueKind::UInt8,
                worldpartition::StreamLayer::Environment,
                size,
                map.side,
                false},
          x_(x), z_(z), map_(std::move(map)) {}
    ChannelDesc desc_;
    float x_, z_;
    CloudCover map_;
};

} // namespace tour::worldchannels

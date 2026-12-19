// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/WorldChannels.h>
#include <glm/glm.hpp>

namespace tour::worldchannels {

// Direction is where air travels, measured from +X towards +Z. Convert to
// Cartesian velocity before filtering so calm and opposing flows are defined.
struct WindMap {
    struct Texel {
        int8_t x, z;
    };
    static_assert(sizeof(Texel) == 2);
    static constexpr float MaxSpeed = 32.f;
    uint32_t side = 0;
    float gust = 0.f;
    Resolution resolution = Resolution::Inherit;
    std::vector<Texel> velocity;

    static Texel Pack(glm::vec2 v) {
        if (!std::isfinite(v.x) || !std::isfinite(v.y))
            return {};
        const auto encode = [](float f) {
            return int8_t(std::round(std::clamp(f / MaxSpeed, -1.f, 1.f) * 127.f));
        };
        return {encode(v.x), encode(v.y)};
    }
    bool Add(float directionDegrees, float speed) {
        if (!std::isfinite(directionDegrees) || !(speed >= 0.f && speed <= MaxSpeed) || side < 2 ||
            side > 256 || velocity.size() >= size_t(side) * side)
            return false;
        const float angle = glm::radians(std::remainder(directionDegrees, 360.f));
        velocity.push_back(Pack({speed * std::cos(angle), speed * std::sin(angle)}));
        return true;
    }
    bool Valid() const {
        return side >= 2 && side <= 256 && velocity.size() == size_t(side) * side && gust >= 0.f &&
               gust <= 1.f && (resolution == Resolution::Inherit || ValidResolution(resolution));
    }
    // Normalized coordinates at the first and last sample, clamped outside.
    glm::vec2 Sample(float u, float v) const {
        if (!Valid() || !std::isfinite(u) || !std::isfinite(v))
            return glm::vec2(0.f);
        const float x = std::clamp(u, 0.f, 1.f) * float(side - 1);
        const float z = std::clamp(v, 0.f, 1.f) * float(side - 1);
        const auto i = std::min(uint32_t(x), side - 2), j = std::min(uint32_t(z), side - 2);
        const auto read = [](Texel p) {
            return glm::max(glm::vec2(p.x, p.z) * (1.f / 127.f), glm::vec2(-1.f));
        };
        const auto row = [&](uint32_t r) {
            const auto* p = &velocity[r * side + i];
            return glm::mix(read(p[0]), read(p[1]), x - float(i));
        };
        return MaxSpeed * glm::mix(row(j), row(j + 1), z - float(j));
    }
};

class WindChannel final : public IWorldChannel {
  public:
    static constexpr ChannelId Id = 0x57494e4456454354ull; // WINDVECT
    static bool Install(WorldChannels& registry, float x, float z, float size, WindMap map) {
        if (!map.Valid() || !std::isfinite(x) || !std::isfinite(z) || !(size >= 1.f) ||
            !std::isfinite(size))
            return false;
        auto desc = registry.SurfaceDescriptor({Id,
                                                registry.World(),
                                                "wind",
                                                Domain::Surface2D,
                                                ValueKind::Vector2,
                                                worldpartition::StreamLayer::Environment,
                                                size,
                                                map.side,
                                                false},
                                               map.resolution);
        const auto side = desc.samplesPerAxis;
        if (side < 2)
            return false;
        if (side != map.side) {
            std::vector<WindMap::Texel> reduced(size_t(side) * side);
            for (uint32_t j = 0; j < side; ++j)
                for (uint32_t i = 0; i < side; ++i)
                    reduced[j * side + i] = WindMap::Pack(
                        map.Sample(float(i) / float(side - 1), float(j) / float(side - 1)));
            map.velocity = std::move(reduced);
            map.side = side;
        }
        return registry.Register(
            std::unique_ptr<WindChannel>(new WindChannel(std::move(desc), {x, z}, std::move(map))));
    }

    const ChannelDesc& Descriptor() const noexcept override {
        return desc_;
    }
    const WindMap& Map() const noexcept {
        return map_;
    }
    glm::vec2 Origin() const noexcept {
        return origin_;
    }

    glm::vec2 Velocity(float x, float z) const {
        if (!std::isfinite(x) || !std::isfinite(z))
            return glm::vec2(0.f);
        const auto uv = (glm::vec2(x, z) - origin_) / float(desc_.cellSizeMeters);
        return map_.Sample(uv.x, uv.y);
    }
    // Coherent gusts travel with the flow. Keep the phases in sync with
    // world_wind.hlsli and avoid accumulating a per-texel time offset.
    glm::vec2 Velocity(float x, float z, float seconds) const {
        const auto v = Velocity(x, z);
        const float speed = glm::length(v);
        if (!map_.gust || speed < 1e-4f || !std::isfinite(seconds))
            return v;
        const auto d = v / speed;
        const float a = std::sin(.085f * x - std::copysign(1.7f, d.x) * seconds);
        const float b = std::sin(.11f * z - std::copysign(2.1f, d.y) * seconds);
        return v * (1.f + map_.gust * (d.x * d.x * a + d.y * d.y * b));
    }

  private:
    WindChannel(ChannelDesc desc, glm::vec2 origin, WindMap map)
        : desc_(std::move(desc)), origin_(origin), map_(std::move(map)) {}
    ChannelDesc desc_;
    glm::vec2 origin_;
    WindMap map_;
};
} // namespace tour::worldchannels

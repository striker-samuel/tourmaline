// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/WorldFields/StampPalette.h>
#include <Engine/WorldPartition/WorldChannels.h>
#include <cmath>

namespace tour {
enum class StampRelief : uint8_t { Normal, Parallax };

struct StampDecalStyle {
    StampRelief relief = StampRelief::Parallax;
    float reach = .03f; // projector half-depth in metres, independent of simulated depth
    float normalStrength = 1.f;
    float opacity = 1.f;
    float roughness = .85f;
    glm::vec3 tint{.68f}; // multiplier at full depth
};

// A bounded, world-owned list of visual imprints. No geometry, query grid,
// scene nodes or per-stamp texture objects. New marks replace the oldest.
class StampDecals final : public worldchannels::IWorldChannel {
  public:
    static constexpr worldchannels::ChannelId Id = 0x5354414d50444543ull;
    static constexpr uint32_t MaxCount = 256;
    static StampDecals* Create(worldchannels::WorldChannels& channels,
                               std::shared_ptr<const StampPalette> palette,
                               uint32_t capacity = 64) {
        if (!palette || !capacity || capacity > MaxCount)
            return nullptr;
        std::unique_ptr<StampDecals> layer(
            new StampDecals(channels.World(), std::move(palette), capacity));
        auto* result = layer.get();
        return channels.Register(std::move(layer)) ? result : nullptr;
    }
    const worldchannels::ChannelDesc& Descriptor() const noexcept override {
        return desc_;
    }
    uint32_t Count() const {
        return count_;
    }
    void Reset() {
        count_ = head_ = 0;
    }
    // Same mask, in-plane direction and size as SurfaceCompression::StampTexture.
    // A projector also needs the outward receiver normal, e.g. ContactEvent::normal.
    [[nodiscard]] bool Project(StampPalette::Id mask,
                               glm::vec3 centre,
                               glm::vec3 normal,
                               glm::vec3 forward,
                               glm::vec2 size,
                               float depth,
                               bool mirror = false,
                               StampDecalStyle style = {}) {
        const auto finite = [](glm::vec3 p) {
            return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        };
        if (mask.owner != palette_->owner_ || mask.slot >= palette_->maps_.size() ||
            !finite(centre) || !finite(normal) || !finite(forward) || !finite({size, depth}) ||
            !finite(style.tint) || !finite({style.reach, style.opacity, style.normalStrength}) ||
            !std::isfinite(style.roughness) || size.x < .0002f || size.y < .0002f ||
            size.x > 65536.f || size.y > 65536.f || depth <= 0 || depth > 65536.f ||
            style.reach < .0001f || style.reach > 65536.f || style.opacity <= 0 ||
            style.normalStrength < 0 || style.normalStrength > 64 ||
            glm::any(glm::lessThan(style.tint, glm::vec3(0))))
            return false;
        const float len = glm::length(normal);
        if (!std::isfinite(len) || len < 1.e-6f)
            return false;
        normal /= len;
        forward -= normal * glm::dot(normal, forward);
        const float mag = glm::length(forward);
        if (!std::isfinite(mag) || mag < 1.e-6f)
            return false;
        entries_[head_] = {mask.slot, centre, normal, forward / mag, size, depth, mirror, style};
        head_ = (head_ + 1) % uint32_t(entries_.size());
        count_ = std::min(count_ + 1, uint32_t(entries_.size()));
        return true;
    }
    struct Entry {
        uint32_t slot;
        glm::vec3 centre, normal, forward;
        glm::vec2 size;
        float depth;
        bool mirror;
        StampDecalStyle style;
    };
    template <class F> void ForEach(F&& visit) const {
        const uint32_t capacity = uint32_t(entries_.size());
        for (uint32_t i = 0; i < count_; ++i)
            visit(entries_[(head_ + capacity - count_ + i) % capacity]);
    }

  private:
    friend class StampDecalView;
    StampDecals(worldchannels::WorldId world,
                std::shared_ptr<const StampPalette> palette,
                uint32_t capacity)
        : desc_{Id,
                world,
                "surface.stamp_decals",
                worldchannels::Domain::SpatialObjects,
                worldchannels::ValueKind::Opaque,
                worldpartition::StreamLayer::Scene},
          palette_(std::move(palette)), entries_(capacity) {}
    worldchannels::ChannelDesc desc_;
    std::shared_ptr<const StampPalette> palette_;
    std::vector<Entry> entries_;
    uint32_t head_ = 0, count_ = 0;
};
} // namespace tour

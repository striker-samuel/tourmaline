// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/WorldChannels.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <glm/glm.hpp>
#include <limits>
#include <memory>
#include <span>

namespace tour {
struct SurfaceCompressionStorage;
class SurfaceCompressionGpu;

struct SurfaceCompressionDesc {
    glm::dvec3 origin{}; // minimum XZ and undeformed surface Y, metres
    float width = 8.0f;
    float maxDepth = 0.25f;
    uint32_t texels = 256;
    uint32_t material = UINT32_MAX; // world opaque StandardLit material
    worldchannels::Resolution resolution = worldchannels::Resolution::Inherit;
};

// One square local overlay per world. Enqueue on the game thread before
// rendering. The GPU owns the accumulated depths, never a CPU height mirror.
class SurfaceCompression final : public worldchannels::IWorldChannel {
  public:
    static constexpr worldchannels::ChannelId Id = 0x53555246434f4d50ull;
    static constexpr uint32_t MaxStamps = 64;
    static constexpr uint32_t MaxSide = 1024;
    struct Batch {
        uint64_t epoch = 0, first = 0;
        uint32_t count = 0;
        bool clear = false;
        [[nodiscard]] bool Dirty() const {
            return clear || count;
        }
    };

    static SurfaceCompression* Create(worldchannels::WorldChannels& channels,
                                      SurfaceCompressionDesc desc) {
        const auto scale = desc.resolution == worldchannels::Resolution::Inherit
                               ? channels.Resolutions().world
                               : desc.resolution;
        if (!worldchannels::ValidResolution(scale) || desc.texels > MaxSide ||
            !std::isfinite(desc.width) || desc.width < 0.01f || desc.width > 65536.f ||
            !std::isfinite(desc.maxDepth) || desc.maxDepth <= 0 || desc.maxDepth > desc.width ||
            desc.material == UINT32_MAX)
            return nullptr;
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(desc.origin[i]) || std::abs(desc.origin[i]) > 1.e9)
                return nullptr;
        desc.texels = worldchannels::ScaleCells(desc.texels, scale);
        desc.resolution = scale;
        if (desc.texels < 2)
            return nullptr;
        // Contacts use double precision until rebased. The current raster
        // shaders still add the offset to a float origin. Reject a patch if
        // even its half-cell border or maximum displacement could collapse.
        const auto ulp = [](float v) {
            return std::nextafter(v, std::numeric_limits<float>::infinity()) - v;
        };
        const float border = 0.5f * desc.width / desc.texels;
        for (const int axis : {0, 2}) {
            const auto v = desc.origin[axis];
            if (ulp(float(std::max(std::abs(v), std::abs(v + desc.width)))) > border)
                return nullptr;
        }
        if (desc.maxDepth < std::numeric_limits<float>::min() ||
            float(desc.origin.y) == float(desc.origin.y) - desc.maxDepth)
            return nullptr;
        std::unique_ptr<SurfaceCompression> channel(new SurfaceCompression(channels.World(), desc));
        auto* result = channel.get();
        return channels.Register(std::move(channel)) ? result : nullptr;
    }
    const worldchannels::ChannelDesc& Descriptor() const noexcept override {
        return channel_;
    }
    const SurfaceCompressionDesc& Surface() const noexcept {
        return desc_;
    }

    // One radial contact in world metres. Outside contacts are successful no-ops.
    // False means invalid input or a full queue. No accepted stamp is evicted.
    [[nodiscard]] bool Stamp(glm::dvec2 xz, float radius, float depth) {
        RetirePrefix();
        const auto p = xz - glm::dvec2(desc_.origin.x, desc_.origin.z);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(radius) ||
            radius < 1.e-6f || radius > 65536.f || !std::isfinite(depth) || depth < 0)
            return false;
        if (!depth || p.x <= -radius || p.y <= -radius || p.x >= double(desc_.width) + radius ||
            p.y >= double(desc_.width) + radius)
            return true;
        if (count_ == MaxStamps) {
            ++rejected_;
            return false;
        }
        stamps_[count_++] = {float(p.x), float(p.y), radius, std::min(depth, desc_.maxDepth)};
        return true;
    }
    // Heel centre and unitless travel direction in XZ. Sample a tapered
    // sole with a shallow medial arch. The whole contact is accepted or
    // rejected together, even near the end of the frame's stamp budget.
    [[nodiscard]] bool StampFootprint(glm::dvec2 heel,
                                      glm::dvec2 forward,
                                      bool left,
                                      float length = .28f,
                                      float depth = .04f) {
        RetirePrefix();
        const double magnitude = glm::length(forward);
        if (!std::isfinite(magnitude) || magnitude <= 0.0 || !std::isfinite(length) ||
            length < .001f || length > 65536.f || !std::isfinite(depth) || depth < 0)
            return false;
        forward /= magnitude;
        const auto outer = glm::dvec2(-forward.y, forward.x) * (left ? -1.0 : 1.0);
        // Offsets and contact radii measured in fractions of a shoe length.
        // Each row describes distance forward, outer bias, half-width, pressure.
        static constexpr float sole[][4] = {{0, 0, .15f, 1},
                                            {.10f, .01f, .16f, .95f},
                                            {.25f, .06f, .10f, .36f},
                                            {.34f, .05f, .11f, .5f},
                                            {.45f, .02f, .18f, .78f},
                                            {.56f, 0, .19f, .95f},
                                            {.66f, -.01f, .18f, .90f},
                                            {.73f, -.035f, .13f, .74f}};
        const auto before = count_;
        for (const auto& row : sole) {
            for (double offset : {-0.33, 0.33}) {
                const auto centre = heel + double(length) * (double(row[0]) * forward +
                                                             (row[1] + offset * row[2]) * outer);
                if (!Stamp(centre, row[2] * .74f * length, row[3] * depth)) {
                    count_ = before;
                    return false;
                }
            }
        }
        return true;
    }
    void Reset() noexcept {
        receipt_.reset();
        ++epoch_;
        count_ = 0;
    }
    uint64_t Rejected() const noexcept {
        return rejected_;
    }
    Batch Pending(uint64_t renderedEpoch) noexcept {
        RetirePrefix();
        return {epoch_, first_, count_, renderedEpoch != epoch_};
    }
    std::span<const glm::vec4> Contacts() const {
        return {stamps_.data(), count_};
    }
    // Consume only the frozen prefix, once its dispatch has been submitted.
    // Reset and post-cutoff contacts may already belong to a newer publication.
    void TrackSubmission(Batch batch, std::shared_ptr<const bool> receipt) {
        frozen_ = batch;
        receipt_ = std::move(receipt);
    }

  private:
    void RetirePrefix() noexcept {
        if (!receipt_ || !*receipt_)
            return;
        receipt_.reset();
        const auto batch = frozen_;
        if (batch.epoch != epoch_ || batch.first != first_ || batch.count > count_)
            return;
        for (uint32_t i = batch.count; i < count_; ++i)
            stamps_[i - batch.count] = stamps_[i];
        count_ -= batch.count;
        first_ += batch.count;
    }

  public:
    static float ReferenceDepth(glm::vec2 local, float prior, std::span<const glm::vec4> contacts) {
        for (const auto& stamp : contacts) {
            const glm::vec2 d = local - glm::vec2(stamp);
            prior = std::max(prior,
                             stamp.w * std::max(0.f, 1.f - glm::dot(d, d) / (stamp.z * stamp.z)));
        }
        return prior;
    }

  private:
    friend class SurfaceCompressionGpu;
    SurfaceCompression(worldchannels::WorldId world, SurfaceCompressionDesc desc)
        : channel_{Id,
                   world,
                   "surface.compression",
                   worldchannels::Domain::Surface2D,
                   worldchannels::ValueKind::Float32,
                   worldpartition::StreamLayer::Terrain,
                   desc.width,
                   desc.texels},
          desc_(desc) {}
    worldchannels::ChannelDesc channel_;
    SurfaceCompressionDesc desc_;
    uint64_t epoch_ = 1, first_ = 0, rejected_ = 0;
    uint32_t count_ = 0;
    std::array<glm::vec4, MaxStamps> stamps_{};
    std::weak_ptr<SurfaceCompressionStorage> resident_;
    Batch frozen_;
    std::shared_ptr<const bool> receipt_;
};
} // namespace tour

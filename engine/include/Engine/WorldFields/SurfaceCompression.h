// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldFields/StampPalette.h>
#include <Engine/WorldPartition/WorldChannels.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <limits>
#include <memory>
#include <span>

namespace tour {
struct SurfaceCompressionStorage;
class SurfaceCompressionGpu;
inline constexpr worldchannels::ChannelId DefaultCompressionId = 0x53555246434f4d50ull;
// Terrain fields store vertical displacement in world XZ. The terrain
// renderer supplies the geometry, material and visibility.
enum class SurfaceTessellation : uint8_t { Indexed, AdaptiveMesh, Terrain };

struct SurfaceCompressionDesc {
    glm::dvec3 origin{}; // world position of the local (0,0,0) corner, metres
    float width = 8.0f;
    float maxDepth = 0.25f;
    uint32_t texels = 256;
    uint32_t material = UINT32_MAX; // world opaque StandardLit material
    worldchannels::Resolution resolution = worldchannels::Resolution::Inherit;
    worldchannels::ChannelId id = DefaultCompressionId;
    glm::quat rotation{1, 0, 0, 0}; // local XZ plane, compression along local -Y
    std::shared_ptr<const StampPalette> palette;
    bool collision = false; // opt in to a synchronous collision grid
    // Tessellate only displaced regions at sample resolution. Falls back
    // to the full indexed grid on devices without mesh shader support.
    SurfaceTessellation tessellation = SurfaceTessellation::Indexed;
    float maxRise = 0.f; // Opt into loose material above the resting plane (metres).
};

// One local overlay per channel. Enqueue on the game thread before rendering.
class SurfaceCompression final : public worldchannels::IWorldChannel {
  public:
    static constexpr worldchannels::ChannelId Id = DefaultCompressionId;
    static constexpr uint32_t MaxStamps = 64;
    static constexpr uint32_t MaxSide = 1024;
    // Size is width by length in metres. Mirroring swaps left and right.
    // Negative depth deposits loose material when maxRise is enabled.
    // A cut always wins over a deposit, independent of submission order.
    [[nodiscard]] bool StampTexture(StampPalette::Id id,
                                    glm::dvec3 centre,
                                    glm::vec3 forward,
                                    glm::vec2 size,
                                    float depth,
                                    bool mirror = false) {
        const auto& pal = desc_.palette;
        if (!pal || id.owner != pal->owner_ || id.slot >= pal->maps_.size() ||
            (depth < 0 && !desc_.maxRise) || !std::isfinite(size.x) || !std::isfinite(size.y) ||
            size.x < 1.e-5f || size.y < 1.e-5f)
            return false;
        auto f = glm::inverse(desc_.rotation) * forward;
        auto axis = glm::vec2(f.x, f.z);
        const float len = glm::length(axis);
        if (!std::isfinite(len) || len < 1.e-6f)
            return false;
        axis /= len;
        auto map = pal->maps_[id.slot];
        map.axes = {glm::vec2(-axis.y, axis.x) * ((mirror ? -1.f : 1.f) / size.x), -axis / size.y};
        const auto p = Local(centre);
        RetirePrefix();
        return Enqueue({p.x, p.z}, .5f * glm::length(size), depth, map, true);
    }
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
            !std::isfinite(desc.maxRise) || desc.maxRise < 0 || desc.maxRise > desc.width ||
            (desc.material == UINT32_MAX && desc.tessellation != SurfaceTessellation::Terrain))
            return nullptr;
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(desc.origin[i]) || std::abs(desc.origin[i]) > 1.e9)
                return nullptr;
        const float q = glm::length(desc.rotation);
        if (!desc.id || !std::isfinite(q) || q < 1.e-6f)
            return nullptr;
        desc.rotation /= q;
        if (desc.tessellation == SurfaceTessellation::Terrain &&
            (desc.rotation != glm::quat(1, 0, 0, 0) || desc.collision))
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
        const auto basis = glm::mat3_cast(desc.rotation);
        const auto half = .5f * glm::vec3(desc.width, desc.maxDepth + desc.maxRise, desc.width);
        const auto center =
            desc.origin + glm::dvec3(basis * glm::vec3(half.x, desc.maxRise - half.y, half.z));
        const auto extents =
            glm::abs(basis[0]) * half.x + glm::abs(basis[1]) * half.y + glm::abs(basis[2]) * half.z;
        for (int axis = 0; axis < 3; ++axis) {
            if (ulp(float(std::abs(center[axis]) + extents[axis])) > border)
                return nullptr;
        }
        if (desc.maxDepth < std::numeric_limits<float>::min() ||
            glm::vec3(desc.origin) == glm::vec3(desc.origin) - basis[1] * desc.maxDepth)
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
    uint64_t Instance() const {
        return instance_;
    }

    glm::dvec3 Local(glm::dvec3 world) const {
        return glm::inverse(glm::dquat(desc_.rotation)) * (world - desc_.origin);
    }
    // One radial contact in world metres. Outside contacts are successful no-ops.
    // False means invalid input or a full queue. No accepted stamp is evicted.
    [[nodiscard]] bool StampAt(glm::dvec3 world, float radius, float depth) {
        auto p = Local(world);
        return StampLocal({p.x, p.z}, radius, depth);
    }
    [[nodiscard]] bool Stamp(glm::dvec2 xz, float radius, float depth) {
        return StampAt({xz.x, desc_.origin.y, xz.y}, radius, depth);
    }
    [[nodiscard]] bool StampLocal(glm::dvec2 p, float radius, float depth) {
        RetirePrefix();
        return Enqueue(p, radius, depth, {}, true);
    }

  private:
    using Map = StampPalette::Map;
    bool Enqueue(glm::dvec2 p, float radius, float depth, Map map, bool apply) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(radius) ||
            radius < 1.e-6f || radius > 65536.f || !std::isfinite(depth) ||
            (depth < 0 && !map.width))
            return false;
        if (!depth || p.x <= -radius || p.y <= -radius || p.x >= double(desc_.width) + radius ||
            p.y >= double(desc_.width) + radius)
            return true;
        if (count_ == MaxStamps) {
            ++rejected_;
            return false;
        }
        stampMaps_[count_] = map;
        stamps_[count_++] = {
            float(p.x), float(p.y), radius, std::clamp(depth, -desc_.maxRise, desc_.maxDepth)};
        if (!collision_.empty() && apply)
            ApplyContact(count_ - 1);
        return true;
    }

  public:
    // Heel centre and unitless travel direction in XZ. Sample a tapered
    // sole with a shallow medial arch. The whole contact is accepted or
    // rejected together, even near the end of the frame's stamp budget.
    [[nodiscard]] bool StampFootprint(glm::dvec2 heel,
                                      glm::dvec2 forward,
                                      bool left,
                                      float length = .28f,
                                      float depth = .04f) {
        return StampFootprintAt(
            {heel.x, desc_.origin.y, heel.y}, {forward.x, 0, forward.y}, left, length, depth);
    }
    [[nodiscard]] bool StampFootprintAt(glm::dvec3 world,
                                        glm::dvec3 heading,
                                        bool left,
                                        float length = .28f,
                                        float depth = .04f) {
        const auto p = Local(world);
        const auto f = glm::inverse(glm::dquat(desc_.rotation)) * heading;
        const glm::dvec2 heel(p.x, p.z);
        glm::dvec2 forward(f.x, f.z);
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
                if (!Enqueue(centre, row[2] * .74f * length, row[3] * depth, {}, false)) {
                    count_ = before;
                    return false;
                }
            }
        }
        if (!collision_.empty())
            for (auto i = before; i < count_; ++i)
                ApplyContact(i);
        return true;
    }
    glm::vec3 LocalVertex(uint32_t x, uint32_t z) const {
        const auto n = desc_.texels;
        const bool rim = x == 0 || z == 0 || x > n || z > n;
        float d = rim || collision_.empty() ? 0 : collision_[(z - 1) * n + x - 1];
        const float step = desc_.width / n;
        return {std::clamp(x - .5f, 0.f, float(n)) * step,
                -d,
                std::clamp(z - .5f, 0.f, float(n)) * step};
    }
    void Reset() noexcept {
        std::fill(collision_.begin(), collision_.end(), 0.f);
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
        for (uint32_t i = batch.count; i < count_; ++i) {
            stamps_[i - batch.count] = stamps_[i];
            stampMaps_[i - batch.count] = stampMaps_[i];
        }
        count_ -= batch.count;
        first_ += batch.count;
    }

  public:
    static float ReferenceDepth(glm::vec2 local, float prior, std::span<const glm::vec4> contacts) {
        for (const auto& stamp : contacts) {
            const glm::vec2 d = local - glm::vec2(stamp);
            prior =
                Combine(prior, stamp.w * std::max(0.f, 1.f - glm::dot(d, d) / (stamp.z * stamp.z)));
        }
        return prior;
    }

  private:
    friend class SurfaceCompressionGpu;
    // Keep in sync with surface_compress.cs.hlsl. Zero is neutral, including
    // samples outside a stamp's footprint and holes in a pressure mask.
    static float Combine(float prior, float contact) {
        return prior > 0.f || contact > 0.f ? std::max(prior, contact) : std::min(prior, contact);
    }
    SurfaceCompression(worldchannels::WorldId world, SurfaceCompressionDesc desc)
        : channel_{desc.id,
                   world,
                   desc.id == Id ? "surface.compression"
                                 : "surface.compression." + std::to_string(desc.id),
                   worldchannels::Domain::Surface2D,
                   worldchannels::ValueKind::Float32,
                   worldpartition::StreamLayer::Terrain,
                   desc.width,
                   desc.texels},
          desc_(desc), collision_(desc.collision ? size_t(desc.texels) * desc.texels : 0) {}
    float Pressure(const Map& map, glm::vec2 delta) const {
        auto uv = glm::vec2(glm::dot(delta, glm::vec2(map.axes)),
                            glm::dot(delta, glm::vec2(map.axes.z, map.axes.w))) +
                  .5f;
        if (uv.x < 0 || uv.y < 0 || uv.x > 1 || uv.y > 1)
            return 0;
        const auto xy = uv * glm::vec2(map.width - 1, map.height - 1);
        const auto t = glm::fract(xy);
        auto fetch = [&](uint32_t x, uint32_t y) {
            const auto i =
                map.first + std::min(y, map.height - 1) * map.width + std::min(x, map.width - 1);
            return float((desc_.palette->atlas_[i / 4] >> ((i % 4) * 8)) & 255u) * (1.f / 255.f);
        };
        auto x = uint32_t(xy.x), y = uint32_t(xy.y);
        return glm::mix(glm::mix(fetch(x, y), fetch(x + 1, y), t.x),
                        glm::mix(fetch(x, y + 1), fetch(x + 1, y + 1), t.x),
                        t.y);
    }
    void ApplyContact(uint32_t index) {
        const auto& s = stamps_[index];
        const auto& map = stampMaps_[index];
        // Only touch cells in the contact's clipped AABB. No GPU readback.
        const int n = int(desc_.texels);
        const float step = desc_.width / n;
        auto bound = [&](float x) { return int(std::clamp(x / step, 0.f, float(n))); };
        const int x0 = bound(s.x - s.z), z0 = bound(s.y - s.z);
        const int x1 = std::min(n, bound(s.x + s.z) + 1), z1 = std::min(n, bound(s.y + s.z) + 1);
        for (int z = z0; z < z1; ++z)
            for (int x = x0; x < x1; ++x) {
                auto& depth = collision_[z * n + x];
                const glm::vec2 p((x + .5f) * step, (z + .5f) * step);
                depth = map.width ? Combine(depth, s.w * Pressure(map, p - glm::vec2(s)))
                                  : ReferenceDepth(p, depth, {&s, 1});
            }
    }
    inline static std::atomic<uint64_t> nextInstance_{1};
    const uint64_t instance_ = nextInstance_.fetch_add(1, std::memory_order_relaxed);
    std::vector<float> collision_;
    std::array<Map, MaxStamps> stampMaps_{};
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

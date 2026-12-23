// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tour {

// Auto extends the ocean only when the entire terrain perimeter is submerged.
enum class WaterPlane { Auto, Lake, Ocean };

struct RiverPoint {
    float x, y, z, width; // centre of the water surface and full width in metres
};

// Two shared cross sections per quad. Nearby rapids subdivide the same
// two triangles as distant water. The logical rows keep the authored values.
struct RiverSection {
    float x, y, z, distance;
    float acrossX, acrossZ, grade;
};
struct RiverSegment {
    RiverSection start;
    float speed;
    RiverSection end;
    float foam;
};
static_assert(sizeof(RiverSegment) == 64 && offsetof(RiverSegment, end) == 32 &&
              offsetof(RiverSection, acrossX) == 16 && offsetof(RiverSegment, speed) == 28 &&
              offsetof(RiverSegment, foam) == 60);

// Same 64-byte upload as RiverSegment. At the final word, the high
// bit marks a runout with two 6-bit UNORM weights for the shared sections.
// This leaves all exponent bits and 11 fraction bits for foam in those
// rows. Every other row keeps the exact nonnegative foam multiplier.
// Leave speed at full precision because it drives wave phase over time.
struct RiverSegmentGpu {
    RiverSection start;
    float speed;
    RiverSection end;
    uint32_t foamAndInlet;
};
static_assert(sizeof(RiverSegmentGpu) == sizeof(RiverSegment) &&
              offsetof(RiverSegmentGpu, end) == 32 && offsetof(RiverSegmentGpu, speed) == 28 &&
              offsetof(RiverSegmentGpu, foamAndInlet) == 60);

class WaterSettings {
  public:
    WaterPlane plane = WaterPlane::Auto;
    bool riversEnabled = true;

    [[nodiscard]] std::span<const RiverSegment> Rivers() const noexcept {
        return segments_;
    }
    [[nodiscard]] std::span<const RiverSegmentGpu> RiverUploads() const noexcept {
        return uploads_;
    }
    void ClearRivers() {
        segments_.clear();
        uploads_.clear();
    }
    void SetRiversFrom(const WaterSettings& source) {
        segments_ = source.segments_;
        uploads_ = source.uploads_;
    }

    // Points run downstream. A shared miter keeps bends watertight.
    // Reject invalid chains before publishing any portion of the river.
    [[nodiscard]] bool AddRiver(std::span<const RiverPoint> points,
                                float speed = 2.5f,
                                float foam = 1.f) {
        if (points.size() < 2 || points.size() - 1 > MaxSegments - segments_.size() ||
            !std::isfinite(speed) || speed < 0 || !std::isfinite(foam) || foam < 0)
            return false;
        for (const auto& p : points)
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
                !std::isfinite(p.width) || p.width <= 0)
                return false;
        std::vector<RiverSection> sections;
        sections.reserve(points.size());
        float nx = 0, nz = 0, distance = 0;
        for (size_t i = 0; i < points.size(); ++i) {
            const auto& p = points[i];
            float nextX = nx, nextZ = nz, length = 0;
            if (i + 1 < points.size()) {
                const float dx = points[i + 1].x - p.x, dz = points[i + 1].z - p.z;
                length = std::hypot(dx, dz);
                if (!(length > 0.001f) || !std::isfinite(distance + length))
                    return false;
                nextX = -dz / length;
                nextZ = dx / length;
            }
            if (!i) {
                nx = nextX;
                nz = nextZ;
            }
            const float denom = 1.f + nx * nextX + nz * nextZ;
            if (denom < 0.5f) // tighter than a 120 degree bend, add intermediate points
                return false;
            const float scale = (0.5f * p.width) / denom;
            sections.push_back(
                {p.x, p.y, p.z, distance, (nx + nextX) * scale, (nz + nextZ) * scale, 0});
            nx = nextX;
            nz = nextZ;
            distance += length;
        }
        // A shared grade keeps normals and aeration continuous through bends.
        for (size_t i = 0; i < sections.size(); ++i) {
            const auto& a = sections[i > 0 ? i - 1 : i];
            const auto& b = sections[std::min(i + 1, sections.size() - 1)];
            sections[i].grade = (a.y - b.y) / (b.distance - a.distance);
            if (!std::isfinite(sections[i].grade))
                return false;
        }
        // A broadening runout can carry entrained bubbles into a pool.
        // Look back roughly 20 seconds of flow by arc length. Walk the
        // samples once per river, independent of the spacing at a bend.
        const float reach = 20.f * std::min(speed, 5.f);
        size_t upstream = 0;
        auto air = [&](size_t i) -> uint32_t {
            const auto& here = sections[i];
            if (reach <= .001f || foam <= 0.f || here.grade <= 0.f)
                return 0;
            const float target = std::max(0.f, here.distance - reach);
            while (upstream + 1 < i && sections[upstream + 1].distance < target)
                ++upstream;
            const auto& a = sections[upstream];
            const auto& b = sections[upstream + 1];
            const float t = (target - a.distance) / std::max(.001f, b.distance - a.distance);
            const float prior = std::lerp(a.grade, b.grade, t);
            const float width = std::lerp(points[upstream].width, points[upstream + 1].width, t);
            const float widening = .5f * (points[i].width - width) / reach;
            const auto ramp = [](float lo, float hi, float value) {
                const float f = std::clamp((value - lo) / (hi - lo), 0.f, 1.f);
                return f * f * (3.f - 2.f * f);
            };
            const float weight = ramp(.020f, .118f, widening) * ramp(.105f, .205f, prior) *
                                 ramp(.035f, .106f, prior - here.grade);
            return uint32_t(weight * 63.f + .5f);
        };
        uint32_t last = 0;
        const uint32_t foamBits = std::bit_cast<uint32_t>(foam) & 0x7fffffffu;
        for (size_t i = 1; i < sections.size(); ++i) {
            const uint32_t next = air(i);
            segments_.push_back({sections[i - 1], speed, sections[i], foam});
            const uint32_t weights = (next << 6) | last;
            const uint32_t packed =
                weights ? (0x80000000u | (foamBits & 0x7ffff000u) | weights) : foamBits;
            uploads_.push_back({sections[i - 1], speed, sections[i], packed});
            last = next;
        }
        return true;
    }

  private:
    static constexpr size_t MaxSegments = 65536; // RiverSegments in terrain_river.hlsli
    std::vector<RiverSegment> segments_;
    std::vector<RiverSegmentGpu> uploads_;
};

} // namespace tour

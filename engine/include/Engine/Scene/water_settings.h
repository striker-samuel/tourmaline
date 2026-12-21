// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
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

// Two shared cross sections per quad. The vertex shader expands each
// segment into two triangles. Mirrored by RiverSegment in terrain_push.hlsli.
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

class WaterSettings {
  public:
    WaterPlane plane = WaterPlane::Auto;
    bool riversEnabled = true;

    [[nodiscard]] std::span<const RiverSegment> Rivers() const noexcept {
        return segments_;
    }
    void ClearRivers() {
        segments_.clear();
    }
    void SetRiversFrom(const WaterSettings& source) {
        segments_ = source.segments_;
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
        for (size_t i = 1; i < sections.size(); ++i)
            segments_.push_back({sections[i - 1], speed, sections[i], foam});
        return true;
    }

  private:
    static constexpr size_t MaxSegments = 65536; // RiverSegments in terrain_push.hlsli
    std::vector<RiverSegment> segments_;
};

} // namespace tour

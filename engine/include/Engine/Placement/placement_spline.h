// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Asset/spline.h>
#include <Engine/Placement/placement_domain.h>
#include <bit>
#include <span>

namespace tour {

// Heightfield scatter along a world-space path. The path supplies XZ, the
// terrain supplies height and normal. Signed offsets can vary by knot.
struct SplineScatter {
    float spread = 0; // random lateral deviation, in metres
    float lift = 0;   // vertical offset from terrain
    float jitter = 1; // 0 = equally spaced, 1 = whole arc interval
    // Optional raster density field. Zero keeps precise arc-only placement.
    float band = 0;
    bool area = false; // sample the whole tile, gated by the field
    bool bothSides = false;
    bool align = false; // align local +X to the path instead of random yaw
};

class PlacementSpline {
  public:
    // Sample a Catmull-Rom path once per edit. A subdivision count of one
    // preserves a previously tessellated path exactly, including its bends.
    bool Build(const SplineAsset& path,
               std::span<const float> offsets = {},
               SplineScatter settings = {},
               unsigned subdivisions = 8) {
        std::string err;
        if (!ValidSpline(path, err) || !subdivisions ||
            (!offsets.empty() && offsets.size() != path.points.size()) ||
            !std::isfinite(settings.lift) || !std::isfinite(settings.spread) ||
            settings.spread < 0 || !(settings.jitter >= 0 && settings.jitter <= 1))
            return false;
        const size_t spans = path.points.size() - (path.closed ? 0 : 1);
        if (subdivisions > 65533 / spans || !std::isfinite(settings.band) || settings.band < 0 ||
            (settings.area && (!settings.band || settings.align)) ||
            (settings.band && spans * subdivisions > 1024))
            return false;
        const size_t count = spans * subdivisions;
        PlacementSpline built;
        built.data_.reserve(count + 2);
        built.data_.emplace_back(settings.spread, settings.lift, settings.jitter, settings.band);
        built.settings_ = settings;
        float distance = 0;
        for (size_t i = 0; i <= count; ++i) {
            const size_t k = i / subdivisions;
            const auto v = i % subdivisions == 0
                               ? path.points[k % path.points.size()]
                               : SampleSpline(path, float(i) / float(count)).position;
            const float offset = offsets.empty()
                                     ? 0.f
                                     : std::lerp(offsets[k % offsets.size()],
                                                 offsets[(k + 1) % offsets.size()],
                                                 float(i % subdivisions) / float(subdivisions));
            const glm::vec2 p(v.x, v.z);
            if (i) {
                const float length = glm::length(p - glm::vec2(built.data_.back()));
                if (!(length > 0.0001f) || !(distance + length > distance))
                    return false;
                distance += length;
            }
            const float radius = std::abs(offset) + std::max(settings.spread, settings.band);
            if (!std::isfinite(distance) || !std::isfinite(radius))
                return false;
            built.lo_ = i ? glm::min(built.lo_, p - radius) : p - radius;
            built.hi_ = i ? glm::max(built.hi_, p + radius) : p + radius;
            built.data_.emplace_back(p, offset, distance);
        }
        built.hash_ = 14695981039346656037ull;
        for (auto v : built.data_)
            for (int j = 0; j < 4; ++j)
                built.hash_ = (built.hash_ ^ std::bit_cast<uint32_t>(v[j])) * 1099511628211ull;
        built.hash_ ^= uint64_t(settings.bothSides) | (uint64_t(settings.align) << 1) |
                       (uint64_t(settings.area) << 2);
        *this = std::move(built);
        return true;
    }

    bool valid() const {
        return data_.size() >= 3;
    }
    const SplineScatter& settings() const {
        return settings_;
    }
    uint64_t hash() const {
        return hash_;
    }
    std::span<const glm::vec4> packed() const {
        return data_;
    }
    bool overlaps(glm::vec2 lo, glm::vec2 hi) const {
        return valid() && lo.x <= hi_.x && lo.y <= hi_.y && hi.x > lo_.x && hi.y > lo_.y;
    }

    // CPU oracle for the compute-rasterized tile. Sample the identical
    // texel centre so placement remains reproducible across the two paths.
    static constexpr uint32_t Resolution = 256;
    float coverage(const HeightfieldDomain& hf, glm::vec2 p) const {
        if (!settings_.band)
            return 1.f;
        const glm::vec2 span = hf.extentMax - hf.extentMin;
        const auto xy = glm::clamp(glm::floor((p - hf.extentMin) / span * float(Resolution)),
                                   glm::vec2(0),
                                   glm::vec2(Resolution - 1));
        p = hf.extentMin + ((xy + 0.5f) / float(Resolution)) * span;
        float best = settings_.band;
        for (size_t i = 2; i < data_.size(); ++i) {
            const auto a = data_[i - 1], b = data_[i];
            const glm::vec2 v = glm::vec2(b - a);
            const auto r = p - glm::vec2(a);
            const float t = std::clamp(glm::dot(r, v) / glm::dot(v, v), 0.f, 1.f);
            const float offset = a.z + t * (b.z - a.z);
            const auto n = glm::vec2(-v.y, v.x) * (offset / glm::length(v));
            const auto q = r - t * v;
            best = std::min(best, glm::length(q - n));
            if (settings_.bothSides)
                best = std::min(best, glm::length(q + n));
        }
        return 1.f - glm::smoothstep(0.5f, 1.f, best / settings_.band);
    }

    // Use the same position RNG in every overlapping tile. Only the half-open
    // owner performs the field evaluation, transforms and instance append.
    bool sample(const HeightfieldDomain& hf,
                Random02 random,
                uint32_t i,
                uint32_t count,
                DomainSample& out,
                float& yaw) const {
        if (!hf.field || !valid() || i >= count)
            return false;
        const float u =
            (float(i) + 0.5f + (random.x - 0.5f) * settings_.jitter) * (1.f / float(count));
        const float d = u * data_.back().w;
        size_t a = 1, b = data_.size() - 1;
        while (a + 1 < b) {
            const size_t mid = (a + b) / 2;
            if (data_[mid].w <= d)
                a = mid;
            else
                b = mid;
        }
        const auto start = data_[a], delta = data_[b] - start;
        const float invLength = 1.f / delta.w;
        const auto centre = start + delta * ((d - start.w) * invLength);
        const float side = settings_.bothSides && (i & 1u) ? -1.f : 1.f;
        const float lateral = side * centre.z + (2 * random.y - 1) * settings_.spread;
        const glm::vec2 p =
            glm::vec2(centre) + glm::vec2(-delta.y, delta.x) * (lateral * invLength);
        if (p.x < hf.extentMin.x || p.y < hf.extentMin.y || p.x >= hf.extentMax.x ||
            p.y >= hf.extentMax.y)
            return false;
        out.p = {p.x, hf.field->sampleHeight(p.x, p.y) + settings_.lift, p.y};
        out.n = hf.field->sampleNormal(p.x, p.y);
        out.uv = {u, lateral};
        out.primitiveId = uint32_t(a - 1);
        if (settings_.align)
            yaw = std::atan2(delta.y, delta.x);
        return true;
    }

  private:
    std::vector<glm::vec4> data_; // settings header + (x, z, offset, distance)
    SplineScatter settings_;
    glm::vec2 lo_{}, hi_{};
    uint64_t hash_ = 0;
};

} // namespace tour

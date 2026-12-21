// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "MountainDescent.h"
#include <Engine/Scene/terrain_tracks.h>
#include <array>
#include <random>
#include <string>

namespace app::bistro {

// Bake the demo's small pressure textures once. Width follows contact
// geometry, while the length of the repeating pattern stays in metres.
class SnowTrackStamps {
  public:
    struct Stroke {
        float distance = 0.f, nextBank = 0.f;
        unsigned index = 0;
    };

    SnowTrackStamps() {
        constexpr unsigned n = 64;
        std::minstd_rand rng(73538);
        const auto unit = [&] { return float(rng()) / float(rng.max()); };

        // Small elongated areas of incompletely packed powder. Wrap in
        // travel only and duplicate the seam row for linear interpolation.
        std::array<float, n * n> loose{};
        for (unsigned patch = 0; patch < 83; ++patch) {
            const float cx = (n - 1) * unit(), cy = (n - 1) * unit();
            const float rx = 1.4f + 4.f * unit(), ry = 2.f + 10.f * unit();
            const float gain = .04f + .12f * unit();
            for (unsigned y = 0; y < n; ++y) {
                const float d = std::abs(y - cy);
                const float dy = std::min(d, n - 1.f - d) / ry;
                for (unsigned x = 0; x < n; ++x) {
                    const float dx = (x - cx) / rx;
                    const float w = std::max(0.f, 1.f - dx * dx - dy * dy);
                    auto& texel = loose[y * n + x];
                    texel = std::max(texel, gain * w * w);
                }
            }
        }
        std::array<uint8_t, n * n> ball{}, roller{}, pill{};
        for (unsigned k = 0; k < n * n; ++k) {
            const float r = std::abs(2.f * float(k % n) / (n - 1) - 1.f);
            const float load = 255.f * (1.f - loose[k] * glm::smoothstep(.06f, .46f, r));
            ball[k] = uint8_t(load * (1.f - glm::smoothstep(.05f, 1.f, r)));
            roller[k] = uint8_t(load * (1.f - glm::smoothstep(.74f, 1.f, r)));
            pill[k] = uint8_t(load * (1.f - glm::smoothstep(.42f, 1.f, r)));
        }
        groove_ = masks_.Add("groove", n, n, ball);
        roller_ = masks_.Add("roller", n, n, roller);
        pill_ = masks_.Add("pill", n, n, pill);

        for (size_t i = 0; i < banks_.size(); ++i) {
            std::array<uint8_t, 32 * 32> mask{};
            for (int lobe = 0; lobe < 13; ++lobe) {
                const float angle = 6.2831853f * unit(), r = lobe ? 11 * unit() : 0;
                const float cx = 15.5f + std::cos(angle) * r, cy = 15.5f + std::sin(angle) * r;
                const float radius = lobe ? 2 + 4 * unit() : 8;
                const float height = lobe ? .32f + .68f * unit() : 1;
                for (int y = 1; y < 31; ++y)
                    for (int x = 1; x < 31; ++x) {
                        const float dx = x - cx, dy = y - cy;
                        const float w = std::max(0.f, 1 - (dx * dx + dy * dy) / (radius * radius));
                        auto& pixel = mask[y * 32 + x];
                        pixel = std::max(pixel, uint8_t(255 * height * w));
                    }
            }
            banks_[i] = masks_.Add("clump" + std::to_string(i), 32, 32, mask);
        }
    }

    void Sweep(tour::TerrainTracks& tracks,
               Stroke& stroke,
               size_t body,
               MountainDescent::Shape shape,
               glm::vec2 a,
               glm::vec2 b,
               float radius,
               float depth) const {
        using Shape = MountainDescent::Shape;
        const auto id = shape == Shape::Cylinder  ? roller_
                        : shape == Shape::Capsule ? pill_
                                                  : groove_;
        tracks.StampSweep(masks_, id, a, b, radius, depth, stroke.distance, 8.f);
        const float length = glm::distance(a, b);
        if (!(length > 0.f && length < 64.f))
            return;

        // Vary spacing along the actual path. Emit all crossed marks on a
        // long step, and none while stationary or between airborne contacts.
        const auto along = (b - a) / length;
        const glm::vec2 across(-along.y, along.x);
        const float width = std::clamp(radius, .35f, 1.65f);
        const float end = stroke.distance + length;
        while (stroke.nextBank < end) {
            std::minstd_rand rng(13241u + 9187u * stroke.index + 76157u * unsigned(body));
            const auto unit = [&] { return float(rng()) / float(rng.max()); };
            const float side = ((stroke.index + body) & 1) ? 1.f : -1.f;
            const auto center = a + along * (stroke.nextBank - stroke.distance) +
                                side * across * (radius + width * (.12f + .38f * unit()));
            const auto heading = along + across * (unit() - .5f);
            const float w = width * (1.05f + 1.12f * unit());
            const float h = width * (1.35f + 1.6f * unit());
            const float rise = std::min(.55f, depth * (.33f + .44f * unit()));
            tracks.StampTexture(
                masks_, banks_[rng() % banks_.size()], center, heading, {w, h}, -rise);
            stroke.nextBank += width * (.38f + .64f * unit());
            ++stroke.index;
        }
        stroke.distance = end;
    }

  private:
    tour::StampPalette masks_;
    tour::StampPalette::Id groove_, roller_, pill_;
    std::array<tour::StampPalette::Id, 8> banks_{};
};

} // namespace app::bistro

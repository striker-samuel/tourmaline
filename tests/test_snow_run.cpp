// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "../app/src/SnowRun.h"
#include <cassert>
#include <cstdio>
#include <limits>

int main() {
    using app::bistro::SnowRun;
    const tour::SurfaceBumps bumps{18};
    assert(bumps.At({0, std::numeric_limits<float>::quiet_NaN()}).height == 0);
    assert(bumps.At({1.e20f, 0}).slope == glm::vec2(0));
    // The returned gradient must describe the same height as the visible drift.
    for (int i = -19; i <= 19; ++i) {
        const glm::vec2 p(.41f * i, .73f * i);
        const auto sample = bumps.At(p);
        assert(sample.height >= 0 && sample.height <= .18f);
        for (int axis = 0; axis < 2; ++axis) {
            glm::vec2 delta(0);
            delta[axis] = .002f;
            const float gradient =
                (bumps.At(p + delta).height - bumps.At(p - delta).height) / .004f;
            assert(std::abs(gradient - sample.slope[axis]) < .001f);
        }
    }
    for (unsigned cm = 0; cm <= 22; ++cm) {
        tour::SurfaceBumps surface{uint8_t(cm)};
        std::array<SnowRun, 3> rolls{};
        float drift = 0, air = 0;
        for (size_t i = 0; i < rolls.size(); ++i)
            rolls[i].Reset(SnowRun::Balls[i], surface);
        for (unsigned tick = 0; tick < SnowRun::LoopTicks; ++tick) {
            for (size_t i = 0; i < rolls.size(); ++i) {
                auto& roll = rolls[i];
                const auto& ball = SnowRun::Balls[i];
                const auto before = roll.bottom;
                roll.Advance(ball, surface, tick);
                const auto p = roll.bottom;
                drift = std::max(drift, std::abs(p.x - ball.lane));
                const float gap = p.y - surface.At({p.x, p.z}).height;
                assert(gap >= -1.e-6f);
                air = std::max(air, gap);
                assert(glm::length(p - before) < .125f);
                assert(std::abs(glm::length(roll.rotation) - 1) < 1.e-4f);
                if (i)
                    assert(glm::length(rolls[i - 1].bottom - p) >
                           ball.radius + SnowRun::Balls[i - 1].radius);
            }
        }
        if (cm == 0 || cm == 18 || cm == 22)
            std::fprintf(stderr,
                         "bumps=%u cm lateral=%.3f m air=%.3f m end=(%.2f %.2f %.2f)\n",
                         cm,
                         drift,
                         air,
                         rolls[0].bottom.z,
                         rolls[1].bottom.z,
                         rolls[2].bottom.z);
        for (const auto& roll : rolls) {
            if (!roll.stopped || roll.bottom.z >= -8 || roll.bottom.z <= -16)
                std::fprintf(stderr,
                             "bumps=%u cm end %.3f speed %.3f\n",
                             cm,
                             roll.bottom.z,
                             glm::length(roll.velocity));
            assert(roll.stopped && roll.bottom.z < -8 && roll.bottom.z > -16);
        }
        if (!cm)
            assert(!drift && !air);
        if (cm == 18)
            assert(drift > .15f && air > .01f);
    }
}

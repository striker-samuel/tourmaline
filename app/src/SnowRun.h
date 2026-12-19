// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Scene/surface_bumps.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <glm/gtc/quaternion.hpp>

namespace app::bistro {

// Fixed step in the patch frame. Y is the height of the sphere's bottom
// above the firm layer's datum, and -Z points down the incline.
struct SnowRun {
    static constexpr float Grade = .32f;
    static constexpr float Step = 1.f / 120;
    static constexpr unsigned LoopTicks = 9 * 120;
    struct Ball {
        float lane, radius, resistance;
        unsigned release;
    };
    static constexpr std::array<Ball, 3> Balls{
        {{-4, .86f, .40f, 126}, {0, 1.32f, .13f, 0}, {4, 1.06f, .28f, 66}}};

    glm::vec3 bottom{}, velocity{}, spin{};
    glm::quat rotation{1, 0, 0, 0};
    bool stopped = false;

    void Reset(const Ball& ball, tour::SurfaceBumps surface) {
        *this = {};
        bottom = {ball.lane, surface.At({ball.lane, 13}).height, 13};
    }

    bool Advance(const Ball& ball, tour::SurfaceBumps surface, unsigned tick) {
        if (stopped || tick < ball.release)
            return false;
        const auto here = surface.At({bottom.x, bottom.z});
        const float g = 9.81f / std::sqrt(1 + Grade * Grade);
        const glm::vec3 gravity(0, -g, -g * Grade);
        const bool rolling = bottom.y <= here.height;
        if (rolling) {
            const auto normal = glm::normalize(glm::vec3(-here.slope.x, 1, -here.slope.y));
            // I = 2/5 m r² for a solid sphere. The tangent of the local
            // support surface changes both heading and forward speed.
            velocity += (5.f / 7.f) * Step * (gravity - glm::dot(gravity, normal) * normal);
            const float speed = glm::length(velocity);
            // Deeper powder brakes the balls on the last part of the run.
            const float loss = (ball.resistance + (bottom.z < -5 ? 7.f : 0.f)) * Step;
            if (speed <= loss) {
                stopped = true;
                velocity = spin = {};
                return false;
            }
            velocity *= (speed - loss) / speed;
            // Pushing into the uncut shoulder resists cross-slope slip.
            velocity.x *= 1.f - .50f * Step;
            velocity.y = glm::dot(here.slope, glm::vec2(velocity.x, velocity.z));
            spin = glm::cross(normal, velocity) / ball.radius;
        } else {
            // A crest can launch the ball. Retain its spin until landing.
            velocity += Step * gravity;
        }
        bottom += Step * velocity;
        // Test a ballistic fall from the tangent. Only leave contact
        // when the surface drops away faster than gravity can pull us down.
        if (rolling)
            bottom.y -= .5f * g * Step * Step;
        const auto ground = surface.At({bottom.x, bottom.z});
        if (bottom.y <= ground.height) {
            bottom.y = ground.height;
            const auto n = glm::normalize(glm::vec3(-ground.slope.x, 1, -ground.slope.y));
            velocity -= glm::dot(velocity, n) * n;
        } else if (rolling)
            velocity.y -= Step * g;
        const float rate = glm::length(spin);
        if (rate > 1.e-6f)
            rotation = glm::normalize(glm::angleAxis(rate * Step, spin / rate) * rotation);
        return true;
    }
};
} // namespace app::bistro

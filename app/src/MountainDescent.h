// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "SnowRun.h"
#include "TickLod.h"
#include <Engine/Camera/cinematic_camera.h>
#include <nlohmann/json.hpp>

namespace app::bistro {

inline tour::CinematicCameraAsset ReadCinematicCamera(const nlohmann::json& camera) {
    tour::CinematicCameraAsset result;
    std::string err;
    if (!tour::ParseStateMachineText(camera.at("source").get<std::string>(), result.machine, err))
        throw std::runtime_error(err);
    result.clearance = camera.value("clearance", result.clearance);
    result.distanceScale = camera.value("distanceScale", result.distanceScale);
    for (const auto& state : result.machine.states) {
        const auto& row = camera.at("shots").at(state);
        auto& shot = result.shots.emplace_back();
        const auto v = row.at("offset").get<std::array<float, 3>>();
        shot.offset = {v[0], v[1], v[2]};
        shot.fovY = row.value("fovY", shot.fovY);
        shot.lead = row.value("lead", shot.lead);
        shot.response = row.value("response", shot.response);
        shot.moveSeconds = row.value("moveSeconds", shot.moveSeconds);
        if (shot.moveSeconds > 0) {
            const auto end = row.at("endOffset").get<std::array<float, 3>>();
            shot.endOffset = {end[0], end[1], end[2]};
        }
        shot.speedPullback = row.value("speedPullback", shot.speedPullback);
        shot.minHold = row.value("minHold", shot.minHold);
    }
    return result;
}

// A guided downhill run. The lanes share one longitudinal speed so
// the group stays in shot. Each sphere has its own spin and ballistic arc.
// Course coordinates are horizontal metres from the summit towards -Z.
class MountainDescent {
  public:
    explicit MountainDescent(const nlohmann::json& data)
        : cameraData_(ReadCinematicCamera(data.at("camera"))), camera_(cameraData_) {
        const auto xyz = data.at("origin").get<std::array<float, 3>>();
        summit = {xyz[0], xyz[1], xyz[2]};
        length = data.at("length").get<float>();
        side = data.at("side").get<float>();
        count = data.at("count").get<int>();
        spacing_ = data.at("spacing").get<float>();
        lateral_ = data.at("lateral").get<std::vector<float>>();
        if (!(length > 100 && length < 40000 && side >= 64 && side <= 512 && count > 0 &&
              count <= 32 && spacing_ >= 1 && spacing_ < length &&
              lateral_.size() * spacing_ > length + 200 + spacing_ &&
              glm::length(summit) < 40000) ||
            std::any_of(
                lateral_.begin(), lateral_.end(), [](float x) { return !(std::abs(x) < 20000); }))
            throw std::runtime_error("invalid mountain descent profile");
        snowEnd = count * side;
        if (snowEnd <= 30 || snowEnd >= length - 100)
            throw std::runtime_error("snow surface extends beyond mountain descent");
        sandStart = data.value("sandStart", length);
        if (!(sandStart >= snowEnd && sandStart <= length))
            throw std::runtime_error("invalid dune start");
        halfRateDistance_ = data.value("halfRateDistance", 85.f);
        const auto& balls = data.at("balls");
        if (!(halfRateDistance_ >= 0 && halfRateDistance_ < 40000) || !balls.is_array() ||
            balls.size() < 3 || balls.size() > MaxBalls)
            throw std::runtime_error("invalid descent group or tick distance");
        for (const auto& row : balls) {
            Ball b{row.at("lane"),
                   row.at("advance"),
                   row.at("radius"),
                   row.at("bounce"),
                   row.at("sink")};
            const auto shape = row.value("shape", std::string("Sphere"));
            if (shape == "Cylinder")
                b.shape = Shape::Cylinder;
            else if (shape == "Capsule")
                b.shape = Shape::Capsule;
            else if (shape != "Sphere")
                throw std::runtime_error("unknown rolling shape");
            b.halfLength = row.value("halfLength", 0.f);
            b.mass = row.value("mass", b.radius * b.radius * b.radius);
            if (!(std::abs(b.lane) < side * .5f && std::abs(b.advance) < 22 && b.radius >= .25f &&
                  b.radius <= 10 && b.bounce >= 0 && b.bounce < 1 && b.sink >= 0 && b.sink <= .5f &&
                  b.mass > 0 && std::isfinite(b.mass) && b.halfLength >= 0 && b.halfLength <= 10 &&
                  (b.halfLength > 0) == (b.shape != Shape::Sphere)))
                throw std::runtime_error("invalid descent ball");
            group.push_back(b);
        }
        bodies.resize(group.size());
        subjects.resize(group.size());
    }
    MountainDescent(const MountainDescent&) = delete;
    MountainDescent& operator=(const MountainDescent&) = delete;

    glm::vec3 summit{};
    float side{}, length{}, snowEnd{}, sandStart{};
    tour::SurfaceBumps bumps{};
    int count{};
    static constexpr unsigned MaxBalls = 32; // two snow stamps per ball
    enum class Shape { Sphere, Cylinder, Capsule };
    struct Ball {
        float lane, advance, radius, bounce, sink;
        Shape shape = Shape::Sphere;
        float halfLength = 0, mass = 1;
        // Relative load over the projected contact area. The wider
        // rollers spread their weight. Deep tracks stop at the firm bed.
        float Sink(float softness) const {
            const float area = radius * (radius + 1.5f * halfLength);
            return std::min({1.35f, .48f * radius, softness * mass / area});
        }
        float Bound() const {
            return shape == Shape::Cylinder ? std::hypot(radius, halfLength) : radius + halfLength;
        }
    };
    struct Body {
        glm::quat rotation{1, 0, 0, 0};
        float verticalSpeed = 0, height = 0, air = 0, waterAge = -1;
        float roll = 0, penetration = 0, contactOffset = 0;
        glm::vec3 spin{};
        TickLod tick;
        bool entered = false;
        glm::quat Rotated(float dt) const {
            const float rate = glm::length(spin);
            return rate > .0001f ? glm::normalize(glm::angleAxis(rate * dt, spin / rate) * rotation)
                                 : rotation;
        }
        glm::quat DisplayRotation() const {
            return tick.deferred ? Rotated(SnowRun::Step) : rotation;
        }
    };
    std::vector<Ball> group;
    std::vector<Body> bodies;
    std::vector<tour::CinematicSubject> subjects;
    tour::CinematicMotion motion{};
    float elapsed = 0;
    double station = 24;
    std::string_view Shot() const {
        return camera_.Shot();
    }

    void Reset() {
        camera_.Reset();
        std::fill(bodies.begin(), bodies.end(), Body{});
        tick_ = 0;
        haveEye_ = false;
        elapsed = splashTime_ = speed_ = 0;
        station = 24;
        motion = {};
        surface = {};
        initialized_ = false;
    }

    template <class Ground> float Height(float x, float z, Ground&& ground) const {
        const float base = ground(x, z);
        const float fade = glm::smoothstep(.15f, 1.3f, base - 29.f);
        return std::max(29.f, base + fade * bumps.At(glm::vec2(x, z) * .25f).height);
    }
    float CourseX(float s) const {
        return Lateral(s);
    }

    // Same meadow and dry heath weights as TerrainRunCover. The route
    // paints dry heath into the dunes and leaves wetland out of both.
    struct Cover {
        float grass = 0, sand = 0;
        static Cover FromPaint(glm::vec4 paint, float y) {
            const float low = 1.f - glm::smoothstep(680.f, 930.f, y);
            return {low * std::clamp(1 - paint.r - paint.b, 0.f, 1.f), low * paint.r};
        }
        float Resistance(float speed) const {
            return grass * (.53f + .000038f * speed * speed) +
                   sand * (1.55f + .00016f * speed * speed);
        }
        float Rebound() const {
            return 1 - .44f * grass - .91f * sand;
        }
        float LandingLoss(float impact) const {
            return std::max(0.f, impact - 2.f) * (.055f * grass + .17f * sand);
        }
    };
    Cover surface{};

    // One 120 Hz integration step. The camera ticks separately and sees
    // the final pose for the frame. Return true at the end of the water hold.
    template <class Ground, class Paint> bool Step(Ground&& ground, Paint&& paint) {
        constexpr float dt = SnowRun::Step;
        elapsed += dt;
        const float s = float(station);
        auto point = [&](float u) {
            const float x = Lateral(u), z = summit.z - u;
            return glm::vec3(x, Height(x, z, ground), z);
        };
        auto tangent = glm::normalize(point(s + 4) - point(s - 4));
        const float oldSpeed = speed_;
        if (motion.arrived) {
            splashTime_ += dt;
            speed_ *= std::exp(-1.5f * dt);
        } else if (elapsed > 1.25f) {
            // Solid sphere acceleration along the tangent, with quadratic
            // drag and a higher rolling loss on the final beach.
            float accel = -9.81f * (5.f / 7.f) * tangent.y - .00021f * speed_ * speed_;
            if (bodies[1].air < .15f)
                accel -= surface.Resistance(speed_);
            if (s > length - 330)
                accel -= 4.5f;
            // Ease off the starting restraint over ten seconds.
            accel *= .15f + .85f * glm::smoothstep(1.25f, 11.25f, elapsed);
            speed_ = std::clamp(speed_ + dt * accel, std::min(oldSpeed, 28.f), 135.f);
        }
        station += dt * speed_ * std::max(.15f, -tangent.z);
        const float next = float(station);
        motion.speed = speed_;
        motion.remaining = std::max(0.f, length - next);
        motion.airHeight = 0;
        motion.direction = tangent;
        const auto previous = subjects[1].center;
        const bool wasMoving = initialized_ && speed_ > 1.f;
        ++tick_;
        float landingLoss = 0;
        for (size_t i = 0; i < bodies.size(); ++i) {
            const auto& ball = group[i];
            auto& sphere = subjects[i];
            auto& body = bodies[i];
            const float u = next + ball.advance;
            const float radius = ball.radius;
            const float lane = ball.lane + .68f * std::sin(u * .014f + float(i) * 1.8f);
            const float x = Lateral(u) + lane, z = summit.z - u;

            // Keep the camera anchor and shore contacts at full rate. On
            // skipped ticks only predict a pose. The next solve consumes both
            // ticks from the last authoritative pose, including on promotion.
            const auto delta = sphere.center - eye_;
            const bool canDefer = haveEye_ && initialized_ && i != 1 && u < length - 15;
            const unsigned steps = body.tick.Advance(
                tick_, uint32_t(i), glm::dot(delta, delta), canDefer ? halfRateDistance_ : 0.f);
            if (!steps) {
                sphere.center = {x, body.height + (body.verticalSpeed - 4.905f * dt) * dt, z};
                continue;
            }

            const float span = dt * steps;
            const float y = Height(x, z, ground);
            const auto cover = y < 930 ? Cover::FromPaint(paint(x, z), y) : Cover{};
            if (i == 1)
                surface = cover;
            // At crests the leading and trailing rows have different slopes.
            const auto adjacent = [&](float v) {
                const float px = Lateral(v) + lane, pz = summit.z - v;
                return glm::vec3(px, Height(px, pz, ground), pz);
            };
            const auto local = glm::normalize(adjacent(u + 2) - adjacent(u - 2));
            const float slope = local.y / std::max(.15f, -local.z);
            const float snow = 1.f - glm::smoothstep(snowEnd - 25, snowEnd, u);
            const float stretch = std::sqrt(1 + slope * slope);
            const float sand =
                u >= sandStart ? cover.sand * glm::smoothstep(0.f, 3.f, y - 29.f) : 0.f;
            body.penetration = ball.Sink(ball.sink) * snow + ball.Sink(.32f) * sand;
            body.contactOffset = radius * slope / stretch;
            const float support = y + radius * stretch - body.penetration;
            if (!initialized_)
                body.height = support;
            float h = body.height + (body.verticalSpeed - 4.905f * span) * span;
            body.verticalSpeed -= 9.81f * span;
            body.air = 0;
            if (body.waterAge < 0 && u >= length && h <= 29.f + radius + .1f) {
                body.waterAge = 0;
                body.entered = true;
                if (i == 1)
                    motion.arrived = true;
            }
            if (body.waterAge >= 0) {
                h = 29.f + radius * (.30f + .70f * std::cos(body.waterAge * 6.f) *
                                                std::exp(-1.45f * body.waterAge));
                body.waterAge += span;
                body.spin *= std::exp(-3.f * span);
            } else if (h <= support) {
                h = support;
                const float baseSpeed = speed_ * local.y;
                const float impact = baseSpeed - body.verticalSpeed;
                landingLoss += cover.LandingLoss(impact);
                // Contact can push up but cannot pull a sphere down onto
                // a convex crest as the sampled slope steepens ahead.
                body.verticalSpeed = std::max(body.verticalSpeed, baseSpeed);
                if (impact > 2.f)
                    body.verticalSpeed +=
                        std::min(6.f, impact * ball.bounce) * (1 - snow) * cover.Rebound();
                const auto axis = glm::normalize(glm::cross(glm::vec3(0, 1, 0), local));
                body.spin = axis * (speed_ / radius) * (1 - .12f * cover.sand);
            } else {
                body.air = h - support;
            }
            body.height = h;
            if (ball.shape == Shape::Sphere) {
                body.rotation = body.Rotated(span);
            } else {
                // Point the axle across the lane, with both ends following
                // the cross-slope. Retain the launch axis in free flight.
                body.roll = std::fmod(body.roll + glm::length(body.spin) * span, 6.2831853f);
                if (!body.air && body.waterAge < 0) {
                    auto axis = glm::normalize(glm::cross(glm::vec3(0, 1, 0), local));
                    const auto end = axis * ball.halfLength;
                    axis.y = (Height(x + end.x, z + end.z, ground) -
                              Height(x - end.x, z - end.z, ground)) /
                             (2 * ball.halfLength);
                    axis = glm::normalize(axis);
                    body.spin = axis * glm::length(body.spin);
                    body.rotation = glm::quat(glm::vec3(0, 1, 0), axis) *
                                    glm::angleAxis(body.roll, glm::vec3(0, 1, 0));
                } else
                    body.rotation = body.Rotated(span);
            }
            sphere = {{x, h, z}, ball.Bound()};
        }
        // A skip across soft ground sheds momentum on impact even when
        // the next crest launches the ball before the next rolling step.
        // Average over the group, independent of solve order or tick phase.
        if (!motion.arrived)
            speed_ = std::max(std::min(speed_, 28.f), speed_ - landingLoss / float(group.size()));
        motion.speed = speed_;
        motion.airHeight = bodies[1].air;
        // Follow the actual arc in flight instead of looking down into
        // the hollow below. Retain the course heading while floating.
        if (wasMoving && !motion.arrived)
            motion.direction = subjects[1].center - previous;
        initialized_ = true;
        return splashTime_ >= 4.5f;
    }

    template <class Ground> tour::CinematicFrame Frame(float dt, float aspect, Ground&& ground) {
        const auto frame = camera_.Update(
            dt, subjects, motion, aspect, [&](float x, float z) { return Height(x, z, ground); });
        eye_ = frame.eye;
        haveEye_ = true;
        return frame;
    }

  private:
    float Lateral(float s) const {
        const float u = std::clamp(s / spacing_, 0.f, float(lateral_.size() - 1));
        const auto i = std::min(size_t(u), lateral_.size() - 2);
        const float t = u - float(i);
        const float p0 = lateral_[i ? i - 1 : 0], p1 = lateral_[i], p2 = lateral_[i + 1];
        const float p3 = lateral_[std::min(i + 2, lateral_.size() - 1)];
        return p1 + .5f * t *
                        ((p2 - p0) +
                         t * ((2 * p0 - 5 * p1 + 4 * p2 - p3) + t * (3 * (p1 - p2) + p3 - p0)));
    }
    tour::CinematicCameraAsset cameraData_;
    tour::CinematicCamera camera_;
    float speed_ = 0, splashTime_ = 0, spacing_ = 0;
    std::vector<float> lateral_;
    glm::vec3 eye_{};
    uint32_t tick_ = 0;
    float halfRateDistance_ = 0;
    bool haveEye_ = false;
    bool initialized_ = false;
};

} // namespace app::bistro

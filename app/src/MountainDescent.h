// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "TickLod.h"
#include <Engine/Camera/cinematic_camera.h>
#include <Engine/Graph/procedural_map.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Scene/surface_bumps.h>
#include <array>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

namespace app::bistro {

inline tour::CinematicCameraAsset ReadCinematicCamera(const nlohmann::json& camera) {
    tour::CinematicCameraAsset result;
    std::string err;
    if (!tour::ParseStateMachineText(camera.at("source").get<std::string>(), result.machine, err))
        throw std::runtime_error(err);
    result.clearance = camera.value("clearance", result.clearance);
    result.distanceScale = camera.value("distanceScale", result.distanceScale);
    auto read = [&](const std::string& state, const char* bank, tour::CinematicShot& shot) {
        const auto& row = camera.at(bank).at(state);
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
        if (row.contains("screenFollow")) {
            const auto& rule = row.at("screenFollow");
            const auto anchor = rule.at("anchor").get<std::array<float, 2>>();
            auto& follow = shot.screenFollow.emplace();
            follow.anchor = {anchor[0], anchor[1]};
            follow.padding = rule.value("padding", follow.padding);
        }
    };
    for (const auto& state : result.machine.states) {
        read(state, "shots", result.shots.emplace_back());
        read(state, "panoramic", result.alternateShots.emplace_back());
    }
    return result;
}

// The course guides the group, with independent lateral and downhill
// motion in its moving frame. Each body has its own spin and ballistic arc.
// Course coordinates are horizontal metres from the summit towards -Z.
class MountainDescent {
  public:
    explicit MountainDescent(const nlohmann::json& data, bool stress500 = false)
        : cameraData_(ReadCinematicCamera(data.at("camera"))), camera_(cameraData_) {
        const auto xyz = data.at("origin").get<std::array<float, 3>>();
        summit = {xyz[0], xyz[1], xyz[2]};
        length = data.at("length").get<float>();
        side = data.at("side").get<float>();
        spacing_ = data.at("spacing").get<float>();
        lateral_ = data.at("lateral").get<std::vector<float>>();
        if (!(length > 100 && length < 40000 && side >= 64 && side <= 512 && spacing_ >= 1 &&
              spacing_ < length && lateral_.size() * spacing_ > length + 200 + spacing_ &&
              glm::length(summit) < 40000) ||
            std::any_of(
                lateral_.begin(), lateral_.end(), [](float x) { return !(std::abs(x) < 20000); }))
            throw std::runtime_error("invalid mountain descent profile");
        sandStart = data.value("sandStart", length);
        if (!(sandStart >= 0 && sandStart <= length))
            throw std::runtime_error("invalid dune start");
        halfRateDistance_ = data.value("halfRateDistance", 85.f);
        const auto& balls = data.at("balls");
        if (!(halfRateDistance_ >= 0 && halfRateDistance_ < 40000) || !balls.is_array() ||
            balls.size() < 3 || balls.size() > MaxAuthored)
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
            b.launch = {row.value("drift", 0.f), row.value("pace", 0.f)};
            if (!(std::abs(b.lane) < side * .5f && std::abs(b.advance) < 22 && b.radius >= .25f &&
                  b.radius <= 10 && b.bounce >= 0 && b.bounce < 1 && b.sink >= 0 && b.sink <= .5f &&
                  b.mass > 0 && std::isfinite(b.mass) && b.halfLength >= 0 && b.halfLength <= 10 &&
                  glm::length(b.launch) <= 12 && (b.halfLength > 0) == (b.shape != Shape::Sphere)))
                throw std::runtime_error("invalid descent ball");
            group.push_back(b);
        }
        if (stress500)
            FillStressPack();
        bodies.resize(group.size());
        subjects.resize(group.size());
        if (data.value("panoramic", false))
            TogglePanorama();
    }
    MountainDescent(const MountainDescent&) = delete;
    MountainDescent& operator=(const MountainDescent&) = delete;

    glm::vec3 summit{};
    float side{}, length{}, snowLine{}, sandStart{};
    tour::SurfaceBumps bumps{};
    static constexpr float SeaLevel = 29.f;
    static constexpr float StepSeconds = 1.f / 120.f;
    static constexpr unsigned MaxAuthored = 32;
    static constexpr unsigned MaxBalls = 500;
    // Each extra body reuses an authored sphere's geometry and material.
    std::vector<size_t> stressSources;
    enum class Shape { Sphere, Cylinder, Capsule };
    struct Ball {
        float lane, advance, radius, bounce, sink;
        Shape shape = Shape::Sphere;
        float halfLength = 0, mass = 1;
        glm::vec2 launch{};
        // Relative load over the projected contact area. The wider
        // rollers spread their weight. Deep tracks stop at the firm bed.
        float Sink(float softness, float maxFraction = .48f) const {
            const float area = radius * (radius + 1.5f * halfLength);
            return std::min({1.35f, maxFraction * radius, softness * mass / area});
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
        glm::vec2 offset{}, velocity{}; // cross-slope and downhill, relative to the course
        TickLod tick;
        // Accumulate solved contacts across simulation substeps. Predicted
        // poses contribute neither distance nor a second landing.
        struct Contact {
            const char* surface = nullptr;
            glm::vec3 point{}, velocity{};
            float distance = 0, impact = 0;
        } contact;
        glm::quat Rotated(float dt) const {
            const float rate = glm::length(spin);
            return rate > .0001f ? glm::normalize(glm::angleAxis(rate * dt, spin / rate) * rotation)
                                 : rotation;
        }
        glm::quat DisplayRotation() const {
            return tick.deferred ? Rotated(StepSeconds) : rotation;
        }
    };
    std::vector<Ball> group;
    std::vector<Body> bodies;
    std::vector<tour::CinematicSubject> subjects;
    tour::CinematicMotion motion{};
    float elapsed = 0;
    uint32_t impacts = 0;
    uint32_t treeHits = 0;
    double station = 24;
    std::string_view Shot() const {
        return camera_.Shot();
    }

    bool TogglePanorama() {
        panoramic_ = !panoramic_;
        camera_.SetAlternate(panoramic_);
        return panoramic_;
    }
    void Reset() {
        camera_.Reset();
        std::fill(bodies.begin(), bodies.end(), Body{});
        tick_ = 0;
        impacts = 0;
        treeHits = 0;
        haveEye_ = false;
        elapsed = splashTime_ = speed_ = 0;
        station = 24;
        motion = {};
        surface = {};
        initialized_ = false;
    }

    template <class Ground> float Height(float x, float z, Ground&& ground) const {
        const float base = ground(x, z);
        const float fade = glm::smoothstep(.15f, 1.3f, base - SeaLevel);
        return std::max(SeaLevel, base + fade * bumps.At(glm::vec2(x, z) * .25f).height);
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
    template <class Ground, class Paint>
    bool Step(Ground&& ground, Paint&& paint, std::span<const tour::TreeCylinder> trunks = {}) {
        std::array<glm::vec3, MaxBalls> previous{};
        if (initialized_ && !trunks.empty())
            for (size_t i = 0; i < subjects.size(); ++i)
                previous[i] = subjects[i].center;
        constexpr float dt = StepSeconds;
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
        const float release = glm::smoothstep(1.25f, 5.f, elapsed);
        const float spread = glm::smoothstep(9.f, 18.f, elapsed);
        ++tick_;
        float landingLoss = 0;
        for (size_t i = 0; i < bodies.size(); ++i) {
            const auto& ball = group[i];
            auto& sphere = subjects[i];
            auto& body = bodies[i];
            if (!initialized_)
                body.offset = {ball.lane, ball.advance};
            if (body.waterAge >= 0) {
                body.velocity *= std::exp(-2.f * dt);
            } else if (release > 0) {
                // Release into crossing trajectories. Farther down the slope,
                // a weak restoring force and rolling resistance keep the pack
                // together without steering any body back to a fixed lane.
                const float phase = .004f * next + 1.8f * float(i);
                const glm::vec2 flow(1.65f * std::sin(phase),
                                     1.65f * std::cos(.72f * phase) + .21f * (ball.radius - 1));
                const auto drive = release * glm::mix(ball.launch, flow, spread);
                body.velocity +=
                    dt * (.82f * (drive - body.velocity) - .072f * spread * body.offset);
            }
            body.offset += body.velocity * dt;
            const float u = next + body.offset.y;
            const float radius = ball.radius;
            const float lane = body.offset.x;
            const float x = Lateral(u) + lane, z = summit.z - u;

            // Keep the camera anchor and shore contacts at full rate. On
            // skipped ticks only predict a pose. The next solve consumes both
            // ticks from the last authoritative pose, including on promotion.
            const auto delta = sphere.center - eye_;
            const bool canDefer = haveEye_ && initialized_ && i != 1 &&
                                  body.height - radius > SeaLevel + 5.f && body.waterAge < 0;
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
            const float stretch = std::sqrt(1 + slope * slope);
            const float snow = tour::snow::TerrainSnowCover(snowLine, y, 1.f / stretch);
            const float powder = tour::snow::PowderDepth(snowLine, y);
            const float softness =
                ball.sink * (1.35f + .90f * tour::snow::PowderRetention(snowLine, y));
            const float sand =
                u >= sandStart ? cover.sand * glm::smoothstep(0.f, 3.f, y - SeaLevel) : 0.f;
            // Keep the surface elevation. A deeper compliant layer lets
            // heavy rollers settle further into powder without changing sand.
            body.penetration =
                std::min(powder, ball.Sink(softness, .60f)) * snow + ball.Sink(.32f) * sand;
            body.contactOffset = radius * slope / stretch;
            const float support = y + radius * stretch - body.penetration;
            if (!initialized_)
                body.height = support;
            float h = body.height + (body.verticalSpeed - 4.905f * span) * span;
            body.verticalSpeed -= 9.81f * span;
            body.air = 0;
            // Height clamps the sampled seabed to sea level. Test both the
            // local waterline and the falling body, independent of station.
            if (body.waterAge < 0 && y <= SeaLevel && h <= SeaLevel + radius + .1f) {
                body.waterAge = 0;
                // Exactly one event at the waterline, before buoyancy.
                body.contact = {"water",
                                {x, SeaLevel + .05f, z},
                                speed_ * local,
                                0,
                                std::max(1.f, -body.verticalSpeed)};
            }
            if (body.waterAge >= 0) {
                h = SeaLevel + radius * (.30f + .70f * std::cos(body.waterAge * 6.f) *
                                                    std::exp(-1.45f * body.waterAge));
                body.waterAge += span;
                body.spin *= std::exp(-3.f * span);
            } else if (h <= support) {
                h = support;
                const float baseSpeed = speed_ * local.y + body.velocity.y * slope;
                const float impact = baseSpeed - body.verticalSpeed;
                landingLoss += cover.LandingLoss(impact);
                // Contact can push up but cannot pull a sphere down onto
                // a convex crest as the sampled slope steepens ahead.
                body.verticalSpeed = std::max(body.verticalSpeed, baseSpeed);
                if (impact > 2.f)
                    body.verticalSpeed +=
                        std::min(6.f, impact * ball.bounce) * (1 - snow) * cover.Rebound();
                const auto travel =
                    speed_ * local +
                    glm::vec3(body.velocity.x, body.velocity.y * slope, -body.velocity.y);
                const char* material = sand > .05f          ? "sand"
                                       : snow > .05f        ? "snow"
                                       : cover.grass > .15f ? "grass"
                                                            : nullptr;
                if (material && initialized_) {
                    auto& hit = body.contact;
                    if (!hit.surface || std::string_view(hit.surface) != material)
                        hit = {};
                    hit.surface = material;
                    hit.point = {x,
                                 support - radius / stretch + body.penetration + .06f,
                                 z - body.contactOffset};
                    hit.velocity = travel;
                    hit.distance += glm::length(travel) * span;
                    hit.impact = std::max(hit.impact, impact / stretch);
                }
                const auto axis = glm::cross(glm::vec3(0, 1, 0), travel);
                body.spin = axis * (glm::length(travel) * (1 - .12f * cover.sand) /
                                    (std::max(glm::length(axis), .001f) * radius));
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
        if (release > 0)
            SolveContacts();
        if (initialized_ && !trunks.empty() && release > 0)
            SolveTrunks(previous, trunks);
        motion.arrived = std::all_of(
            bodies.begin(), bodies.end(), [](const Body& b) { return b.waterAge >= 0; });
        // A skip across soft ground sheds momentum on impact even when
        // the next crest launches the ball before the next rolling step.
        // Average over the group, independent of solve order or tick phase.
        if (!motion.arrived)
            speed_ = std::max(std::min(speed_, 28.f), speed_ - landingLoss / float(group.size()));
        motion.speed = speed_;
        motion.airHeight = bodies[1].air;
        // The camera follows the pack heading. A glancing impact on one
        // sphere must not whip the whole camera sideways.
        if (bodies[1].air > 0 && speed_ > 1)
            motion.direction.y = bodies[1].verticalSpeed / speed_;
        initialized_ = true;
        return splashTime_ >= 4.5f;
    }

    template <class Ground> tour::CinematicFrame Frame(float dt, float aspect, Ground&& ground) {
        // A trunk can separate a roller from the pack for several seconds.
        // Limit its leverage on framing without changing its simulated pose.
        // The panoramic bank still frames the full group.
        std::array<tour::CinematicSubject, MaxBalls> framing{};
        glm::vec3 center{};
        for (auto& s : subjects)
            center += s.center;
        center /= float(subjects.size());
        for (int pass = 0; pass < 3; ++pass) {
            glm::vec3 mean{};
            for (size_t i = 0; i < subjects.size(); ++i) {
                framing[i] = subjects[i];
                auto d = subjects[i].center - center;
                if (treeHits && !panoramic_)
                    framing[i].center =
                        center + d * std::min(1.f, 16.f / std::max(.01f, glm::length(d)));
                mean += framing[i].center;
            }
            center = mean / float(subjects.size());
        }
        const auto frame = camera_.Update(
            dt, std::span(framing).first(subjects.size()), motion, aspect, [&](float x, float z) {
                return Height(x, z, ground);
            });
        eye_ = frame.eye;
        haveEye_ = true;
        return frame;
    }

  private:
    // Static cylinders have infinite mass. Sweep even on deferred vertical
    // ticks, since a small roller can travel farther than a trunk diameter.
    void SolveTrunks(const std::array<glm::vec3, MaxBalls>& previous,
                     std::span<const tour::TreeCylinder> trunks) {
        for (size_t i = 0; i < subjects.size(); ++i) {
            auto& body = bodies[i];
            if (body.waterAge >= 0)
                continue;
            auto& center = subjects[i].center;
            const auto& ball = group[i];
            const glm::vec2 start(previous[i].x, previous[i].z);
            for (const auto& tree : trunks) {
                if (std::min(previous[i].y, center.y) > tree.root.y + tree.height + ball.Bound() ||
                    std::max(previous[i].y, center.y) < tree.root.y - ball.Bound())
                    continue;
                glm::vec2 root(tree.root.x, tree.root.z);
                const glm::vec2 end(center.x, center.z);
                const auto move = end - start;
                const auto radius = tree.radius + ball.radius;
                if (glm::length(end - root) > tree.radius + ball.Bound() + glm::length(move))
                    continue;
                // Project the closest point of a roller's axle onto the trunk.
                if (ball.halfLength > 0) {
                    const auto axis = body.DisplayRotation() * glm::vec3(0, 1, 0);
                    const glm::vec2 horizontal(axis.x, axis.z);
                    root -= horizontal *
                            std::clamp(glm::dot(root - end, horizontal) /
                                           std::max(1.e-6f, glm::dot(horizontal, horizontal)),
                                       -ball.halfLength,
                                       ball.halfLength);
                }
                const float length2 = glm::dot(move, move);
                const auto from = start - root;
                const float b = glm::dot(from, move);
                const float c = glm::dot(from, from) - radius * radius;
                const float disc = b * b - length2 * c;
                if (disc < 0 || (c > 0 && (b >= 0 || length2 < 1.e-12f)))
                    continue;
                const float t = c <= 0 ? 0.f : (-b - std::sqrt(disc)) / length2;
                if (t > 1)
                    continue;
                const auto contact = from + t * move;
                const float y = glm::mix(previous[i].y, center.y, t);
                if (y < tree.root.y - ball.radius || y > tree.root.y + tree.height + ball.radius)
                    continue;
                const auto n =
                    glm::length(contact) > 1.e-5f ? glm::normalize(contact) : glm::vec2(1, 0);
                const auto correction = n * std::max(0.f, radius + .001f - glm::dot(end - root, n));
                const float closing = -glm::dot(move, n) / StepSeconds;
                if (closing > .8f)
                    ++treeHits;
                center += glm::vec3(correction.x, 0, correction.y);
                const float u = summit.z - center.z;
                body.offset = {center.x - Lateral(u), u - float(station)};
                if (closing > 0)
                    body.velocity += glm::vec2(n.x, -n.y) * ((1.f + ball.bounce) * closing);
            }
        }
    }

    // Keep pair contacts at 120 Hz even when a distant
    // body's vertical solver is interpolating. Use a rounded axle for the
    // rollers, so a sphere can pass beside an end without hitting a large
    // bounding sphere. Vertical support remains owned by the terrain solver.
    void SolveContacts() {
        std::array<glm::vec3, MaxBalls> axles{};
        for (size_t i = 0; i < group.size(); ++i)
            if (group[i].halfLength > 0)
                axles[i] = bodies[i].DisplayRotation() * glm::vec3(0, 1, 0);
        for (int pass = 0; pass < 3; ++pass) {
            bool touched = false;
            for (size_t i = 0; i < group.size(); ++i)
                for (size_t j = i + 1; j < group.size(); ++j) {
                    auto& a = subjects[i];
                    auto& b = subjects[j];
                    auto d = b.center - a.center;
                    const float bound = a.radius + b.radius;
                    if (glm::dot(d, d) >= bound * bound)
                        continue;
                    const auto& left = group[i];
                    const auto& right = group[j];
                    auto end = [](const Ball& ball) {
                        return ball.shape == Shape::Cylinder
                                   ? std::max(0.f, ball.halfLength - .5f * ball.radius)
                                   : ball.halfLength;
                    };
                    const float la = end(left), lb = end(right);
                    if (la + lb > 0) {
                        const float dot = glm::dot(axles[i], axles[j]);
                        const float da = glm::dot(axles[i], d), db = glm::dot(axles[j], d);
                        float s =
                            std::clamp((da - dot * db) / std::max(.0001f, 1 - dot * dot), -la, la);
                        const float t = std::clamp(dot * s - db, -lb, lb);
                        s = std::clamp(da + dot * t, -la, la);
                        d += axles[j] * t - axles[i] * s;
                    }
                    const float r = left.radius + right.radius;
                    if (glm::dot(d, d) >= r * r)
                        continue;
                    const glm::vec2 delta(d.x, -d.z);
                    const float dist = glm::length(delta);
                    const auto n = dist > 1.e-5f ? delta / dist : glm::vec2(1, 0);
                    const float gap = std::sqrt(std::max(0.f, r * r - d.y * d.y)) - dist;
                    const float share = right.mass / (left.mass + right.mass);
                    auto& ba = bodies[i];
                    auto& bb = bodies[j];
                    const float closing = glm::dot(ba.velocity - bb.velocity, n);
                    if (closing > 0) {
                        const auto impulse =
                            n * closing * (1.f + .5f * (left.bounce + right.bounce));
                        ba.velocity -= share * impulse;
                        bb.velocity += (1.f - share) * impulse;
                        if (closing > .8f && !pass)
                            ++impacts;
                    }
                    if (gap > .001f) {
                        const auto correction = n * (gap + .001f);
                        ba.offset -= share * correction;
                        bb.offset += (1.f - share) * correction;
                        const glm::vec3 shift(correction.x, 0, -correction.y);
                        a.center -= share * shift;
                        b.center += (1.f - share) * shift;
                        touched = true;
                    }
                }
            if (!touched)
                break;
        }
    }

    void FillStressPack() {
        const size_t authored = group.size();
        std::vector<size_t> spheres;
        for (size_t i = 0; i < authored; ++i)
            if (group[i].shape == Shape::Sphere && group[i].radius <= .8f)
                spheres.push_back(i);
        if (spheres.empty())
            throw std::runtime_error("--descent-500 requires a sphere of radius <= 0.8 m");
        // Walk a staggered lattice in mirrored pairs. Keep the start clear
        // of the authored bodies, including the chrome sphere and rollers.
        group.reserve(MaxBalls);
        for (int col = 0; col < 17 && group.size() < MaxBalls; ++col)
            for (int row = 0; row < 24 && group.size() < MaxBalls; ++row)
                for (int sign : {-1, 1}) {
                    if (group.size() == MaxBalls)
                        break;
                    const float x = sign * (col + .5f + .25f * (row & 1)) * 1.75f;
                    const float z = (row - 11.5f) * 1.75f;
                    const size_t source = spheres[stressSources.size() % spheres.size()];
                    Ball b = group[source];
                    if (std::any_of(
                            group.begin(), group.begin() + authored, [&](const Ball& other) {
                                const float r = other.Bound() + b.radius + .05f;
                                const glm::vec2 d(x - other.lane, z - other.advance);
                                return glm::dot(d, d) < r * r;
                            }))
                        continue;
                    b.lane = x;
                    b.advance = z;
                    b.launch.x = -.18f * x;
                    group.push_back(b);
                    stressSources.push_back(source);
                }
        if (group.size() != MaxBalls)
            throw std::runtime_error("insufficient free space at the descent start");
    }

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
    bool panoramic_ = false;
};

} // namespace app::bistro

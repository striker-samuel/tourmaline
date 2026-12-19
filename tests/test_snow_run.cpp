// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "../app/src/MountainDescent.h"
#include <cassert>
#include <cstdio>
#include <limits>

static void TestDescent() {
    const auto config = nlohmann::json::parse(R"({
        "origin":[0,629,0], "length":1200,
        "side":192, "count":1, "spacing":25, "halfRateDistance":10, "sandStart":940,
        "balls":[{"lane":-4,"advance":0,"drift":3,"radius":0.8,"bounce":0.3,"sink":0.20},
                 {"lane":0,"advance":0,"radius":1.55,"bounce":0.07,"sink":0.28},
                 {"lane":4,"advance":6,"radius":1,"bounce":0.2,"sink":0.24},
                 {"lane":23,"advance":1,"radius":7.75,"bounce":0.035,"sink":0.28},
                 {"lane":-15,"advance":0,"radius":1.1,"bounce":0.1,"sink":0.24,"shape":"Cylinder","halfLength":1.87},
                 {"lane":-23,"advance":0,"radius":1,"bounce":0.2,"sink":0.24,"shape":"Capsule","halfLength":1.15}],
        "camera":{"source":"statemachine 1\nentry Follow\nstate Follow\nstate Finish\nparam arrived trigger\ntransition Follow Finish arrived fired\n",
        "shots":{"Follow":{"offset":[2,4,18]}, "Finish":{"offset":[-9,4,14]}},
        "panoramic":{"Follow":{"offset":[75,84,108],"screenFollow":{"anchor":[0.33,0.66],"padding":0.09}},
                     "Finish":{"offset":[-95,40,114]}}}
    })");
    auto data = config;
    data["lateral"] = std::vector<float>(80, 0);
    const auto camera = app::bistro::ReadCinematicCamera(data.at("camera"));
    const auto& framing = camera.alternateShots.at(0).screenFollow;
    assert(framing && framing->anchor == glm::vec2(.33f, .66f) && framing->padding == .09f);
    assert(!camera.shots.at(0).screenFollow);
    app::bistro::MountainDescent run(data);
    assert(std::abs(run.group[3].mass / run.group[1].mass - 125) < .001f);
    assert(run.group[3].Sink(.32f) > run.group[1].Sink(.32f));
    auto raised = [](float x, float z) { return 548.f + .18f * x + .21f * z; };
    assert(run.Height(6, -32, raised) == raised(6, -32));
    run.bumps.heightCm = 48;
    const float expected = run.bumps.At({1.5f, -8.f}).height;
    assert(expected > 0 && run.Height(6, -32, raised) == raised(6, -32) + expected);
    run.bumps.heightCm = 0;
    auto ground = [&](float, float z) {
        const float s = -z;
        const float top = run.summit.y - .98f * run.snowEnd;
        const float crest = (s - 700.f) / 22.f;
        return s < run.snowEnd ? run.summit.y - .98f * s
                               : top - (top - 29) * (s - run.snowEnd) / (run.length - run.snowEnd) +
                                     10 * std::exp(-crest * crest);
    };
    using Cover = app::bistro::MountainDescent::Cover;
    const auto grass = Cover::FromPaint({0, 0, 0, 1}, 480);
    const auto sand = Cover::FromPaint({1, 0, 0, 1}, 110);
    const auto rock = Cover::FromPaint({1, 0, 0, 1}, 1120);
    assert(rock.Resistance(60) == 0 && grass.Resistance(60) > 0 &&
           sand.Resistance(60) > grass.Resistance(60));
    assert(sand.Rebound() < grass.Rebound() && grass.Rebound() < rock.Rebound());
    assert(sand.LandingLoss(0) == 0 && sand.LandingLoss(8) > grass.LandingLoss(8) &&
           grass.LandingLoss(8) > rock.LandingLoss(8));
    auto paint = [](float, float z) { return glm::vec4(z < -940 ? 1.f : 0.f, 0, 0, 1); };
    bool done = false, compressedSand = false;
    int cuts = 0, splashes = 0;
    float air = 0;
    for (int tick = 0; tick < 120 * 90 && !done; ++tick) {
        done = run.Step(ground, paint);
        for (auto& body : run.bodies)
            if (body.pendingSplash) {
                ++splashes;
                body.pendingSplash = false;
            }
        if (tick == 30 || tick == 60) {
            const auto prior = run.Frame(0, 16.f / 9, ground);
            const bool wide = run.TogglePanorama();
            const auto current = run.Frame(0, 16.f / 9, ground);
            assert(current.cut && wide == (tick == 30) && run.Shot() == "Follow");
            assert((glm::length(current.eye - current.target) >
                    glm::length(prior.eye - prior.target)) == wide);
        }
        if (tick == 360)
            assert(run.motion.speed > 0 && run.motion.speed < 3);
        if (run.station > 950 && run.station < run.length && run.bodies[1].penetration > 0)
            compressedSand = true;
        air = std::max(air, run.motion.airHeight);
        const auto frame = run.Frame(app::bistro::SnowRun::Step, 16.f / 9, ground);
        cuts += frame.cut;
        assert(frame.eye.y >= run.Height(frame.eye.x, frame.eye.z, ground));
        for (size_t i = 0; i < run.subjects.size(); ++i) {
            const auto& ball = run.subjects[i];
            assert(ball.center.y >= ground(ball.center.x, ball.center.z) - .05f);
            assert(std::abs(glm::length(run.bodies[i].rotation) - 1) < 1.e-4f);
            for (size_t j = 0; j < i; ++j)
                assert(glm::distance(ball.center, run.subjects[j].center) + .02f >=
                       run.group[i].radius + run.group[j].radius);
        }
    }
    std::fprintf(stderr,
                 "descent station=%.2f water=%d cuts=%d air=%.2f y=%.2f\n",
                 run.station,
                 int(run.motion.arrived),
                 cuts,
                 air,
                 run.subjects[1].center.y);
    assert(done && run.motion.arrived && run.station >= run.length && air > 1);
    assert(run.impacts > 0 && size_t(splashes) == run.group.size());
    assert(cuts == 2 && run.Shot() == "Finish" && compressedSand);
    for (int i : {4, 5})
        assert(run.bodies[i].roll > 0 && run.group[i].Bound() > run.group[i].radius);
    for (const auto& body : run.bodies)
        assert(body.waterAge > 0 && !body.tick.half);
    run.Reset();
    run.Step(ground, paint);
    assert(run.station == 24 && !run.motion.arrived && run.Shot() == "Follow" && run.impacts == 0);
    assert(run.Frame(0, 1, ground).cut);

    // A cove reaches the left lane before the nominal finish. A dry
    // headland still supports the right lane just beyond it.
    auto shore = [](float x, float) { return x < 0 ? 28.f : 29.05f; };
    for (float distance : {run.length - 30.f, run.length + 30.f}) {
        run.Reset();
        run.station = distance;
        run.Step(shore, paint);
        run.Step(shore, paint);
        assert(run.bodies[0].pendingSplash && run.bodies[0].waterAge > 0);
        assert(!run.bodies[2].pendingSplash && run.bodies[2].waterAge < 0);
        assert(!run.motion.arrived);
    }
}

static void TestTickLod() {
    app::TickLod even, odd;
    for (unsigned tick = 0; tick < 120; ++tick) {
        const auto a = even.Advance(tick, 0, 110 * 110, 100);
        const auto b = odd.Advance(tick, 1, 110 * 110, 100);
        assert((a > 0) != (b > 0));
        if (tick)
            assert(a + b == 2);
    }
    // The full and half bands overlap. Crossing the near edge must
    // consume the last deferred tick regardless of the stagger phase.
    assert(even.Advance(120, 0, 90 * 90, 100) == 2 && even.half);
    assert(even.Advance(121, 0, 90 * 90, 100) == 0);
    assert(even.Advance(122, 0, 79 * 79, 100) == 2 && !even.half);
    assert(even.Advance(123, 0, 90 * 90, 100) == 1 && !even.half);
    assert(even.Advance(124, 0, 150 * 150, 0) == 1 && !even.half);
}

int main() {
    TestTickLod();
    TestDescent();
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

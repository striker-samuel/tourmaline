// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Particles/motion_asset.h>
#include <array>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <stdexcept>
using namespace tour::motion;
static void check(bool valid, const char* why) {
    if (!valid)
        throw std::runtime_error(why);
}
int main() try {
    auto p = Program::preset(Kernel::Wall);
    auto wallPlan = compile("assembly", 2, p);
    check(wallPlan && wallPlan.kernel == Kernel::Wall, "wall compiler");
    auto invalid = [&](Program bad, const char* why) {
        auto result = compile("assembly", 2, bad);
        check(!result && result.error.find("assembly sink 2 node ") == 0, why);
    };
    auto bad = p;
    bad.schema = 2;
    invalid(bad, "version");
    bad = p;
    bad.values[4] = 0;
    invalid(bad, "settle");
    bad = p;
    bad.values[3] = NAN;
    invalid(bad, "delay");
    bad = p;
    bad.graph.links[2].output = "bad";
    invalid(bad, "plug");
    bad = p;
    bad.graph.links[2].from = 4;
    invalid(bad, "cycle");
    bad = p;
    bad.graph.links[7] = {7, 2, 3, "out", "in"};
    invalid(bad, "second writer");
    bad = p;
    bad.graph.links.erase(1);
    invalid(bad, "missing provider");
    bad = p;
    bad.target.clear();
    invalid(bad, "missing binding");
    bad = p;
    bad.graph.nodes[1].type = "user.shader";
    invalid(bad, "unknown op");
    bad = p;
    bad.add(6, "draw.mesh");
    invalid(bad, "duplicate output");
    bad = p;
    bad.add(6, "scatter.sphere", 3);
    bad.values[4] = 2;
    auto tuned = compile("assembly", 2, bad);
    check(tuned && tuned.key == wallPlan.key && tuned.order.size() == 5 && tuned.params.settle == 2,
          "constant fold/DCE");
    auto fracture = compile("break", 8, Program::preset(Kernel::Fracture));
    auto follow = compile("source", 5, Program::preset(Kernel::Surface));
    check(fracture && follow && follow.key != fracture.key && follow.key != wallPlan.key,
          "kernel split");

    for (auto count : {1u, 3u, 15u, 256u, 373u, 65535u, 65536u}) {
        auto parts = tour::motion::fracture(count, 7);
        check(parts.size() == count, "fracture count");
        double area = 0;
        for (auto& q : parts) {
            auto triangle = [&](glm::dvec2 a, glm::dvec2 b, glm::dvec2 c) {
                auto u = b - a, v = c - a;
                double twice = u.x * v.y - u.y * v.x;
                check(twice > 0, "folded shard");
                area += .5 * twice;
            };
            glm::dvec2 tl(q.top), tr(q.top.z, q.top.w), bl(q.bottom), br(q.bottom.z, q.bottom.w);
            triangle(tl, tr, br);
            triangle(br, bl, tl);
        }
        check(std::abs(area - 1) < 1e-8, "incomplete screen");
    }
    auto quarters = fixture(fracture);
    check(quarters.validate().empty(), "fracture binding");
    quarters.shards[0].top.x = -.1f;
    check(!quarters.validate().empty(), "fracture uv");
    auto params = wallPlan.params;
    auto targets = wall(params.count, 16);
    check(targets.size() == 256 && params.lifeTicks == 300, "wall dimensions");
    std::set<std::pair<float, float>> centers;
    float worst = 0;
    for (uint32_t i = 0; i < targets.size(); ++i) {
        auto t = targets[i];
        glm::vec3 rest(t.positionRow);
        centers.emplace(rest.x, rest.y);
        auto s = wallPose(params, t, i, 0);
        auto r = glm::length(s.position - rest);
        check(s.velocity == glm::vec3(0) && r > 0 && r <= 3, "scatter extent");
        check(s.position == wallPose(params, t, i, 0).position, "restart");
        for (uint32_t tick = 1; tick <= 120; ++tick) {
            float d = glm::length(wallPose(params, t, i, tick).position - rest);
            check(d <= r + 2e-6f, "monotone approach");
            if (tick <= 2 * (i / 16))
                check(d == r, "hold until row start");
            r = d;
        }
        worst = std::max(worst, r);
    }
    check(centers.size() == 256 && worst < 0.01f, "wall alignment at 2s");
    check(std::abs(targets.front().positionRow.x + 2.4f) < 1e-6f, "first slot");
    Translation s{{1, 2, 3}, {-0.1f, 0.2f, 2}};
    spring(s, {}, 0.5f, 0);
    check(s.position.z == 3 && s.velocity.z == 2, "zero time");
    spring(s, {}, 0.5f, 0.011f);
    check(std::abs(s.position.z - (3 + 38 * 0.011) * std::exp(-12 * 0.011)) < 1e-6 &&
              std::abs(s.velocity.z - (2 - 12 * 38 * 0.011) * std::exp(-12 * 0.011)) < 1e-6,
          "partial tick");
    std::array<Request, 3> pending{};
    pending[0].event.instance = 2;
    pending[0].count = 22;
    pending[1].event.instance = 1;
    pending[1].count = 256;
    pending[2] = pending[1];
    auto grants = reserve(pending, 200);
    check(grants.size() == 2 && grants[0].first == 0 && grants[0].count == 200 &&
              !grants[0].complete() && grants[0].asked - grants[0].count == 56 && !grants[1].count,
          "stable partial burst");
    check(reserve(pending, 278)[1].complete(), "strict full burst");

    glm::vec3 vertices[] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 3, 0}};
    uint32_t indices[] = {0, 0, 1, 0, 1, 2, 0, 1, 3};
    auto mesh = surface(vertices, indices, 7);
    check(mesh && mesh.triangles.size() == 2 && mesh.triangles[0].indices.w == 1 &&
              mesh.triangles[0].aCdf.w == 0.25f,
          "degenerate triangle filtered");
    check(!surface(vertices, std::span(indices).first(3), 7), "empty area");
    indices[2] = 4;
    check(!surface(vertices, indices, 7), "invalid index");
    int first = 0;
    for (uint32_t i = 0; i < 65536; ++i) {
        auto a = attach(mesh, 42, i);
        first += a.triangle == 0;
        check(a.topology == 7 && a.triangle < 2 &&
                  std::abs(glm::dot(a.weights, glm::vec3(1)) - 1) < 1e-6f &&
                  glm::all(glm::greaterThanEqual(a.weights, glm::vec3(0))),
              "barycentric");
    }
    check(std::abs(first - 16384) < 400, "area weights");
    auto a = attach(mesh, 5, 0);
    auto& t = mesh.triangles[a.triangle];
    Tracker tracker;
    auto step = [&](const glm::mat4& m) { tracker.tick(&mesh, a, m, 0.1f, 2, false); };
    for (int tick = 0; tick < 75; ++tick) {
        auto m = glm::rotate(glm::translate(glm::mat4(1), {float(tick) / 30, 0, 0}),
                             tick * 0.4f,
                             glm::vec3(0, 0, 1));
        m[0] = -m[0]; // mirrored
        step(m);
        auto expected = glm::vec3(m * glm::vec4(a.weights.y, a.weights.z * t.c.y, -0.1f, 1));
        check(glm::length(expected - tracker.state.position) < 0.001f &&
                  glm::length(tracker.state.velocity) < 2.00001f,
              "moving mirrored source");
        if (!tick)
            check(tracker.state.velocity == glm::vec3(0), "first sample");
    }
    step(glm::mat4(1));
    step(glm::mat4(1));
    check(tracker.state.velocity == glm::vec3(0), "paused");
    step(glm::translate(glm::mat4(1), {1, 0, 0}));
    auto before = tracker.state;
    auto removal = tracker;
    removal.tick(nullptr, a, {}, 0.1f, 2, false);
    check(removal.released && removal.state.position == before.position, "removed source");
    ++mesh.topology;
    step(glm::mat4(1));
    check(tracker.released && tracker.state.position == before.position, "invalidated source");
    --mesh.topology;
    step(glm::mat4(1));
    check(tracker.state.position == before.position + before.velocity / 60.f, "independent coast");
    std::cout << "256 targets, 200 granted under pressure, 56 omitted. Worst error at 2s " << worst
              << " m. Area fraction " << first / 65536.0 << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

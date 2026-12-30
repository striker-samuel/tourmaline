// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Particles/effect_document.h>
#include <Engine/Particles/effect_plan.h>
#include <Engine/Particles/effect_player.h>
#include <Engine/Renderer/mesh.h>
#include <array>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <stdexcept>
using namespace tour::motion;
static void check(bool valid, const char* why) {
    if (!valid)
        throw std::runtime_error(why);
}
static void TestCookedEffect() {
    EffectDocument doc;
    auto& g = doc.graph;
    g = tour::Graph::Default();
    g.topology.nodes.at(1) = tour::Graph::MakeNode(1, origin);
    g.attrs.at(2).rate = 24;
    for (uint32_t sink = 3; sink <= 6; ++sink) {
        g.topology.nodes[sink] = tour::Graph::MakeNode(sink, tour::kEmitter);
        g.attrs[sink] = {};
        if (sink == 6) {
            g.attrs[sink].renderMode = tour::kMeshRender;
            g.attrs[sink].meshId = 3;
        } else
            g.programs[sink] = Program::preset(Kernel(sink - 2));
        check(g.Connect(1, sink) != 0, "source connection");
    }
    for (auto& [id, node] : g.topology.nodes)
        doc.layout[id] = {float(id) * 80, 0};
    std::string err;
    std::vector<uint8_t> bytes, again;
    auto text = serialize(doc);
    check(cookEffect("mixed", text, bytes, err) && cookEffect("mixed", text, again, err) &&
              again == bytes,
          "stable cook");
    EffectPlan fx;
    check(decodeEffect(bytes, fx, err) && fx.sinks.size() == 5 && err.empty(), "mixed decode");
    auto rev = fx.revision;
    auto flex = doc;
    flex.graph.programs.at(4).target = skinnedPanel;
    EffectPlan skin;
    check(cookEffect("mixed", serialize(flex), again, err) && decodeEffect(again, skin, err) &&
              skin.sinks[2].binding->source.triangles.size() == 4 &&
              skin.sinks[2].binding->plan.key == fx.sinks[2].binding->plan.key &&
              skin.sinks[2].binding->plan.target == skinnedPanel && skin.revision != rev,
          "cooked skin uses the surface kernel");
    check(fx.sinks[1].binding->targets.size() == 256 &&
              fx.sinks[2].binding->source.triangles.size() == 2 &&
              fx.sinks[3].binding->shards.size() == 256,
          "compiled data");
    for (size_t n = 0; n < bytes.size(); n += 127)
        check(!decodeEffect(std::span<const uint8_t>(bytes).first(n), fx, err) &&
                  fx.revision == rev,
              "truncated plan replaced active revision");
    again[3] ^= 1;
    check(!decodeEffect(again, fx, err), "wrong payload version");
    bytes.push_back(4);
    check(!decodeEffect(bytes, fx, err) && fx.sinks.size() == 5, "trailing bytes");
    std::array<Override, 1> local{{{.sink = 2, .rate = 12.f}}};
    auto first = bindEffect(fx, {0, 1, 1});
    auto second = bindEffect(fx, {3, 2, 1}, {}, local);
    auto torches = [&](glm::vec3 tint) {
        check(first.rows.ok && second.rows.ok && first.rows.emitters.size() == 1 &&
                  second.rows.emitters.size() == 1,
              "torch instances");
        auto a = first.rows.emitters.front(), b = second.rows.emitters.front();
        check(a.life.z == 24 && b.life.z == 12 && a.position.y == 1 && b.position.x == 3 &&
                  glm::vec3(a.color) == tint && a.color == b.color,
              "two independent instances");
    };
    torches(g.attrs.at(2).color);
    EffectPlayer player;
    check(!player.hasSprites() && !player.hasMeshes() && player.instances().empty(), "disabled");
    check(player.play(fx, Launch{22, 1, {3, 2, 1}}, err, {}, local) &&
              player.play(fx, Launch{11, 1, {0, 1, 1}}, err),
          "two torches");
    check(!player.play(fx, Launch{22, 1}, err) && !player.play(fx, Launch{11, 0}, err),
          "stale events");
    std::vector<smvk::ParticleEmitterGpu> sprites(1);
    player.appendSprites(sprites, 3);
    check(sprites.size() == 3 && sprites.front().tail.x == 0 && sprites[1].life.z == 24 &&
              sprites[2].life.z == 12 && sprites[2].position.x == 3 &&
              sprites[1].tail.x != sprites[2].tail.x,
          "retained external emitter and stable instance order");
    std::vector<smvk::MeshParticleEmitterGpu> meshes;
    player.appendMeshes(meshes, 2, 3);
    check(meshes.empty() && !player.inspect(22)->warning.empty(), "reject unavailable mesh bin");
    player.appendMeshes(meshes, 1, 4);
    check(meshes.size() == 1 && player.inspect(11)->meshes == 1 && player.inspect(22)->meshes == 0,
          "mesh budget");
    for (int i = 0; i < 240; ++i)
        player.advance(1. / 120.);
    player.advance(0);
    player.advance(-1);
    check(player.tick() == 120 && player.stop(11, 1) && !player.stop(11, 1), "advance and stop");
    auto owner = sprites.back().tail.x;
    sprites.clear();
    player.appendSprites(sprites, 2);
    check(sprites.size() == 1 && sprites[0].tail.x == owner, "unchanged identity");
    check(first.rows.meshEmitters.size() == 1 && first.rows.meshEmitters[0].life.w == 3 &&
              first.bursts.size() == 3 && second.bursts.at(3) == first.bursts.at(3),
          "shared geometry");
    g.attrs.at(2).color = {.1f, .2f, .3f};
    check(cookEffect("mixed", serialize(doc), bytes, err) && decodeEffect(bytes, fx, err) &&
              fx.revision != rev,
          "reload");
    first = bindEffect(fx, {0, 1, 1});
    second = bindEffect(fx, {3, 2, 1}, {}, local);
    torches(g.attrs.at(2).color);
    second = bindEffect(fx, {3, 2, 1});
    check(second.rows.emitters.front().life.z == 24, "reverted rate");
    local[0].sink = 3;
    check(!bindEffect(fx, {}, {}, local).rows.ok, "wrong override type");
    local[0] = {.sink = 3, .binding = first.bursts.at(4)};
    check(!bindEffect(fx, {}, {}, local).rows.ok, "mismatched resource");
    auto reduced = bindEffect(fx, {}, {}, {}, 2);
    check(reduced.rows.ok && reduced.bursts.size() == 1 && reduced.bursts.contains(3) &&
              !reduced.rows.warning.empty(),
          "deterministic sink limit");
    auto filter = g.AddFilter();
    doc.layout[filter] = {0, 100};
    g.attrs.at(filter).minY = 5;
    g.topology.links.clear();
    g.topology.nodes.at(1) = tour::Graph::MakeNode(1, tour::kHeightfield);
    check(g.Connect(1, filter, "points") != 0, "height source");
    for (uint32_t i = 2; i <= 6; ++i)
        check(g.Connect(filter, i) != 0, "height sink");
    check(cookEffect("heights", serialize(doc), bytes, err) && decodeEffect(bytes, fx, err),
          "height cook");
    check(!bindEffect(fx, {}).rows.ok, "missing world provider");
    unsigned calls = 0;
    auto filtered = bindEffect(
        fx,
        {},
        [&](const std::string& kind, int selector, std::vector<tour::Point>& pts, std::string&) {
            ++calls;
            pts = {{{0, 1, 0}}, {{0, 5, 0}}};
            return kind == tour::kHeightfield && selector == -1;
        });
    check(calls == 1 && filtered.rows.ok && filtered.rows.emitters.size() == 1 &&
              filtered.rows.origins.at(4).position.y == 5,
          "shared source and height gate");
    g.programs.at(3).target = "absent";
    check(!cookEffect("bad", serialize(doc), bytes, err) &&
              err.find("bad sink 3") != std::string::npos,
          "missing provider diagnostic");
}
int main() try {
    TestCookedEffect();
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
    auto quarters = builtInBinding(fracture);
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
    // Independent analytic two-joint reference, including zero and
    // unnormalized weights. Palette samples are independent of rendering.
    const glm::vec3 bind[] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    const tour::PackedSkinInfluences weights[] = {{7, 0}, {0x100, 0x0301}, {1, 1}};
    const glm::mat4 palette[] = {glm::mat4(1), glm::translate(glm::mat4(1), {0, 0, 2})};
    glm::vec4 pose[3];
    check(!skinSurface(bind, weights, std::span(palette).first(1), pose) &&
              !skinSurface(bind, weights, palette, std::span(pose).first(2)) &&
              skinSurface(bind, weights, palette, pose) && pose[0] == glm::vec4(0, 0, 0, 1) &&
              pose[1] == glm::vec4(1, 0, 1.5f, 1) && pose[2] == glm::vec4(0, 1, 2, 1),
          "packed skin contract");
    const uint32_t face[] = {0, 1, 2};
    const auto cloth = surface(bind, face, 11);
    const Attachment bary{11, 0, {.25f, .5f, .25f}};
    Tracker skinTracker;
    auto advanceSkin = [&](std::span<const glm::vec4> positions) {
        skinTracker.tick(&cloth, bary, glm::mat4(1), .2f, 4.f, false, positions);
    };
    advanceSkin(pose);
    auto point = glm::vec3(.5f, .25f, 1.25f) + .2f * glm::normalize(glm::vec3(-1.5f, -2.f, 1.f));
    check(skinTracker.valid && glm::distance(skinTracker.state.position, point) < 1e-5f,
          "deformed normal");
    auto prior = skinTracker;
    advanceSkin({});
    check(skinTracker.released && skinTracker.state.position == prior.state.position,
          "missing stream");
    skinTracker = prior;
    advanceSkin(std::span(pose).first(2));
    check(skinTracker.released, "short stream");
    skinTracker = prior;
    pose[2] = pose[1];
    advanceSkin(pose);
    check(skinTracker.released && skinTracker.state.position == prior.state.position,
          "collapsed face");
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

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Renderer/gpu_scene_leaf_bake.h>
#include <iostream>

using namespace tour::gpu_scene::leaf_bake;
int main() {
    unsigned failures = 0;
    const auto check = [&](bool ok, const char* name) {
        if (!ok) { std::cerr << name << '\n'; ++failures; }
    };
    std::vector<Member> input{{0, {{-5,0,0},{-4,1,1}}}, {1, {{4,0,0},{5,1,1}}},
                              {2, {{-3,0,0},{-2,1,1}}}, {3, {{6,0,0},{7,1,1}}}};
    const Wall wall{0, 0, {-1,-1}, {2,2}};
    Data d, parsed, reordered;
    check(Build(input, 4, 42, d, std::span(&wall,1), 2), "build");
    check(d.leaves.size() == 2 && d.hidden.size() == 2, "adaptive leaf / proven PVS");
    check(!PotentiallyVisible(d, {-4,0.5,0.5}, 1, true), "certified occlusion");
    check(PotentiallyVisible(d, {-4,0.5,0.5}, 1, false), "untrusted fallback");
    check(PotentiallyVisible(d, {0,0,0}, 1, true), "outside source fallback");
    check(PotentiallyVisible(d, {-4,0.5,0.5}, 0, true), "self visible");
    auto bytes = Pack(d);
    check(Parse(bytes, parsed) && Pack(parsed) == bytes, "round trip");
    std::reverse(input.begin(), input.end());
    check(Build(input, 4, 42, reordered, std::span(&wall,1), 2) &&
          Pack(reordered) == bytes, "deterministic permutation");
    bytes.pop_back();
    check(!Parse(bytes, parsed) && parsed.leaves.empty(), "truncated fails closed");
    check(Build(input, 4, 42, d, {}, 2) && d.hidden.empty(), "no certificate all visible");
    const Wall hole{0, 0, {-1,-1}, {0.5,2}};
    check(Build(input, 4, 42, d, std::span(&hole,1), 2) && d.hidden.empty(),
          "partial occluder cannot reject");
    input[0].bounds.lo[0] = std::numeric_limits<double>::quiet_NaN();
    check(!Build(input, 4, 42, d) && d.leaves.empty(), "nonfinite rejected");
    check(Build({}, 0, 0, d) && Parse(Pack(d), parsed), "empty scene");
    return failures ? 1 : 0;
}

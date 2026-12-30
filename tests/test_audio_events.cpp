// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "audio/GraphEvents.h"
#include <cstdio>
#include <limits>

namespace {
int checks = 0, failures = 0;
void Check(bool ok, const char* name) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", name);
    }
}
} // namespace

int main() {
    using namespace app::audio;
    EventTrace history;
    TraceEntry entry{};
    Check(!history.read(0, entry), "empty trace");
    char label[] = "Rock";
    history.record(Operation::Switch, Outcome::Accepted, "Surface", label);
    label[0] = 'X';
    Check(history.read(0, entry) && std::string(entry.value) == "Rock", "copy borrowed name");
    history.record(Operation::Post, Outcome::NoRoute, std::string(90, 'a').c_str());
    Check(history.read(0, entry) && entry.truncated && entry.name[63] == 0, "bounded trace");
    for (size_t i = 0; i < EventTrace::capacity; ++i)
        history.record(Operation::Stop, Outcome::Accepted);
    Check(history.size() == EventTrace::capacity && history.rejected() == 1 &&
          history.total() == EventTrace::capacity + 2, "counters survive wrap");
    Check(history.read(0, entry) && entry.serial == history.total() && !entry.truncated &&
          !entry.value[0] && history.read(history.size() - 1, entry) && entry.serial == 3 &&
          !history.read(history.size(), entry), "newest first, cleared recycled slots");

    tour::AudioGraphDoc doc;
    std::string err;
    Check(tour::ParseAudioGraphText(R"(version 1
node -name "bed" -type source -sound "bed.wav"
node -name "bus" -type gain
connect -from "bed" -to "bus"
connect -from "bus" -to "output"
param -name "level" -node "bus" -field gain
param -name "dry" -node "bed" -field gain
cue -name "a"
start -node "bed" -t 0
cue -name "b"
start -node "bed" -t 0
cue -name "c"
start -node "bed" -t 0
)", doc, err), "parse real graph");
    if (failures) {
        std::puts(err.c_str());
        return 1;
    }
    const char* all[] = {"a", "b", "c"};
    Route routes[] = {
        {"Step", "Floor", "", all, 1},
        {"Step", "Floor", "Rock", all + 1, 2, Selection::Sequence, 0.25f},
        {"Step", "Floor", "Ice", all + 2, 1},
        {"Hit", "", "", all, 3, Selection::RandomNoRepeat},
        {"Slide", "Floor", "Ice", all, 1},
    };
    Point up[] = {{0, 0}, {2, 1}, {10, 0.5f}};
    Point down[] = {{0, 1}, {2, 0}};
    Curve curves[] = {{"Speed", "level", up, 3}, {"Speed", "dry", down, 2}};
    Profile profile{"player", 1, routes, 5, curves, 2};
    Program a, b;
    Check(a.bind(profile, doc, 42, err) && b.bind(profile, doc, 42, err), "bind");
    Dispatch d{}, other{};
    Check(!a.resolve(nullptr, d) && !a.resolve("missing", d), "bad event");
    Check(!a.resolve("Slide", d) && a.resolve("Step", d) && d.cue == 0, "fallback");
    Check(a.setSwitch("Floor", "Rock") && !a.setSwitch("Floor", "Air"), "reject unknown");
    Check(a.resolve("Step", d) && d.cue == 1 && d.fadeSeconds == 0.25f, "switch and fade");
    Check(b.resolve("Step", d) && d.cue == 0, "isolated switch");
    Check(a.setSwitch("Floor", "Ice") && a.resolve("Slide", d), "shared group");
    Check(a.setSwitch("Floor", "Rock") && !a.resolve("Slide", d) &&
          a.resolve("Step", d) && d.cue == 2, "independent case cursors");
    Check(a.resolve("Step", d) && d.cue == 1, "wrap");
    uint32_t last = UINT32_MAX;
    for (int i = 0; i < 128; ++i) {
        Check(a.resolve("Hit", d) && b.resolve("Hit", other) && d.cue == other.cue &&
              d.cue != last && d.cue < 3, "seeded nonrepeat");
        last = d.cue;
    }
    float values[2]{};
    int writes = 0;
    auto write = [&](uint32_t id, float v) { values[id] = v; ++writes; };
    Check(a.apply("Speed", 1, write) && writes == 2 && values[0] == 0.5f &&
          values[1] == 0.5f, "fan out");
    Check(a.apply("Speed", 6, write) && values[0] == 0.75f && values[1] == 0, "second segment");
    Check(a.apply("Speed", -1, write) && values[0] == 0 && values[1] == 1, "low clamp");
    Check(a.apply("Speed", 11, write) && values[0] == 0.5f, "high clamp");
    const float nan = std::numeric_limits<float>::quiet_NaN();
    Check(!a.apply("Speed", nan, write) && !a.apply("?", 1, write) && writes == 8, "no writes");
    up[1].input = 0;
    Check(!a.bind(profile, doc, 1, err), "unordered curve");
    up[1].input = 2;
    curves[1].parameter = "level";
    Check(!a.bind(profile, doc, 1, err), "conflicting control target");
    curves[1].parameter = "missing";
    Check(!a.bind(profile, doc, 1, err), "unknown parameter");
    curves[1].parameter = "dry";
    all[2] = "b";
    Check(!a.bind(profile, doc, 1, err), "duplicate random choice");
    all[2] = "unknown";
    Check(!a.bind(profile, doc, 1, err) && err.find("unknown") != std::string::npos, "bad cue");
    all[2] = "c";
    routes[1].fadeSeconds = nan;
    Check(!a.bind(profile, doc, 1, err), "bad fade");
    routes[1].fadeSeconds = 0;
    routes[1].value = "Ice";
    Check(!a.bind(profile, doc, 1, err), "ambiguous route");
    Check(a.resolve("Step", d) && d.cue == 2 && d.fadeSeconds == 0.25f, "rollback and ownership");
    uint32_t weights[] = {8, 1, 1};
    Route weighted{"Hit", "", "", all, 3, Selection::Weighted, 0.1f, weights, 3};
    Profile hits{"player", 1, &weighted, 1};
    Check(a.bind(hits, doc, 42, err) && b.bind(hits, doc, 42, err), "weighted bind");
    weights[0] = 1; // bound programs own the original ratios
    int heavy = 0;
    bool same = true;
    for (int i = 0; i < 4096; ++i) {
        same &= a.resolve("Hit", d) && b.resolve("Hit", other) && d.cue == other.cue &&
                d.cue < 3 && d.fadeSeconds == 0.1f;
        heavy += d.cue == 0;
    }
    Check(same && heavy > 3000 && heavy < 3500, "seeded 8:1:1 draws with replacement");

    weighted.selection = Selection::WeightedNoRepeat;
    weights[0] = UINT32_MAX - 2;
    Check(a.bind(hits, doc, 12, err), "maximum total weight");
    last = UINT32_MAX;
    bool distinct = true;
    for (int i = 0; i < 128; ++i) {
        distinct &= a.resolve("Hit", d) && d.cue != last && d.cue < 3;
        last = d.cue;
    }
    Check(distinct, "dominant weight excluded without redraw");
    weights[0] = UINT32_MAX;
    Check(!a.bind(hits, doc, 12, err), "weight sum overflow");
    weights[0] = 0;
    Check(!a.bind(hits, doc, 12, err), "zero weight");
    weights[0] = 1;
    weighted.weightCount = 2;
    Check(!a.bind(hits, doc, 12, err), "wrong weight count");
    weighted.weightCount = 3;
    weighted.weights = nullptr;
    Check(!a.bind(hits, doc, 12, err), "missing weights");
    weighted.weights = weights;
    weighted.selection = Selection::Sequence;
    Check(!a.bind(hits, doc, 12, err), "weights on sequence");
    Check(a.resolve("Hit", d) && d.cue != last, "failed rebind preserves weighted history");
    weighted.selection = Selection::WeightedNoRepeat;
    weighted.weightCount = weighted.count = 1;
    Check(a.bind(hits, doc, 12, err) && a.resolve("Hit", d) && a.resolve("Hit", d) &&
          d.cue == 0, "one weighted cue can repeat");

    std::printf("checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}

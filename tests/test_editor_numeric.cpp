// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// CPU-only inspector regression: zero scale must remain editable without
// creating a NaN transform, including when loading an already bad matrix.
// editor_transform_trs.h pulls glm/gtx/matrix_decompose (experimental
// extension) - the editor targets define GLM_ENABLE_EXPERIMENTAL; this
// standalone test target must spell it before the include chain.
#define GLM_ENABLE_EXPERIMENTAL
#include "editor_gizmo_rotation.h"
#include "editor_gizmo_transform.h"
#include "editor_ground.h"
#include "editor_isolate_visibility.h"
#include "editor_numeric.h"
#include "editor_project_box.h"
#include "editor_transform_trs.h"

#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <limits>

namespace {
int failures = 0;
void Check(bool ok, const char* name) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL " << name << "\n";
    } else
        std::cout << "PASS " << name << "\n";
}

glm::mat4 Compose(const glm::vec3& t, const glm::vec3& r, const glm::vec3& s) {
    glm::mat4 m(1.0f);
    m = glm::translate(m, t);
    m = glm::rotate(m, glm::radians(r.z), glm::vec3(0, 0, 1));
    m = glm::rotate(m, glm::radians(r.y), glm::vec3(0, 1, 0));
    m = glm::rotate(m, glm::radians(r.x), glm::vec3(1, 0, 0));
    return glm::scale(m, s);
}
bool Near(float x, float y) {
    return std::abs(x - y) < 0.001f;
}
} // namespace

int main() {
    {
        editor::ContactBudget budget;
        budget.vertices = 8;
        budget.indices = 9;
        std::vector<size_t> seen;
        const auto inspect = [&](size_t i) -> const char* {
            seen.push_back(i);
            return nullptr;
        };
        const uint32_t list[] = {2, 3, 1, 1, 3, 4};
        Check(!budget.Visit(5, list, inspect) && seen == std::vector<size_t>{2, 3, 1, 4},
              "contact ignores unused vertices and visits referenced vertices once");
        seen.clear();
        Check(!budget.Visit(3, {}, inspect) && seen == std::vector<size_t>{0, 1, 2},
              "contact visits unindexed triangles");
        Check(budget.Visit(3, {}, inspect) && seen.size() == 3,
              "contact budget spans the full selection");
        editor::ContactBudget invalid;
        Check(invalid.Visit(4, list, inspect) && invalid.Visit(4, {}, inspect) &&
                  invalid.Visit(0, {}, inspect),
              "contact rejects out of range indices and incomplete triangles");
        invalid.indices = 3;
        Check(invalid.Visit(5, list, inspect) != nullptr, "contact bounds repeated index work");
        Check(
            invalid.Visit(
                3, {}, [](size_t i) -> const char* { return i == 1 ? "outside_map" : nullptr; }) !=
                nullptr,
            "contact fails on any out of bounds vertex");
    }
    {
        using editor::picking::ProjectBox;
        using Clip = editor::picking::ProjectedBox::Clip;
        // Reversed Z, near 1 m and far 10 m. Y orientation cannot affect
        // these symmetric boxes.
        const auto vp = glm::perspectiveRH_ZO(glm::radians(90.f), 1.f, 10.f, 1.f);
        const auto depth = [&](float back, float front) {
            return ProjectBox(vp, {-.5f, -.75f, back}, {.5f, .75f, front});
        };
        const auto inside = depth(-4, -2);
        Check(inside.clip == Clip::Inside &&
                  glm::length(inside.lo - glm::vec2(.375f, .3125f)) < 1e-5f &&
                  glm::length(inside.hi - glm::vec2(.625f, .6875f)) < 1e-5f,
              "marquee.inside");
        Check(depth(-16, -11).clip == Clip::Far && depth(-.9f, -.1f).clip == Clip::Near &&
                  depth(1, 2).clip == Clip::Behind,
              "marquee.reject-depth");
        const auto crossing = depth(-14, 2);
        Check(crossing.clip == Clip::Partial &&
                  glm::length(crossing.lo - glm::vec2(.25f, .125f)) < 1e-5f &&
                  glm::length(crossing.hi - glm::vec2(.75f, .875f)) < 1e-5f,
              "marquee.clip-both-depth-planes-without-any-original-corners");
        const auto partial = ProjectBox(vp, {-4, -.25f, -3}, {1, .25f, -2});
        Check(partial.clip == Clip::Partial && partial.lo.x == 0.f &&
                  std::abs(partial.hi.x - .75f) < 1e-5f,
              "marquee.clip-side");
        Check(ProjectBox(vp, {9, 1, -2}, {10, 2, -1}).clip == Clip::Outside, "marquee.offscreen");
        const auto flat = glm::orthoRH_ZO(-2.f, 2.f, -2.f, 2.f, 10.f, 1.f);
        Check(ProjectBox(flat, {-1, -1, -17}, {1, 1, -11}).clip == Clip::Far &&
                  ProjectBox(flat, {-1, -1, -3}, {1, 1, 1}).clip == Clip::Partial,
              "marquee.ortho-depth");
        const auto point = ProjectBox(vp, {0, 0, -2}, {0, 0, -2});
        Check(point.clip == Clip::Inside && point.lo == point.hi, "marquee.locator");
        auto invalid = vp;
        invalid[0][0] = std::numeric_limits<float>::quiet_NaN();
        Check(ProjectBox(invalid, {0, 0, -2}, {1, 1, -1}).clip == Clip::Invalid &&
                  ProjectBox(vp, {1, 1, -2}, {0, 0, -1}).clip == Clip::Invalid,
              "marquee.invalid");
    }
    using editor::transform::Finite;
    const glm::vec3 originalT(3, -2, 7);
    const glm::vec3 originalR(15, 25, 30);
    for (const glm::vec3 originalS : {glm::vec3(0, 2, 3),
                                      glm::vec3(2, 0, 3),
                                      glm::vec3(2, 3, 0),
                                      glm::vec3(0, 0, 3),
                                      glm::vec3(0, 0, 0)}) {
        const glm::mat4 before = Compose(originalT, originalR, originalS);
        glm::vec3 t, r, s;
        editor::transform::ReadLocalTRS(before, t, r, s);
        Check(Finite(t) && Finite(r) && Finite(s), "zero scale decomposes to finite TRS");
        Check(Near(t.x, 3) && Near(t.y, -2) && Near(t.z, 7), "translation retained");
        Check(Near(s.x, originalS.x) && Near(s.y, originalS.y) && Near(s.z, originalS.z),
              "zero scale retained");
        const glm::mat4 roundTrip = Compose(t, r, s);
        Check(Finite(roundTrip), "singular transform round-trip stays finite");
        const glm::mat4 restored = Compose(t, r, glm::vec3(1, 2, 3));
        Check(Finite(restored), "scale can be edited back from zero");
        if (Near(originalS.x, 0) && Near(originalS.y, 2) && Near(originalS.z, 3))
            Check(Near(roundTrip[1][0], before[1][0]) && Near(roundTrip[2][1], before[2][1]),
                  "single collapsed axis preserves surviving rotation");
    }

    glm::mat4 corrupted(1.0f);
    corrupted[0][0] = std::numeric_limits<float>::quiet_NaN();
    corrupted[3][0] = 4.0f;
    glm::vec3 t, r, s;
    editor::transform::ReadLocalTRS(corrupted, t, r, s);
    Check(Finite(t) && Finite(r) && Finite(s), "previous NaN transform can be repaired");
    Check(Near(t.x, 4.0f) && Finite(Compose(t, r, s)), "repair keeps valid position");

    const float bad[] = {2.0f, std::numeric_limits<float>::infinity()};
    const float good[] = {0.0f, -2.0f};
    Check(!editor::numeric::AllFinite(bad, 2), "reject invalid vector edit");
    Check(editor::numeric::AllFinite(good, 2), "accept zero and finite vector edit");
    Check(editor::numeric::Display(bad[1]) == 0.0f,
          "invalid stored number has editable finite display value");
    Check(!editor::numeric::Finite(std::numeric_limits<float>::quiet_NaN()), "reject NaN scalar");
    // Negative zero and any value rounding to zero at the field's
    // precision must be displayed as +0.000, without mutating the scene.
    const float negativeZero = -0.0f;
    const float justNegative = -0.00009f;
    Check(!std::signbit(editor::numeric::DisplayFixed(negativeZero)),
          "negative zero displays as positive zero");
    Check(editor::numeric::DisplayFixed(justNegative) == 0.0f &&
              !std::signbit(editor::numeric::DisplayFixed(justNegative)),
          "small negative rotation never displays as -0.000");
    Check(editor::numeric::DisplayFixed(-0.002f) < 0.0f, "real negative values remain negative");
    Check(editor::numeric::DisplayFixed(-0.004f, 2) == 0.0f,
          "slider decimal precision also normalizes negative zero");
    // Bounds-center pivot regression. Identity drag must not move a
    // pre-rotated object, and a 90-degree delta orbits the pivot once.
    using namespace editor::gizmo_rotation;
    const glm::vec3 baseT(2, 0, 0);
    const glm::vec3 pivot(1, 0, 0);
    const glm::vec3 baseR(0, 0, 45);
    const glm::quat unchanged = LocalDelta(baseR, baseR);
    const glm::vec3 sameT = RotatePosition(baseT, pivot, unchanged);
    Check(glm::length(sameT - baseT) < 1e-4f,
          "bounds-center unchanged rotation does not move node");
    const glm::quat quarterTurn = LocalDelta(baseR, glm::vec3(0, 0, 135));
    const glm::vec3 orbit = RotatePosition(baseT, pivot, quarterTurn);
    Check(Near(orbit.x, 1) && Near(orbit.y, 1), "bounds-center uses drag delta to orbit pivot");
    const glm::quat parentQ = Orientation(glm::vec3(0, 0, 30));
    const glm::quat worldDelta = parentQ * quarterTurn * glm::inverse(parentQ);
    const glm::quat nextParentQ = Orientation(glm::vec3(0, 25, 0));
    const glm::quat nextDelta = InFrame(worldDelta, nextParentQ);
    const glm::vec3 multiT = RotatePosition(baseT, pivot, nextDelta);
    Check(Finite(multiT) && Near(glm::length(multiT - pivot), 1),
          "multi-select rotation preserves distance to shared pivot");
    const float angleRad = glm::radians(90.0f);
    const glm::quat worldRing = glm::angleAxis(angleRad, glm::vec3(0, 0, 1));
    Check(Near((worldRing * glm::vec3(1, 0, 0)).y, 1.0f), "world ring angle remains in radians");

    // Isolate Select modifies only the temporary viewport mask and
    // restores the author's original per-node hidden flags on toggle.
    editor::IsolateVisibility isolated;
    // 0 root; 1/2 branches; 3 child of 1; 4 child of 2.
    const std::vector<int> parents = {-1, 0, 0, 1, 2};
    std::vector<uint8_t> hidden = {0, 0, 1, 0, 0};
    Check(isolated.begin(hidden, parents, {3}), "isolate selected descendant");
    Check(isolated.active() && hidden == std::vector<uint8_t>({0, 0, 1, 0, 1}),
          "selected path shown, unrelated branch hidden");
    isolated.restore(hidden);
    Check(!isolated.active() && hidden == std::vector<uint8_t>({0, 0, 1, 0, 0}),
          "isolate toggle restores authored visibility");
    Check(isolated.begin(hidden, parents, {2}), "isolate originally hidden node");
    Check(hidden[2] == 0 && hidden[4] == 0 && hidden[1] == 1,
          "isolated hidden node and descendants become temporarily visible");
    isolated.restore(hidden);
    Check(hidden[2] == 1 && hidden[4] == 0, "authored hidden state survives isolate");
    Check(!isolated.begin(hidden, parents, {}), "empty selection does not isolate");
    Check(hidden[2] == 1, "empty selection preserves original visibility");
    Check(!isolated.begin(hidden, parents, {999}), "invalid selection does not isolate");
    {
        using namespace editor::gizmo;
        for (auto aspect : {.52f, 1.f, 1.77f})
            for (auto lens : {29.f, 45.f, 88.f})
                for (bool ortho : {false, true}) {
                    const auto view = glm::mat3_cast(glm::quat(glm::vec3(.3f, .8f, -.1f)));
                    const glm::vec3 half(3500, 60, 1800);
                    const auto fit = FitBox(half, view, aspect, lens, .2f, 2000, ortho);
                    for (int i = 0; i < 8; ++i) {
                        auto v = view *
                                 (half * glm::vec3(i & 1 ? 1 : -1, i & 2 ? 1 : -1, i & 4 ? 1 : -1));
                        const auto depth = fit.distance - v.z;
                        const float h =
                            ortho ? fit.halfHeight : depth * std::tan(glm::radians(.5f * lens));
                        Check(depth > .2f && depth < fit.farClip && std::abs(v.x) < h * aspect &&
                                  std::abs(v.y) < h,
                              "all rotated island bounds fit the active lens");
                    }
                }
        auto point = FitBox(glm::vec3(0.f), glm::mat3(1.f), 1.f, 45.f, 2.f, 80000.f, false);
        Check(point.distance > 2 && point.farClip == 80000.f,
              "point visible without reducing far clip");
        const auto parent = [](uint32_t i) { return i == 0 ? -1 : int((i - 1) / 2); };
        const std::vector<uint32_t> group = {7, 3, 5, 1, 21};
        Check(Roots(group, 32, parent) == std::vector<uint32_t>({5, 1}),
              "nested selection keeps roots in selection order");
        std::vector<uint32_t> all;
        for (uint32_t i = 32; i-- > 0;)
            all.push_back(i);
        Check(Roots(all, 32, parent) == std::vector<uint32_t>({0}),
              "large selection moves descendants once even with parent selected last");
        Check(UniformScale(0, 0, .3f) == 1 && UniformScale(96, 0, 0) == 2 &&
                  UniformScale(0, 96, 0) == .5f && UniformScale(-800, 0, 0) == .05f &&
                  UniformScale(800, 0, 0) == 50,
              "scale cube has a neutral center and bounded two-way motion");
        Snapshot snap;
        snap.before = Compose({3, 2, -1}, {0, 0, 90}, {2, 3, 1});
        snap.pivot = {1, 2, -1};
        snap.parentLinear = glm::mat3(Compose({}, {0, 0, 90}, {2, 4, 1}));
        snap.inverseParent = glm::inverse(snap.parentLinear);
        snap.parentRotation = Orientation({0, 0, 90});
        const auto relative = [&](glm::mat4 m) {
            return snap.parentLinear * (glm::vec3(m[3]) - snap.pivot);
        };
        const auto settled = snap.grounded(20.f, 18.f, -.25f);
        Check(glm::mat3(settled) == glm::mat3(snap.before) &&
                  glm::distance(relative(settled) - relative(snap.before),
                                glm::vec3(0, -2.25f, 0)) < 1e-4f,
              "terrain offset follows world up through a scaled and rotated parent");
        Check(snap.grounded(17.7501f, 18.f, -.25f) == snap.before,
              "submillimetre snap roundoff creates no history entry");
        const auto moved = snap.moved({1, 3, 5});
        Check(glm::mat3(moved) == glm::mat3(snap.before) &&
                  glm::distance(relative(moved), glm::vec3(1, 7, 5)) < 1e-4f,
              "move preserves basis under scaled and rotated parent");
        Check(glm::distance(relative(snap.rotated(Orientation({0, 0, 90}))), glm::vec3(-4, 0, 0)) <
                  1e-4f,
              "turn around a world pivot respects nonuniform parent scale");
        Check(glm::distance(relative(snap.scaled(glm::vec3(2))), glm::vec3(0, 8, 0)) < 1e-4f &&
                  glm::distance(relative(snap.scaled({2, 1, 1})), glm::vec3(0, 4, 0)) < 1e-4f,
              "uniform and local-axis handle offsets use the right frame");
        snap.before[0] = glm::vec4(0);
        snap.before[1] *= -1.f;
        Check(glm::mat3(snap.moved({2, -1, 1})) == glm::mat3(snap.before) &&
                  Finite(snap.scaled({1, 1, 2})),
              "zero and mirrored local axes survive moves");
    }
    return failures ? 1 : 0;
}

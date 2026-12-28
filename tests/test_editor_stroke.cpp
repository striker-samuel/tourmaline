// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_stroke.h"
#include <Engine/Placement/brush_tip.h>
#include <cstdio>
#include <vector>

namespace {
struct Contact {
    struct {
        float x, y, z;
    } hit;
    float strength, radius;
    bool eraser;
};
} // namespace

int main() {
    using namespace editor::brush;
    int failures = 0;
    auto check = [&](bool ok, const char* message) {
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "FAIL %s\n", message);
        }
    };
    Gesture<Contact> g;
    const Contact a{{0, 0, 0}, .5f, 1, true}, b{{3, 70, 4}, 0, .05f, false};
    std::vector<Contact> out;
    auto apply = [&](Contact c) { out.push_back(c); };
    for (auto mode : {Stroke::Freehand,
                      Stroke::Dot,
                      Stroke::DragDot,
                      Stroke::Line,
                      Stroke::DragSize,
                      Stroke::DragForce}) {
        g.mode = mode;
        out.clear();
        g.sample(a, apply);
        const auto preview = g.preview(b, 10);
        g.sample(b, apply);
        check(out.size() == (mode == Stroke::Freehand ? 2u : 0u), "defer until release");
        g.release(10, apply);
        g.release(10, apply);
        const bool pair = mode == Stroke::Freehand || mode == Stroke::Line;
        check(out.size() == (pair ? 2u : 1u), "emit once");
        if (out.empty())
            return 1;
        check(out.front().hit.x == (mode == Stroke::DragDot ? 3 : 0), "placement");
        check(!pair || out.back().hit.z == 4, "endpoint");
        const auto& cursor = out.back();
        check(preview.hit.x == cursor.hit.x && preview.hit.z == cursor.hit.z &&
                  preview.strength == cursor.strength && preview.radius == cursor.radius,
              "preview and release match");
        check(out.front().eraser, "keep initial pen state");
        check(out.front().radius == (mode == Stroke::DragSize ? .5f : 1.f), "XZ radius");
        check(out.front().strength == (mode == Stroke::DragForce ? .25f : .5f), "force");
        if (mode != Stroke::Freehand) {
            out.clear();
            g.sample(a, apply);
            g.gap();
            g.release(10, apply);
            check(out.empty(), "discard pending stamp on gap or cancellation");
        }
    }
    out.clear();
    g.mode = Stroke::Line;
    g.sample(a, apply);
    g.release(10, apply);
    check(out.size() == 1, "line click stamps once");
    tour::brush::Tip tip;
    tip.depth = 2;
    tip.imbed = 1;
    const tour::brush::TipSampler sampler(tip);
    check(sampler.depthMask(-1) == 1 && sampler.depthMask(-3) == 0 && sampler.depthMask(1) == 0 &&
              sampler.depthMask(.75f) == .5f,
          "positive imbed shifts the feathered band down");
    return failures ? 1 : 0;
}

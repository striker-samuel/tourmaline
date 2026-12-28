// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: LicenseRef-Tourmaline-Community-1.0

#pragma once

#include "Events.h"
#include <Engine/Asset/audiograph.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace app::audio {

// Content-as-code. These are borrowed at bind time only. One row per
// event/case. An empty value is the fallback for an unset switch.
enum class Selection { Sequence, RandomNoRepeat };
struct Route {
    const char* event;
    const char* group;
    const char* value;
    const char* const* cues;
    size_t count;
    Selection selection = Selection::Sequence;
    float fadeSeconds = 0;
};
struct Point {
    float input, output;
};
struct Curve {
    const char* control;
    const char* parameter;
    const Point* points;
    size_t count;
};
struct Profile {
    const char* role;
    uint64_t graph;
    const Route* routes;
    size_t routeCount;
    const Curve* curves = nullptr;
    size_t curveCount = 0;
};

struct Dispatch {
    uint32_t cue;
    float fadeSeconds;
};

// A compiled program plus independent per-emitter state. No engine,
// platform, mixer or device dependency. All allocation happens at bind.
// A failed bind leaves the previous program and its cursors intact.
class Program {
    struct Branch {
        std::string event, group, value;
        std::vector<uint32_t> cues;
        Selection selection;
        float fade;
        uint32_t random;
        size_t last = SIZE_MAX;
        bool active = false;
    };
    struct Binding {
        std::string control;
        uint32_t parameter;
        std::vector<Point> points;

        float evaluate(float x) const {
            if (x <= points.front().input)
                return points.front().output;
            if (x >= points.back().input)
                return points.back().output;
            auto upper = std::upper_bound(points.begin(), points.end(), x,
                [](float v, const Point& p) { return v < p.input; });
            const auto& a = *(upper - 1);
            const auto& b = *upper;
            const double t = (double(x) - a.input) / (double(b.input) - a.input);
            return float(std::lerp(double(a.output), double(b.output), t));
        }
    };
    std::vector<Branch> branches;
    std::vector<Binding> bindings;

  public:
    bool bind(const Profile& profile, const tour::AudioGraphDoc& doc,
              uint32_t seed, std::string& error) {
        Program next;
        auto fail = [&](const std::string& reason) {
            error = reason;
            return false;
        };
        if (!profile.routes || !profile.routeCount || (profile.curveCount && !profile.curves))
            return fail("missing routes or curves");
        for (size_t i = 0; i < profile.routeCount; ++i) {
            const Route& r = profile.routes[i];
            if (!r.event || !*r.event || !r.group || !r.value || (!*r.group && *r.value) ||
                !r.cues || !r.count || !std::isfinite(r.fadeSeconds) || r.fadeSeconds < 0 ||
                (r.selection != Selection::Sequence && r.selection != Selection::RandomNoRepeat))
                return fail("invalid event route " + std::to_string(i));
            for (const auto& b : next.branches)
                if (b.event == r.event && (b.group != r.group || b.value == r.value))
                    return fail(std::string("ambiguous event: ") + r.event);
            uint32_t state = seed + 0x9e3779b9u * uint32_t(i + 1);
            Branch b{r.event, r.group, r.value, {}, r.selection, r.fadeSeconds, state ? state : 1u};
            for (size_t j = 0; j < r.count; ++j) {
                const char* name = r.cues[j];
                const int id = name ? tour::AudioGraphFindCue(doc, name) : -1;
                if (id < 0)
                    return fail(b.event + ": unknown cue " + (name ? name : "<null>"));
                if (r.selection == Selection::RandomNoRepeat &&
                    std::find(b.cues.begin(), b.cues.end(), uint32_t(id)) != b.cues.end())
                    return fail(b.event + ": repeated random cue " + name);
                b.cues.push_back(uint32_t(id));
            }
            next.branches.push_back(std::move(b));
        }
        for (size_t i = 0; i < profile.curveCount; ++i) {
            const auto& c = profile.curves[i];
            if (!c.control || !*c.control || !c.parameter || !c.points || c.count < 2)
                return fail("invalid curve " + std::to_string(i));
            const int id = tour::AudioGraphFindParam(doc, c.parameter);
            if (id < 0)
                return fail(std::string("unknown parameter: ") + c.parameter);
            for (const auto& other : next.bindings)
                if (other.parameter == uint32_t(id))
                    return fail(std::string("multiple writers: ") + c.parameter);
            for (size_t j = 0; j < c.count; ++j) {
                const Point& p = c.points[j];
                if (!std::isfinite(p.input) || !std::isfinite(p.output) ||
                    (j && p.input <= c.points[j - 1].input))
                    return fail(std::string("invalid points: ") + c.control);
            }
            next.bindings.push_back({c.control, uint32_t(id), {c.points, c.points + c.count}});
        }
        *this = std::move(next);
        error.clear();
        return true;
    }

    bool setSwitch(const char* group, const char* value) {
        if (!group || !*group || !value || !*value)
            return false;
        bool known = false;
        for (const auto& b : branches)
            if (b.group == group && b.value == value)
                known = true;
        if (!known)
            return false;
        for (auto& b : branches)
            if (b.group == group)
                b.active = b.value == value;
        return true;
    }

    bool resolve(const char* event, Dispatch& result) {
        if (!event)
            return false;
        Branch* selected = nullptr;
        for (auto& b : branches) {
            if (b.event != event)
                continue;
            if (b.active) {
                selected = &b;
                break;
            }
            if (b.value.empty())
                selected = &b;
        }
        if (!selected)
            return false;
        auto& b = *selected;
        const size_t n = b.cues.size();
        size_t index = b.last == SIZE_MAX ? 0 : (b.last + 1) % n;
        if (b.selection == Selection::RandomNoRepeat && n > 1) {
            // Map into n-1 choices and skip the last index without retries.
            auto& x = b.random;
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            index = x % (b.last == SIZE_MAX ? n : n - 1);
            if (index >= b.last)
                ++index;
        }
        b.last = index;
        result = {b.cues[index], b.fade};
        return true;
    }

    template<class Write>
    bool apply(const char* control, float input, Write write) const {
        if (!control || !std::isfinite(input))
            return false;
        bool matched = false;
        for (const auto& b : bindings) {
            if (b.control == control) {
                write(b.parameter, b.evaluate(input));
                matched = true;
            }
        }
        return matched;
    }
};

} // namespace app::audio

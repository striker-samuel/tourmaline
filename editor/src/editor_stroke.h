// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <optional>

namespace editor::brush {

enum class Stroke { Freehand, Dot, DragDot, Line, DragSize, DragForce };

// Contacts keep the press pressure and eraser state for anchored stamps.
// Defer destructive edits until release, leaving undo with the target.
template <class Contact> struct Gesture {
    Stroke mode = Stroke::Freehand;
    std::optional<Contact> anchor, last;

    void gap() {
        anchor.reset();
        last.reset();
    }

    template <class Apply> void sample(const Contact& c, Apply apply) {
        if (mode == Stroke::Freehand) {
            apply(c);
            return;
        }
        if (!anchor)
            anchor = c;
        last = c;
    }

    Contact stamp(float radius) const {
        auto c = *anchor;
        if (mode == Stroke::DragDot)
            c.hit = last->hit;
        const float distance = std::hypot(last->hit.x - anchor->hit.x,
                                          last->hit.z - anchor->hit.z);
        if (mode == Stroke::DragSize && distance > 0)
            c.radius = std::clamp(distance, .5f, 256.f) / radius;
        if (mode == Stroke::DragForce)
            c.strength *= std::clamp(distance / radius, .01f, 1.f);
        return c;
    }

    template <class Apply> void release(float radius, Apply apply) {
        if (!anchor)
            return;
        apply(stamp(radius));
        // The target already spaces and bounds the segment between contacts.
        if (mode == Stroke::Line)
            apply(*last);
        gap();
    }
};
} // namespace editor::brush

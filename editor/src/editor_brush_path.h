// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/input.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace editor {
// The pen stays usable at initial contact. A mouse or disabled axis has
// full effect. Use the same response for the tip preview and the stamp.
struct BrushPressure {
    float strength, radius;
    static BrushPressure scales(float pressure, bool strengthEnabled, bool radiusEnabled) {
        const auto scale = .05f + .95f * std::clamp(pressure, 0.f, 1.f);
        return {strengthEnabled ? scale : 1.f, radiusEnabled ? scale : 1.f};
    }
};

// Use total travel for sizing, incremental travel for camera dolly. The
// exponential response makes an equal return drag undo the scale change.
inline float DragScale(float pixels) {
    return std::exp2(std::clamp(pixels / 140.f, -20.f, 20.f));
}

struct RadiusDrag {
    bool active = false;
    float startX{}, startRadius{};
    float worldX{}, worldZ{};
    void anchor(float x, float z) {
        worldX = x;
        worldZ = z;
    }

    bool update(bool start, bool down, float x, float& radius, float low, float high) {
        if (start && !active)
            *this = {true, x, radius, worldX, worldZ};
        if (!active)
            return false;
        if (std::isfinite(x))
            radius = std::clamp(startRadius * DragScale(x - startX), low, high);
        active = down;
        return true;
    }
};

struct PenSettings {
    bool strength = true, radius = true;

    BrushPressure scales(float pressure) const {
        return BrushPressure::scales(pressure, strength, radius);
    }
};

// A large jump must still deposit the final sample under the pointer.
// Keep the usual remainder for short segments and cap only the work.
struct StampSegment {
    int count;
    float step;
    static StampSegment spacing(float distance, float interval, int limit) {
        const float n = distance / interval;
        if (n > limit)
            return {limit, distance / limit};
        return {int(n), interval};
    }
};

// Input::beginFrame aggregates button states. Brushes also need the position at
// each transition: an entire stroke can land between two rendered frames.
struct BrushContact {
    float x{}, y{}, pressure{1.f};
    bool pen{}, eraser{}, pressed{}, released{}, navigating{}, shift{}, ctrl{}, resize{};
};

struct MouseDrag {
    BrushContact start, end;
};

struct BrushPath {
    std::array<BrushContact, 64> points{};
    size_t count{};

    // Selection only collects the two button edges. Mouse motion after
    // release in the same frame must not change a completed rectangle.
    MouseDrag mouseDrag(const tour::Input& input) const {
        BrushContact cursor{float(input.getMouseX()), float(input.getMouseY())};
        cursor.shift =
            input.isKeyHeld(tour::Key::LeftShift) || input.isKeyHeld(tour::Key::RightShift);
        MouseDrag drag{cursor, cursor};
        for (size_t i = 0; i < count; ++i) {
            const auto& p = points[i];
            if (p.pen)
                continue;
            if (p.pressed) {
                drag.start = p;
                drag.end = cursor;
            } else if (p.released && !input.isMouseButtonHeld(tour::TOUR_MOUSE_BUTTON_LEFT))
                drag.end = p;
        }
        return drag;
    }

    // App forwards the event before it updates Input.
    void collect(const tour::Event& e, const tour::Input& input) {
        using E = tour::EventType;
        const auto& pen = input.pen();
        BrushContact p{e.x, e.y};
        switch (e.type) {
        case E::MouseButtonDown:
        case E::MouseButtonUp:
        case E::MouseMotion:
            if (pen.inProximity ||
                (e.type == E::MouseMotion ? !input.isMouseButtonHeld(tour::TOUR_MOUSE_BUTTON_LEFT)
                                          : e.mouseButton != tour::MouseButton::Left))
                return;
            p.pressed = e.type == E::MouseButtonDown;
            p.released = e.type == E::MouseButtonUp;
            break;
        case E::PenProximityOut:
            // No position accompanies proximity loss. Close at the final
            // contact before Input clears it, even if a mouse is parked
            // elsewhere or the pen re-enters during the same frame.
            if (!pen.down || pen.id != e.penId)
                return;
            p.x = pen.x;
            p.y = pen.y;
            p.pen = p.released = true;
            p.eraser = pen.eraser;
            p.pressure = pen.pressure();
            break;
        case E::PenAxis:
            if (e.penAxis != tour::PenAxis::Pressure)
                return;
            [[fallthrough]];
        case E::PenMotion:
        case E::PenDown:
        case E::PenUp:
            p.pen = true;
            p.pressed = e.type == E::PenDown;
            p.released = e.type == E::PenUp;
            if (!p.pressed && (!pen.down || pen.id != e.penId))
                return;
            p.eraser = p.pressed ? e.penEraser : pen.eraser;
            p.pressure = e.type == E::PenAxis ? e.penValue : pen.pressure();
            break;
        default:
            return;
        }
        p.shift = input.isKeyHeld(tour::Key::LeftShift) || input.isKeyHeld(tour::Key::RightShift);
        p.ctrl =
            input.isKeyHeld(tour::Key::LeftControl) || input.isKeyHeld(tour::Key::RightControl);
        p.resize = input.isKeyHeld(tour::Key::B);
        p.navigating = input.isKeyHeld(tour::Key::LeftAlt) || input.isKeyHeld(tour::Key::RightAlt);
        // A lift can repeat the last motion. Retain its release edge
        // without using another slot and thinning an otherwise full path.
        if (count && !p.pressed && (!p.released || p.pen)) {
            auto& prev = points[count - 1];
            if (prev.pen == p.pen && !prev.released && prev.navigating == p.navigating &&
                prev.resize == p.resize && prev.shift == p.shift && prev.ctrl == p.ctrl &&
                prev.x == p.x && prev.y == p.y) {
                prev.pressure = p.pressure;
                prev.released = p.released;
                return;
            }
        }
        if (count == points.size()) {
            // Preserve every button edge and the latest sample even on a
            // high-polling-rate mouse. World-space spacing interpolates gaps.
            size_t kept = 0;
            for (size_t i = 0; i < count; ++i)
                if (points[i].pressed || points[i].released || (i & 1u) == 0)
                    points[kept++] = points[i];
            count = kept;
            if (count == points.size()) {
                // A burst of complete clicks: discard one entire pair.
                size_t i = 0;
                while (i + 1 < count && !(points[i].pressed && points[i + 1].released))
                    ++i;
                if (i + 1 == count)
                    return;
                for (; i + 2 < count; ++i)
                    points[i] = points[i + 2];
                count -= 2;
            }
        }
        points[count++] = p;
    }
};
} // namespace editor

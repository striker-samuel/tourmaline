// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Process-local digitizer for the hidden editor replay and brush tests. No
// system device or desktop mouse events. All coordinates map to one canvas.
#include <SDL3/SDL_events.h>
#include <array>
#include <cstdint>

namespace editor::pen_sim {
constexpr SDL_PenID id = 0x544f5552;
enum Switch : uint8_t { InRange = 1, Tip = 2, Barrel = 4, Inverted = 8 };

// USB HID digitizer page, pen application, stylus physical collection.
// One unnumbered nine-byte input report, little endian, no compiler bitfields.
// clang-format off
inline constexpr uint8_t descriptor[] = {
    0x05,0x0d, 0x09,0x02, 0xa1,0x01, 0x09,0x20, 0xa1,0x00,
    0x09,0x32, 0x09,0x42, 0x09,0x44, 0x09,0x3c,  // range, tip, barrel, invert
    0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x04, 0x81,0x02, 0x81,0x03,
    0x05,0x01, 0x09,0x30, 0x09,0x31, 0x26,0x10,0x27, // absolute X,Y 0..10000
    0x75,0x10, 0x95,0x02, 0x81,0x02,
    0x05,0x0d, 0x09,0x30, 0x26,0xe8,0x03, 0x95,0x01, 0x81,0x02, // force 0..1000
    0x09,0x3d, 0x09,0x3e, 0x15,0xa6, 0x25,0x5a, // X,Y tilt -90..90 degrees
    0x75,0x08, 0x95,0x02, 0x81,0x02, 0xc0, 0xc0,
};
// clang-format on

struct Report {
    std::array<uint8_t, 9> data{};
    constexpr Report(uint8_t switches = 0,
                     uint16_t x = 0,
                     uint16_t y = 0,
                     uint16_t force = 0,
                     int8_t tiltX = 0,
                     int8_t tiltY = 0)
        : data{switches,
               uint8_t(x),
               uint8_t(x >> 8),
               uint8_t(y),
               uint8_t(y >> 8),
               uint8_t(force),
               uint8_t(force >> 8),
               uint8_t(tiltX),
               uint8_t(tiltY)} {}
    int word(int i) const {
        return data[i] | (int(data[i + 1]) << 8);
    }
    bool has(Switch bit) const {
        return (data[0] & bit) != 0;
    }
    float force() const {
        return word(5) / 1000.f;
    }
    int tilt(int i) const {
        return int8_t(data[7 + i]);
    }
    bool valid() const {
        return !(data[0] & 0xf0) && (has(InRange) || !data[0]) && word(1) <= 10000 &&
               word(3) <= 10000 && word(5) <= (has(Tip) ? 1000 : 0) && tilt(0) >= -90 &&
               tilt(0) <= 90 && tilt(1) >= -90 && tilt(1) <= 90;
    }
};
static_assert(sizeof(Report) == 9);

struct Canvas {
    SDL_WindowID window;
    float x, y, w, h;

    // Follow SDL's Windows order. Lift uses the last contact before the
    // zero-pressure hover sample. A proximity loss can omit lift entirely.
    template <class Sink> bool send(const Report& prev, const Report& cur, Sink emit) const {
        if (!prev.valid() || !cur.valid() || !(w > 0 && h > 0))
            return false;
        SDL_Event event{};
        const auto flags = [](const Report& r) -> SDL_PenInputFlags {
            return (r.has(Tip) ? SDL_PEN_INPUT_DOWN : 0) |
                   (r.has(Barrel) ? SDL_PEN_INPUT_BUTTON_1 : 0) |
                   (r.has(Inverted) ? SDL_PEN_INPUT_ERASER_TIP : 0);
        };
        if (prev.has(InRange) != cur.has(InRange)) {
            event.pproximity = {cur.has(InRange) ? SDL_EVENT_PEN_PROXIMITY_IN
                                                 : SDL_EVENT_PEN_PROXIMITY_OUT,
                                0,
                                0,
                                window,
                                id,
                                0};
            if (!emit(event))
                return false;
        }
        if (!cur.has(InRange))
            return true;
        // A normalized float round trip can turn pixel 502 into 501.99997.
        // ImGui floors positions, so round once at the window boundary.
        const auto pxAt = [&](const Report& r) {
            return float(x + r.word(1) * double(w) / 10000.0);
        };
        const auto pyAt = [&](const Report& r) {
            return float(y + r.word(3) * double(h) / 10000.0);
        };
        const float px = pxAt(cur), py = pyAt(cur);
        if (prev.has(Tip) && !cur.has(Tip)) {
            event.ptouch = {SDL_EVENT_PEN_UP,
                            0,
                            0,
                            window,
                            id,
                            flags(prev) & ~SDL_PEN_INPUT_DOWN,
                            pxAt(prev),
                            pyAt(prev),
                            prev.has(Inverted),
                            false};
            if (!emit(event))
                return false;
        }
        auto state = flags(prev) & (flags(cur) | SDL_PEN_INPUT_BUTTON_1);
        if (!prev.has(InRange) || prev.word(1) != cur.word(1) || prev.word(3) != cur.word(3)) {
            event.pmotion = {SDL_EVENT_PEN_MOTION, 0, 0, window, id, state, px, py};
            if (!emit(event))
                return false;
        }
        if (prev.has(Barrel) != cur.has(Barrel)) {
            const bool down = cur.has(Barrel);
            state ^= SDL_PEN_INPUT_BUTTON_1;
            event.pbutton = {down ? SDL_EVENT_PEN_BUTTON_DOWN : SDL_EVENT_PEN_BUTTON_UP,
                             0,
                             0,
                             window,
                             id,
                             state,
                             px,
                             py,
                             1,
                             down};
            if (!emit(event))
                return false;
        }
        const auto axis = [&](SDL_PenAxis a, float from, float to) {
            if (from == to)
                return true;
            event.paxis = {SDL_EVENT_PEN_AXIS, 0, 0, window, id, state, px, py, a, to};
            return emit(event);
        };
        if (!axis(SDL_PEN_AXIS_PRESSURE, prev.force(), cur.force()) ||
            !axis(SDL_PEN_AXIS_XTILT, float(prev.tilt(0)), float(cur.tilt(0))) ||
            !axis(SDL_PEN_AXIS_YTILT, float(prev.tilt(1)), float(cur.tilt(1))))
            return false;
        if (cur.has(Tip) && !prev.has(Tip)) {
            event.ptouch = {
                SDL_EVENT_PEN_DOWN, 0, 0, window, id, flags(cur), px, py, cur.has(Inverted), true};
            if (!emit(event))
                return false;
        }
        return true;
    }
};
} // namespace editor::pen_sim

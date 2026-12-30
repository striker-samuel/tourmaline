// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Standalone smoke test: c++ -std=c++17 tests/test_editor_day_night.cpp -o /tmp/tour_sun_test &&
// /tmp/tour_sun_test
#include "../editor/src/editor_day_night.h"
// NDEBUG-stripped asserts would leave this Release test vacuous - the
// whole body is assert-based (the #74 lesson: assert RESULTS is fine,
// but the macro must actually live in Release builds too).
#undef NDEBUG
#include <array>
#include <cassert>
#include <cmath>
#include <limits>

int main() {
    using namespace editor::daynight;
    Settings s;
    assert(!s.enabled);
    s.enabled = true;
    s.physical = true;
    s.latitude = 0.0f;
    s.longitude = 0.0f;
    s.utcOffset = 0.0f;
    s.year = 2026;
    s.month = 3;
    s.day = 20;
    s.hour = 12.0f;
    auto equatorNoon = SolarPosition(s);
    assert(equatorNoon.elevation > 85.0f);
    s.hour = 0.0f;
    assert(SolarPosition(s).elevation < -80.0f);
    // In the northern hemisphere the June solstice sun is higher than December.
    s.latitude = 40.0f;
    s.hour = 12.0f;
    s.month = 6;
    s.day = 21;
    const float summer = SolarPosition(s).elevation;
    s.month = 12;
    s.day = 21;
    const float winter = SolarPosition(s).elevation;
    assert(summer > winter + 40.0f);
    s.latitude = 80.0f;
    s.month = 6;
    assert(SolarPosition(s).elevation > 0.0f);
    s.month = 12;
    assert(SolarPosition(s).elevation < 0.0f);
    assert(DaysInMonth(2028, 2) == 29);
    assert(DaysInMonth(2026, 2) == 28);
    s.physical = false;
    assert(std::fabs(ArtisticPosition(6.0f).elevation) < 0.01f);
    assert(ArtisticPosition(12.0f).elevation > 70.0f);
    s.hour = 23.0f;
    s.daySeconds = 24.0f;
    s.playing = true;
    Advance(s, 2.0f);
    assert(std::fabs(s.hour - 1.0f) < 0.01f);
    s.enabled = false;
    Advance(s, 5.0f);
    assert(std::fabs(s.hour - 1.0f) < 0.01f);

    // Scrubbed values stay stable when playback is paused or time runs
    // backwards; crossing midnight always wraps to [0, 24).
    s.enabled = true;
    s.hour = 6.0f;
    s.playing = false;
    Advance(s, 12.0f);
    assert(s.hour == 6.0f);
    s.playing = true;
    Advance(s, -12.0f);
    assert(s.hour == 6.0f);
    Advance(s, 12.0f);
    assert(std::fabs(s.hour - 18.0f) < 0.01f);
    s.hour = 23.0f;
    Advance(s, 2.0f);
    assert(std::fabs(s.hour - 1.0f) < 0.01f);

    // A UI-driven preview must not persist non-finite hours after corrupt
    // input or a huge frame delta; finite large deltas still wrap.
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    s.hour = 10.0f;
    Advance(s, inf);
    assert(s.hour == 10.0f);
    Advance(s, nan);
    assert(s.hour == 10.0f);
    s.daySeconds = inf;
    Advance(s, 1.0f);
    assert(s.hour == 10.0f);
    s.daySeconds = 24.0f;
    Advance(s, std::numeric_limits<float>::max());
    assert(std::isfinite(s.hour) && s.hour >= 0.0f && s.hour < 24.0f);
    s.hour = nan;
    Advance(s, 1.0f);
    assert(std::isnan(s.hour)); // invalid original state is not silently reset
    Settings clock;
    assert(Evaluate(clock, .33f).probeAlpha == .33f);
    clock.enabled = true;
    const auto noon = Evaluate(clock);
    assert(noon.active && noon.probeAlpha == 0 && noon.direct == 1);
    clock.hour = 0;
    const auto midnight = Evaluate(clock);
    assert(midnight.probeAlpha == 1 && midnight.direct == 0);
    clock.hour = 6;
    auto dawn = Evaluate(clock);
    assert(dawn.probeAlpha > 0 && dawn.probeAlpha < 1);
    clock.hour += .01f;
    assert(Evaluate(clock).probeAlpha < dawn.probeAlpha);
    clock.blendProbes = false;
    assert(Evaluate(clock, .64f).probeAlpha == .64f);
    struct Base {
        float sunColor[3]{1, 1, 1}, skyColor[3]{.5f, .5f, .5f};
        float sunAzimuth = 0, sunElevation = 65, sunIntensity = 100;
    } base;
    auto dark = Resolve(base, midnight);
    assert(dark.sunIntensity == 0 && dark.skyColor[0] < .05f && base.sunIntensity == 100);
    assert(Resolve(base, noon).sunIntensity == 100);

    editor::FixedSun fixed;
    for (int year : {1900, 2000, 2026, 2028}) {
        fixed.year = year;
        for (int n = 1; n <= fixed.Days(); ++n) {
            fixed.ordinal = n;
            const auto date = fixed.Clock();
            assert(date.enabled && date.physical && !date.playing && !date.blendProbes);
            assert(DayOfYear(year, date.month, date.day) == n);
        }
    }
    fixed.ordinal = 60;
    assert(fixed.Clock().month == 2 && fixed.Clock().day == 29);
    editor::FixedSun restored;
    assert(restored.Decode(fixed.Encode()) && restored.Encode() == fixed.Encode());
    for (auto bad : {"2026 366 0 0 0 12 100", "2028 60 91 0 0 12 100", "2028 60",
                     "2028 60 0 0 0 24 100", "2028 60 0 0 0 12 100 trailing"}) {
        assert(!restored.Decode(bad));
        assert(restored.Encode() == fixed.Encode());
    }

    struct Environment {
        std::array<float, 3> sunColor{1, 1, 1}, skyColor{.5f, .5f, .5f};
        float sunAzimuth = 0, sunElevation = 65, sunIntensity = 100;
        float skyIntensity = 723;
    } env;
    fixed.latitude = fixed.longitude = fixed.utcOffset = 0;
    fixed.ordinal = 80;
    fixed.hour = 6.25f;
    fixed.daylightLux = 12000;
    clock.enabled = clock.playing = true;
    assert(fixed.Apply(env, clock));
    assert(!clock.enabled && !clock.playing);
    assert(env.sunAzimuth > 85 && env.sunAzimuth < 95);
    assert(env.sunIntensity > 0 && env.sunIntensity < fixed.daylightLux);
    assert(env.sunColor[2] < env.sunColor[0] && env.skyColor[0] != .5f);
    const auto first = env;
    Advance(clock, 900);
    assert(fixed.Apply(env, clock));
    assert(env.sunColor == first.sunColor && env.skyColor == first.skyColor);
    assert(env.sunIntensity == first.sunIntensity && env.sunAzimuth == first.sunAzimuth);
    fixed.hour = 12;
    fixed.latitude = 85;
    fixed.ordinal = 356;
    assert(fixed.Apply(env, clock) && env.sunIntensity == 0 && env.sunElevation == 0);
    fixed.ordinal = 173;
    assert(fixed.Apply(env, clock) && env.sunIntensity == 12000);
    assert(env.skyIntensity == 723 && env.sunColor == Environment{}.sunColor);
    fixed.longitude = nan;
    clock.enabled = true;
    assert(!fixed.Apply(env, clock) && clock.enabled && env.sunIntensity == 12000);
}

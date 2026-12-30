// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "../../engine/include/Engine/Scene/day_night.h"

#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace editor {
namespace daynight = tour::daynight;

// These inputs belong to the editor. Cooking only needs the resolved
// environment, and moving the preview must never change this instant.
struct FixedSun {
    int year = 2026;
    int ordinal = 172;
    float latitude = 40.4168f;
    float longitude = -3.7038f;
    float utcOffset = 2.f;
    float hour = 14.f;
    float daylightLux = 10000.f;

    int Days() const {
        return daynight::LeapYear(year) ? 366 : 365;
    }

    bool Valid() const {
        return year >= 1 && year <= 9999 && ordinal >= 1 && ordinal <= Days() &&
               latitude >= -90 && latitude <= 90 && longitude >= -180 && longitude <= 180 &&
               utcOffset >= -12 && utcOffset <= 14 && hour >= 0 && hour < 24 &&
               daylightLux >= 0 && daylightLux <= 200000;
    }

    daynight::Settings Clock() const {
        daynight::Settings s;
        s.enabled = Valid();
        s.physical = true;
        s.blendProbes = false;
        s.latitude = latitude;
        s.longitude = longitude;
        s.utcOffset = utcOffset;
        s.hour = hour;
        s.year = year;
        s.month = 1;
        s.day = std::clamp(ordinal, 1, Days());
        while (s.day > daynight::DaysInMonth(year, s.month)) {
            s.day -= daynight::DaysInMonth(year, s.month);
            ++s.month;
        }
        return s;
    }

    // Tint from the daylight defaults each time so repeated applications
    // and returning from midnight never compound the attenuation.
    template <class Env> bool Apply(Env& target, daynight::Settings& preview) const {
        const auto light = daynight::Evaluate(Clock());
        if (!light.active)
            return false;
        Env base{};
        base.sunIntensity = daylightLux;
        const auto resolved = daynight::Resolve(base, light);
        target.sunAzimuth = resolved.sunAzimuth;
        target.sunElevation = resolved.sunElevation;
        target.sunIntensity = resolved.sunIntensity;
        target.sunColor = resolved.sunColor;
        target.skyColor = resolved.skyColor;
        preview.enabled = preview.playing = false;
        return true;
    }

    std::string Encode() const {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::setprecision(std::numeric_limits<float>::max_digits10)
            << year << ' ' << ordinal << ' ' << latitude << ' ' << longitude << ' '
            << utcOffset << ' ' << hour << ' ' << daylightLux;
        return out.str();
    }

    bool Decode(const std::string& value) {
        FixedSun next;
        std::istringstream in(value);
        in.imbue(std::locale::classic());
        if (!(in >> next.year >> next.ordinal >> next.latitude >> next.longitude >>
              next.utcOffset >> next.hour >> next.daylightLux) || !next.Valid())
            return false;
        in >> std::ws;
        if (!in.eof())
            return false;
        *this = next;
        return true;
    }
};
} // namespace editor

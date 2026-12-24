// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/GI/solar_probe.h>
#include <array>
#include <cstdint>

namespace tour::gi {
// Count locations once in totals, then count the lighting samples at each key.
// Fixed and two-endpoint captures have their own schedules, independent of solar.
struct ProbeCensus {
    struct Counts {
        uint64_t diffuse = 0, reflections = 0, ddgi = 0;
    };
    Counts sites, fixed, day, night;
    std::array<Counts, SolarKeyCount> solar{};
    uint64_t missingTextures = 0, invalidPages = 0, invalidVolumes = 0;
    uint64_t convexA = 0, convexB = 0, regular = 0;

    Counts& Endpoint(bool timed, bool paired, uint8_t key) {
        if (timed)
            return solar[key];
        return paired ? (key ? night : day) : fixed;
    }

    template <class Row, class Present> void Capture(const Row& row, Present present) {
        sites.diffuse += !row.diffuse.empty();
        bool found = false;
        for (uint8_t k = 0; k < row.KeyCount(); ++k) {
            auto& count = Endpoint(row.solar, row.hasNight, k);
            count.diffuse += k < row.diffuse.size();
            if (row.diffuseOnly)
                continue;
            if (present(k)) {
                ++count.reflections;
                found = true;
            } else {
                ++missingTextures;
            }
        }
        sites.reflections += found;
    }

    void Resident(bool timed, bool paired, ProbePair pair, bool first, bool second) {
        sites.reflections += first || second;
        if (first)
            ++Endpoint(timed, paired, pair.a).reflections;
        if (second && (!first || pair.a != pair.b))
            ++Endpoint(timed, paired, pair.b).reflections;
    }

    void Page(bool timed, uint32_t probes) {
        sites.ddgi += probes;
        if (timed) {
            for (auto& key : solar)
                key.ddgi += probes;
        } else {
            fixed.ddgi += probes;
        }
    }
};
} // namespace tour::gi

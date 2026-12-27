// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace tour {

enum class CueKind { Sound, Effect };

struct AnimationCue {
    double time = 0.0;
    CueKind kind = CueKind::Sound;
    std::string tag;

    bool Valid(double duration) const {
        return std::isfinite(time) && time >= 0 && time <= duration &&
               tag.find_first_not_of(" \t") != std::string::npos &&
               tag.find_first_of("\r\n\0", 0, 3) == std::string::npos;
    }
};

// Input has already had comments and the statement terminator stripped.
inline bool ParseAnimationCue(const std::string& line, AnimationCue& cue) {
    std::istringstream in(line);
    std::string verb, kind;
    if (!(in >> verb >> cue.time >> kind >> std::ws) || verb != "cue" ||
        (kind != "sound" && kind != "effect") || in.peek() != '"' ||
        !(in >> std::quoted(cue.tag)) || !(in >> std::ws).eof())
        return false;
    cue.kind = kind == "sound" ? CueKind::Sound : CueKind::Effect;
    return cue.Valid(std::numeric_limits<double>::max());
}

inline void WriteAnimationCues(std::ostream& out, const std::vector<AnimationCue>& cues) {
    const auto precision = out.precision();
    out << std::setprecision(std::numeric_limits<double>::max_digits10);
    for (const auto& cue : cues)
        out << "cue " << cue.time << (cue.kind == CueKind::Sound ? " sound " : " effect ")
            << std::quoted(cue.tag) << ";\n";
    out.precision(precision);
}

// Sorted cues, (from, to]. Include zero on start and after each wrap.
// Bound the burst even for tiny durations or a suspended game.
inline void CollectAnimationCues(const std::vector<AnimationCue>& cues, double duration,
                                 double from, double dt, bool loop, bool start,
                                 std::vector<AnimationCue>& out) {
    if (cues.empty() || !(dt > 0) || !(duration > 0) || !std::isfinite(dt))
        return;
    constexpr size_t limit = 256;
    double end = from + dt;
    for (size_t pass = 0; pass <= limit && out.size() < limit; ++pass) {
        for (const auto& cue : cues) {
            if (cue.time > end)
                break;
            if ((cue.time > from || (start && cue.time == 0)) && cue.time <= duration) {
                out.push_back(cue);
                if (out.size() == limit)
                    return;
            }
        }
        if (!loop || end < duration)
            return;
        end -= duration;
        from = 0;
        start = true;
    }
}

} // namespace tour

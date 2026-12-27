// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/touranim.h>
#include <algorithm>
#include <cmath>
#include <string_view>

namespace editor {
inline int UniqueTakeIndex(const tour::AnimDoc& doc, std::string_view name) {
    if (name.empty())
        return -1;
    int match = -1;
    for (size_t i = 0; i < doc.clips.size(); ++i) {
        if (doc.clips[i].name != name)
            continue;
        if (match >= 0)
            return -1;
        match = int(i);
    }
    return match;
}

// Standalone files have no per-take IDs. Carry a preview across a DCC
// export only when the name identifies one take on both sides.
inline int MatchPreviewTake(const tour::AnimDoc& before, int index, const tour::AnimDoc& after) {
    if (size_t(index) >= before.clips.size())
        return -1;
    const auto& name = before.clips[size_t(index)].name;
    return UniqueTakeIndex(before, name) == index ? UniqueTakeIndex(after, name) : -1;
}

// Preview owns a clock only. The DCC owns every key and tangent.
// A seek, including frame stepping, never dispatches gameplay events.
struct ClipTimeline {
    double time = 0;
    double speed = 1;
    bool playing = false;
    bool loop = true;

    static double fps(const tour::Clip& c) {
        return c.fps > 0 && std::isfinite(c.fps) ? c.fps : 30.;
    }
    void seek(const tour::Clip& c, double seconds) {
        playing = false;
        time = std::clamp(seconds, 0., std::max(0., c.duration));
    }
    void step(const tour::Clip& c, bool forward) {
        const double f = time * fps(c);
        seek(c, (forward ? std::floor(f + 1.e-7) + 1 : std::ceil(f - 1.e-7) - 1) / fps(c));
    }
    void play(const tour::Clip& c) {
        if (time >= c.duration)
            time = 0;
        playing = c.duration > 0 && std::isfinite(c.duration);
    }
    void advance(const tour::Clip& c, double dt) {
        if (!playing || !(dt > 0) || !std::isfinite(dt))
            return;
        time += dt * speed;
        if (time >= c.duration) {
            if (loop && c.duration > 0)
                time = std::fmod(time, c.duration);
            else
                seek(c, c.duration);
        }
    }
    struct Input {
        bool changed = false;
        int pickedCue = -1;
    };
    Input draw(const tour::Clip& clip, int selectedCue = -1);
    Input cueTrack(const tour::Clip& clip, int selectedCue);
    void samples(const tour::Clip& clip, int& track) const;
};
} // namespace editor

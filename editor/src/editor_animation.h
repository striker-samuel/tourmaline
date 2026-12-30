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

inline double FrameTickStep(double pixels) {
    if (pixels >= 1.)
        return 1.;
    if (pixels >= .2)
        return 5.;
    if (!(pixels > 0))
        return 10.;
    return 10. * std::ceil(.1 / pixels);
}
inline int FrameTickTier(double frame) {
    return std::fmod(frame, 10.) == 0 ? 10 : std::fmod(frame, 5.) == 0 ? 5 : 1;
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
    // The viewing range is independent of play time and of the source keys.
    // A zero span always fits the complete take, including its fractional end.
    struct Range {
        double begin, end;
        double span() const {
            return end - begin;
        }
    };
    Range window(const tour::Clip& c) const {
        if (!(c.duration > 0) || !std::isfinite(c.duration))
            return {0, 0};
        if (!(visible.begin >= 0) || !(visible.end > visible.begin) || visible.end > c.duration)
            return {0, c.duration};
        return visible;
    }
    void fit() {
        visible = {};
    }
    void setWindow(const tour::Clip& c, double start, double span) {
        const double duration = c.duration;
        if (!(duration > 0) || !std::isfinite(duration) || !(span > 0) || !std::isfinite(start) ||
            !(span < duration)) {
            fit();
            return;
        }
        span = std::min(duration, std::max(span, std::max(1. / fps(c), duration / 1.e6)));
        start = std::clamp(start, 0., duration - span);
        visible = {start, std::min(duration, start + span)};
    }
    void zoom(const tour::Clip& c, double fraction, double factor) {
        if (!(factor > 0) || !std::isfinite(factor) || !std::isfinite(fraction))
            return;
        const auto w = window(c);
        if (!(w.span() > 0))
            return;
        const auto span = std::clamp(w.span() / factor,
                                     std::min(w.span(), std::max(1. / fps(c), c.duration / 1.e6)),
                                     c.duration);
        setWindow(c, w.begin + std::clamp(fraction, 0., 1.) * (w.span() - span), span);
    }
    void pan(const tour::Clip& c, double deltaSeconds) {
        const auto w = window(c);
        setWindow(c, w.begin + deltaSeconds, w.span());
    }
    void reveal(const tour::Clip& c) {
        const auto w = window(c);
        if (time < w.begin || time > w.end)
            setWindow(c, time - .5 * w.span(), w.span());
    }
    int track = 0;
    Range visible{};
    bool key(const tour::Clip& c, bool forward);

    void seek(const tour::Clip& c, double seconds) {
        playing = false;
        time = std::clamp(seconds, 0., std::max(0., c.duration));
        reveal(c);
    }
    void step(const tour::Clip& c, bool forward) {
        const double f = time * fps(c);
        seek(c, (forward ? std::floor(f + 1.e-7) + 1 : std::ceil(f - 1.e-7) - 1) / fps(c));
    }
    void play(const tour::Clip& c) {
        if (time >= c.duration)
            time = 0;
        playing = c.duration > 0 && std::isfinite(c.duration);
        reveal(c);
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
        reveal(c);
    }
    struct Input {
        bool changed = false;
        int pickedCue = -1;
    };
    Input draw(const tour::Clip& clip, int selectedCue = -1);
    Input cueTrack(const tour::Clip& clip, int selectedCue);
    bool samples(const tour::Clip& clip);
};
} // namespace editor

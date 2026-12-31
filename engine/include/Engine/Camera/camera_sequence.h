// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Camera/cinematic_camera.h>
#include <Engine/Camera/sequence_motion.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <variant>

namespace tour {

// One subject group and one exclusive presentation channel. Assets carry
// only stable local role IDs and state names. The host resolves live objects.
struct CameraSequence {
    struct Role {
        uint32_t id = 0;
        std::string name;
    };
    struct Shot {
        std::string state;
        double offset = 0, rate = 1;
    };
    struct Chase {};
    struct Clip {
        uint32_t id = 0, view = 0, subjects = 0;
        double start = 0, duration = 0;
        std::variant<Shot, Chase> source;
    };
    struct Marker {
        double seconds = 0;
        uint32_t id = 0;
        bool onSkip = false;
    };
    // Absolute sequence seconds, inclusive start and exclusive end. The
    // optional speaker is a display name, independent of any actor binding.
    struct Subtitle {
        double start = 0, end = 0;
        std::string text;
        std::string speaker{};
    };
    enum class Exit { Restore, Release };
    double duration = 0;
    Role subjects, view;
    std::vector<Clip> clips;
    std::vector<Marker> markers;
    Exit exit = Exit::Release;
    SequenceMotion motion{};
    std::vector<Subtitle> subtitles{};
};

// Expiration cancels the player. A new object allocated at the same address
// has a different weak identity. No pointers to objects enter the asset.
struct SequenceSubjects {
    std::vector<CinematicSubject> members;
    CinematicMotion motion;
    float aspect = 1;
    bool alternate = false;
};
struct SequenceView {
    SequenceView() = default;
    SequenceView(const SequenceView&) = delete;
    SequenceView& operator=(const SequenceView&) = delete;
    CinematicFrame frame;
    bool Owned() const {
        return owned_;
    }

    // Render-only interpolation between the last two simulation samples.
    // The host may draw any number of pictures without advancing gameplay.
    bool CanInterpolate() const {
        return previous_.has_value();
    }
    CinematicFrame Interpolated(float alpha) const {
        if (!(alpha >= 0.f && alpha <= 1.f))
            throw std::invalid_argument("invalid sequence render fraction");
        if (!previous_ || alpha == 1.f)
            return frame;
        const auto& a = *previous_;
        if (alpha == 0.f)
            return a;
        auto out = frame;
        out.eye = glm::mix(a.eye, frame.eye, alpha);
        out.target = glm::mix(a.target, frame.target, alpha);
        out.fovY = std::lerp(a.fovY, frame.fovY, alpha);
        if (a.lens && frame.lens) {
            const auto& l = *a.lens;
            const auto& r = *frame.lens;
            out.lens = CinematicLens{std::lerp(l.focusDistance, r.focusDistance, alpha),
                                     std::lerp(l.focusRange, r.focusRange, alpha),
                                     std::lerp(l.blurRadius, r.blurRadius, alpha),
                                     std::lerp(l.exposureStops, r.exposureStops, alpha),
                                     std::lerp(l.motionBlur, r.motionBlur, alpha)};
        }
        return out;
    }

  private:
    friend class CameraSequencePlayer;
    std::optional<CinematicFrame> previous_;
    bool owned_ = false;
};

class CameraSequencePlayer {
  public:
    struct Bindings {
        uint32_t subjects = 0, view = 0;
        std::weak_ptr<const SequenceSubjects> group;
        std::weak_ptr<SequenceView> output;
        std::vector<SequenceActorBinding> actors{};
    };
    struct ReplayStep {
        double time = 0;
        SequenceSubjects sample;
    };

    // The shot bank must outlive the player, as for CinematicCamera.
    CameraSequencePlayer(CameraSequence asset, const CinematicCameraAsset& bank)
        : asset_(std::move(asset)), bank_(bank), rig_(bank) {
        Validate();
    }
    CameraSequencePlayer(CameraSequence, CinematicCameraAsset&&) = delete;
    CameraSequencePlayer(const CameraSequencePlayer&) = delete;
    CameraSequencePlayer& operator=(const CameraSequencePlayer&) = delete;
    ~CameraSequencePlayer() {
        Stop();
    }

    const std::string& ActorError() const {
        return motion_.Error();
    }
    bool Active() const {
        return active_;
    }
    double Time() const {
        return time_;
    }
    // Sample the clock directly. A seek or replay never has to dispatch
    // intermediate dialogue, and a paused player keeps its current cue.
    const CameraSequence::Subtitle* CurrentSubtitle() const {
        const auto& cues = asset_.subtitles;
        if (!active_ || cues.empty())
            return nullptr;
        const auto next =
            std::upper_bound(cues.begin(), cues.end(), time_, [](double t, const auto& cue) {
                return t < cue.start;
            });
        if (next == cues.begin())
            return nullptr;
        const auto& cue = *(next - 1);
        return time_ < cue.end ? &cue : nullptr;
    }
    std::string_view Shot() const {
        const auto* shot = std::get_if<CameraSequence::Shot>(&asset_.clips[index_].source);
        return shot ? std::string_view(shot->state) : rig_.Shot();
    }
    void Pause(bool pause) {
        paused_ = pause;
    }
    bool TakeCut() {
        return std::exchange(cut_, false);
    }
    bool TakeCompletion() {
        return std::exchange(complete_, false);
    }
    // Marker IDs remain ordered until the host drains them.
    std::vector<uint32_t> TakeMarkers() {
        return std::exchange(events_, {});
    }

    template <class Height> bool Play(Bindings bindings, Height&& height) {
        auto group = bindings.group.lock();
        auto view = bindings.output.lock();
        if (active_ || !group || !view || view->owned_ || !Valid(*group) ||
            bindings.subjects != asset_.subjects.id || bindings.view != asset_.view.id)
            return false;
        if (!motion_.Bind(asset_.motion, bindings.actors, group->members.size()))
            return false;
        auto pins = motion_.Pin();
        if (!motion_.Valid(group->members.size())) {
            motion_.Release(true);
            return false;
        }
        captured_ = view->frame;
        bindings_ = std::move(bindings);
        index_ = 0;
        time_ = 0;
        tickRate_ = 0;
        view->previous_.reset();
        events_.clear();
        paused_ = complete_ = false;
        view->owned_ = active_ = cut_ = true;
        try {
            view->frame = Sample(0, *group, height, true);
            Dispatch(-1, 0, false);
        } catch (...) {
            Stop();
            throw;
        }
        return true;
    }

    template <class Height> void Advance(double dt, Height&& height) {
        if (!std::isfinite(dt) || dt < 0)
            throw std::invalid_argument("invalid sequence delta");
        if (!active_)
            return;
        auto group = bindings_.group.lock();
        auto view = bindings_.output.lock();
        auto pins = motion_.Pin();
        if (!view || !group || !Valid(*group) || !motion_.Valid(group->members.size()))
            return Stop();
        if (paused_ || dt == 0)
            return;
        tickRate_ = 0;
        view->previous_.reset();
        Step(std::min(time_ + dt, asset_.duration), *group, *view, height, false);
    }

    // Absolute tick times avoid adding a rounded dt at every marker or cut.
    // Query before advancing to prepare the subjects for that simulation tick.
    double NextTickTime(uint32_t hz = 60) const {
        if (!hz)
            throw std::invalid_argument("zero sequence tick rate");
        if (!active_ || paused_)
            return time_;
        const double next =
            tickRate_ == hz ? tickOrigin_ + double(tickIndex_ + 1) / hz : time_ + 1.0 / hz;
        return std::min(next, asset_.duration);
    }

    template <class Height> void AdvanceTick(Height&& height, uint32_t hz = 60) {
        const double next = NextTickTime(hz);
        if (!active_)
            return;
        auto group = bindings_.group.lock();
        auto view = bindings_.output.lock();
        auto pins = motion_.Pin();
        if (!view || !group || !Valid(*group) || !motion_.Valid(group->members.size()))
            return Stop();
        if (paused_)
            return;
        if (tickRate_ != hz) {
            tickRate_ = hz;
            tickOrigin_ = time_;
            tickIndex_ = 0;
        }
        ++tickIndex_;
        const auto before = view->frame;
        tickCut_ = false;
        view->previous_.reset();
        Step(next, *group, *view, height, false);
        if (active_ && !tickCut_ && before.lens.has_value() == view->frame.lens.has_value())
            view->previous_ = before;
    }

    template <class Height> void Skip(Height&& height) {
        if (!active_)
            return;
        auto group = bindings_.group.lock();
        auto view = bindings_.output.lock();
        auto pins = motion_.Pin();
        if (!view || !group || !Valid(*group) || !motion_.Valid(group->members.size()))
            return Stop();
        Step(asset_.duration, *group, *view, height, true);
    }

    void Stop() {
        if (!active_)
            return;
        motion_.Release(true);
        if (auto view = bindings_.output.lock())
            Release(*view, true);
        active_ = false;
        bindings_ = {};
    }

    // Reconstruct from the actual host ticks (including the zero sample).
    // No effects or completion on seek, including an endpoint preview.
    template <class Height>
    bool Seek(double seconds, std::span<const ReplayStep> history, Height&& height) {
        if (!active_ || !(seconds >= 0 && seconds <= asset_.duration))
            return false;
        auto view = bindings_.output.lock();
        auto group = bindings_.group.lock();
        auto pins = motion_.Pin();
        if (!view || !group || !Valid(*group) || !motion_.Valid(group->members.size())) {
            Stop();
            return false;
        }
        size_t target = 0;
        while (target + 1 < asset_.clips.size() && asset_.clips[target + 1].start <= seconds)
            ++target;
        if (std::holds_alternative<CameraSequence::Shot>(asset_.clips[target].source) &&
            history.empty()) {
            index_ = target;
            time_ = seconds;
            view->frame = Sample(seconds, *group, height, true);
        } else {
            if (history.empty() || history.front().time != 0 || history.back().time != seconds)
                return false;
            double prior = -1;
            for (const auto& step : history) {
                if (!(step.time > prior) || !Valid(step.sample) ||
                    !motion_.Valid(step.sample.members.size()))
                    return false;
                prior = step.time;
            }
            index_ = 0;
            time_ = 0;
            view->frame = Sample(0, history.front().sample, height, true);
            for (const auto& step : history.subspan(1))
                Evaluate(step.time, step.sample, *view, height);
        }
        tickRate_ = 0;
        view->previous_.reset();
        cut_ = true;
        return true;
    }

  private:
    void Validate() {
        if (!(asset_.duration > 0) || !std::isfinite(asset_.duration) || !asset_.subjects.id ||
            !asset_.view.id || asset_.view.id == asset_.subjects.id ||
            asset_.subjects.name.empty() || asset_.view.name.empty() ||
            asset_.subjects.name == asset_.view.name || asset_.clips.empty())
            throw std::invalid_argument("invalid camera sequence roles or duration");
        auto& clips = asset_.clips;
        for (const auto& clip : clips)
            if (!std::isfinite(clip.start) || !std::isfinite(clip.duration))
                throw std::invalid_argument("non-finite camera clip time");
        std::stable_sort(clips.begin(), clips.end(), [](const auto& a, const auto& b) {
            return a.start < b.start;
        });
        double end = 0;
        uint32_t previous = 0;
        std::set<uint32_t> ids;
        for (const auto& c : clips) {
            if (!c.id || !ids.insert(c.id).second || c.view != asset_.view.id ||
                c.subjects != asset_.subjects.id || !(c.duration > 0) ||
                !(c.start + c.duration > c.start && c.start + c.duration <= asset_.duration))
                throw std::invalid_argument("invalid camera clip " + std::to_string(c.id));
            if (c.start != end)
                throw std::invalid_argument("camera channel gap or overlap between clips " +
                                            std::to_string(previous) + " and " +
                                            std::to_string(c.id));
            end = c.start + c.duration;
            previous = c.id;
            uint32_t state = UINT32_MAX;
            if (auto* shot = std::get_if<CameraSequence::Shot>(&c.source)) {
                state = bank_.machine.State(shot->state);
                if (state == UINT32_MAX || !(shot->rate > 0 && shot->offset >= 0) ||
                    !std::isfinite(shot->offset + shot->rate * c.duration))
                    throw std::invalid_argument("invalid authored shot " + shot->state);
            }
            // A skip may evaluate a complete reactive clip synchronously.
            // Bound catch-up to one day of quarter-second updates per clip.
            if (state == UINT32_MAX && c.duration > 86400)
                throw std::invalid_argument("reactive clip exceeds replay budget");
            states_.push_back(state);
        }
        if (end != asset_.duration)
            throw std::invalid_argument("incomplete camera channel");
        SequenceMotionPlayer::Validate(asset_.motion,
                                       asset_.duration,
                                       ids,
                                       {asset_.subjects.id, asset_.view.id},
                                       {asset_.subjects.name, asset_.view.name});
        auto& markers = asset_.markers;
        for (const auto& m : markers)
            if (!(m.seconds >= 0 && m.seconds <= end))
                throw std::invalid_argument("invalid camera marker");
        std::stable_sort(markers.begin(), markers.end(), [](const auto& a, const auto& b) {
            return a.seconds < b.seconds;
        });
        double available = 0;
        for (const auto& cue : asset_.subtitles) {
            if (!(available <= cue.start && cue.start < cue.end && cue.end <= asset_.duration) ||
                cue.text.find_first_not_of(" \t\r\n") == std::string::npos ||
                cue.text.find('\0') != std::string::npos ||
                cue.speaker.find_first_of("\r\n\0", 0, 3) != std::string::npos)
                throw std::invalid_argument("invalid or overlapping sequence subtitle");
            available = cue.end;
        }
    }

    bool Valid(const SequenceSubjects& g) const {
        return !g.members.empty() && g.aspect > 0 && std::isfinite(g.aspect) &&
               (!g.alternate || !bank_.alternateShots.empty());
    }

    template <class Height>
    CinematicFrame Sample(double at, const SequenceSubjects& g, Height& height, bool entering) {
        if (entering)
            rig_.Reset();
        rig_.SetAlternate(g.alternate);
        const auto& clip = asset_.clips[index_];
        CinematicFrame frame;
        if (const auto* shot = std::get_if<CameraSequence::Shot>(&clip.source)) {
            const double seconds = shot->offset + (at - clip.start) * shot->rate;
            const auto state = states_[index_];
            const auto& table = g.alternate ? bank_.alternateShots : bank_.shots;
            const auto& keys = table[state].lensKeys;
            const auto end =
                std::max(table[state].moveSeconds, keys.empty() ? 0.f : keys.back().seconds);
            frame = rig_.SampleShot(state,
                                    float(std::min(seconds, double(end))),
                                    motion_.Sample(at, g.members),
                                    g.motion,
                                    g.aspect,
                                    height);
        } else {
            // The camera caps a tick at 250 ms. Split large host updates
            // without advancing past the active clip's endpoint.
            double remaining = entering ? 0 : at - time_;
            do {
                const double dt = std::min(remaining, .25);
                const double sampleTime = at - (remaining - dt);
                frame = rig_.Update(
                    float(dt), motion_.Sample(sampleTime, g.members), g.motion, g.aspect, height);
                if (frame.cut)
                    tickCut_ = cut_ = true;
                remaining -= dt;
            } while (remaining > 0);
        }
        if (entering || g.alternate != alternate_)
            tickCut_ = cut_ = true;
        alternate_ = g.alternate;
        frame.cut = false;
        return frame;
    }

    template <class Height>
    void Evaluate(double to, const SequenceSubjects& g, SequenceView& view, Height& height) {
        while (index_ + 1 < asset_.clips.size() && asset_.clips[index_ + 1].start <= to) {
            const auto boundary = asset_.clips[index_ + 1].start;
            if (boundary > time_)
                Sample(boundary, g, height, false);
            ++index_;
            time_ = boundary;
            view.frame = Sample(time_, g, height, true);
        }
        if (to > time_)
            view.frame = Sample(to, g, height, false);
        time_ = to;
    }

    void Dispatch(double from, double to, bool skip) {
        auto it = std::upper_bound(asset_.markers.begin(),
                                   asset_.markers.end(),
                                   from,
                                   [](double t, const auto& m) { return t < m.seconds; });
        for (; it != asset_.markers.end() && it->seconds <= to; ++it)
            if (!skip || it->onSkip)
                events_.push_back(it->id);
    }
    template <class Height>
    void Step(double to, const SequenceSubjects& g, SequenceView& view, Height& height, bool skip) {
        const double before = time_;
        Evaluate(to, g, view, height);
        Dispatch(before, to, skip);
        if (to == asset_.duration) {
            motion_.Release(asset_.exit == CameraSequence::Exit::Restore);
            Release(view, asset_.exit == CameraSequence::Exit::Restore);
            active_ = false;
            complete_ = true;
            bindings_ = {};
        }
    }
    void Release(SequenceView& view, bool restore) {
        if (restore)
            view.frame = captured_;
        view.previous_.reset();
        view.owned_ = false;
        cut_ = true;
    }

    CameraSequence asset_;
    const CinematicCameraAsset& bank_;
    CinematicCamera rig_;
    SequenceMotionPlayer motion_;
    Bindings bindings_{};
    CinematicFrame captured_{};
    std::vector<uint32_t> states_, events_;
    size_t index_ = 0;
    double time_ = 0;
    double tickOrigin_ = 0;
    uint64_t tickIndex_ = 0;
    uint32_t tickRate_ = 0;
    bool tickCut_ = false;
    bool active_ = false, cut_ = false, paused_ = false, complete_ = false, alternate_ = false;
};
} // namespace tour

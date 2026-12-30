// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: LicenseRef-Tourmaline-Community-1.0

#pragma once

#include "GraphEvents.h"
#include <Engine/Audio/audio.h>

namespace app {
class AudioGraphs;
}

namespace app::audio {

// Borrows the graph service and profile tables during creation. Emitters
// own their program and engine instance and can outlive this factory.
// As with AudioInstance, the host engine MUST outlive the emitters.
class GraphBackend final : public IBackend {
  public:
    GraphBackend(AudioGraphs& graphs, const Profile* profiles, size_t count)
        : graphs_(graphs), profiles_(profiles), count_(count) {}
    std::unique_ptr<IEmitter> createEmitter(const char* role, uint32_t seed,
                                             std::string& error) override;

  private:
    AudioGraphs& graphs_;
    const Profile* profiles_;
    size_t count_;
};

// Takes ownership of one live instance. Only the adapter knows that an
// event becomes a cue on a single graph rather than an arbitrary action.
class GraphEmitter final : public IEmitter {
  public:
    GraphEmitter(tour::AudioEngine& engine, tour::AudioInstance instance, Program program)
        : engine_(engine), instance_(instance), program_(std::move(program)) {}
    GraphEmitter(const GraphEmitter&) = delete;
    GraphEmitter& operator=(const GraphEmitter&) = delete;
    ~GraphEmitter() override { engine_.DestroyInstance(instance_.handle()); }

    void enableTrace(bool enabled) override {
        if (!enabled)
            trace_.reset();
        else if (!trace_)
            trace_ = std::make_unique<EventTrace>();
    }
    const EventTrace* trace() const override { return trace_.get(); }
    Playback playback() const override {
        if (!instance_)
            return Playback::Inactive;
        return instance_.playing() ? Playback::Playing : Playback::Stopped;
    }

    bool post(const char* event, std::optional<float> fadeSeconds = std::nullopt) override {
        Dispatch d{UINT32_MAX, 0};
        Outcome result = Outcome::Accepted;
        if (fadeSeconds && (!std::isfinite(*fadeSeconds) || *fadeSeconds < 0))
            result = Outcome::InvalidFade;
        else if (!instance_)
            result = Outcome::Inactive;
        else if (!program_.resolve(event, d))
            result = Outcome::NoRoute;
        d.fadeSeconds = fadeSeconds.value_or(d.fadeSeconds);
        if (trace_) {
            auto& e = trace_->record(Operation::Post, result, event);
            e.cue = d.cue;
            e.fadeSeconds = d.fadeSeconds;
        }
        if (result != Outcome::Accepted)
            return false;
        last_ = d;
        if (d.fadeSeconds > 0)
            instance_.crossFade(d.cue, d.fadeSeconds);
        else
            instance_.playCue(d.cue);
        return true;
    }
    // Diagnostic only. Last accepted request, even after stop. This is
    // not evidence that the asynchronous mixer completed a transition.
    const Dispatch* lastDispatch() const { return last_.cue == UINT32_MAX ? nullptr : &last_; }

    bool setSwitch(const char* group, const char* value) override {
        Outcome result = Outcome::Accepted;
        if (!instance_)
            result = Outcome::Inactive;
        else if (!program_.setSwitch(group, value))
            result = Outcome::UnknownSwitch;
        if (trace_)
            trace_->record(Operation::Switch, result, group, value);
        return result == Outcome::Accepted;
    }
    bool setParameter(const char* name, float value) override {
        Outcome result = Outcome::Accepted;
        uint32_t writes = 0;
        auto write = [&](uint32_t id, float v) {
            instance_.set(id, v);
            ++writes;
        };
        if (!instance_)
            result = Outcome::Inactive;
        else if (!std::isfinite(value))
            result = Outcome::InvalidInput;
        else if (!program_.apply(name, value, write))
            result = Outcome::UnknownControl;
        if (trace_) {
            auto& e = trace_->record(Operation::Parameter, result, name);
            e.input = value;
            e.writes = writes;
        }
        return result == Outcome::Accepted;
    }
    bool stop() override {
        const bool active = bool(instance_);
        if (trace_)
            trace_->record(Operation::Stop, active ? Outcome::Accepted : Outcome::Inactive);
        if (active)
            instance_.stop();
        return active;
    }

  private:
    std::unique_ptr<EventTrace> trace_;
    tour::AudioEngine& engine_;
    tour::AudioInstance instance_;
    Program program_;
    Dispatch last_{UINT32_MAX, 0};
};

} // namespace app::audio

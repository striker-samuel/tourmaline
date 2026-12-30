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

    bool post(const char* event, std::optional<float> fadeSeconds = std::nullopt) override {
        if (fadeSeconds && (!std::isfinite(*fadeSeconds) || *fadeSeconds < 0))
            return false;
        Dispatch d{};
        if (!instance_ || !program_.resolve(event, d))
            return false;
        d.fadeSeconds = fadeSeconds.value_or(d.fadeSeconds);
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
        return instance_ && program_.setSwitch(group, value);
    }
    bool setParameter(const char* name, float value) override {
        return instance_ && program_.apply(name, value, [&](uint32_t id, float v) {
            instance_.set(id, v);
        });
    }
    bool stop() override {
        if (!instance_)
            return false;
        instance_.stop();
        return true;
    }

  private:
    tour::AudioEngine& engine_;
    tour::AudioInstance instance_;
    Program program_;
    Dispatch last_{UINT32_MAX, 0};
};

} // namespace app::audio

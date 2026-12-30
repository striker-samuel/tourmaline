// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: LicenseRef-Tourmaline-Community-1.0

#pragma once

#include "EventTrace.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace app::audio {

// One game-thread emitter. Names are borrowed for the call only. Success
// means accepted, never that a mixer has produced audible samples yet.
// Destroy emitters before the host shuts down (GameBehaviour::onStop).
struct IEmitter {
    virtual ~IEmitter() = default;
    // Omit the duration to use the authored transition.
    virtual bool post(const char* event, std::optional<float> fadeSeconds = std::nullopt) = 0;
    virtual bool setSwitch(const char* group, const char* value) = 0;
    virtual bool setParameter(const char* name, float value) = 0;
    virtual bool stop() = 0;

    // Optional game-thread diagnostics. A backend can support either
    // independently. The trace expires at disable or emitter destruction.
    virtual void enableTrace(bool) {}
    virtual const EventTrace* trace() const { return nullptr; }
    virtual Playback playback() const { return Playback::Unknown; }
};

// The game names a role, e.g. "forest". Only the backend knows its assets,
// routing and object identity. A backend may ignore the variation seed.
struct IBackend {
    virtual ~IBackend() = default;
    [[nodiscard]] virtual std::unique_ptr<IEmitter>
    createEmitter(const char* role, uint32_t seed, std::string& error) = 0;
};

} // namespace app::audio

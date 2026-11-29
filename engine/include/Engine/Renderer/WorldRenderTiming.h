// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace engine {

// All inputs come from the application. No fixed/variable-step policy here.
// The shader clock can pause or seek independently of exposure/presentation.
// A positive particle step explicitly opts into one GPU emit/sim dispatch
// during this render; it is NOT a queue or a general simulation scheduler.
struct WorldRenderTiming {
    double shaderTimeSeconds = 0.0;
    float shaderDeltaSeconds = 0.0f;
    float presentationDeltaSeconds = 0.0f;
    float particleStepSeconds = 0.0f;
    uint32_t particleTick = 0;
};

// Render-thread only. Last publication wins; a render consumes the deltas
// exactly once and retains absolute shader time for additional views/renders.
class WorldRenderTimingMailbox {
  public:
    void Set(const WorldRenderTiming& timing) {
        m_next = timing;
    }

    [[nodiscard]] WorldRenderTiming Consume() {
        const WorldRenderTiming result = m_next;
        m_next.shaderDeltaSeconds = 0.0f;
        m_next.presentationDeltaSeconds = 0.0f;
        m_next.particleStepSeconds = 0.0f;
        return result;
    }

  private:
    WorldRenderTiming m_next{};
};

} // namespace engine

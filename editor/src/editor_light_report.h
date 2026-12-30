// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#if defined(DS_DEBUG_VIZ)
#include "editor_light_tiles.h"
#include <Engine/Renderer/WorldRenderer.h>

namespace editor::lighting {
class Report final : public tour::DsTileObserver {
  public:
    Report();
    ~Report() override;
    void record(smvk::ResourceManager&,
                smvk::RenderGraph&,
                const smvk::DeferredShadows&,
                uint32_t flight,
                uint32_t sortedLight,
                const glm::mat4& unjittered,
                smvk::Extent2D render,
                smvk::Extent2D output,
                smvk::LogicalImageViewHandle target,
                tour::ProceduralPaths paths) override;
    void release(smvk::RenderGraph&) override;
    void invalidate(const char* why);
    void select(Mode next);
    bool active() const {
        return mode != Mode::Off;
    }
    void setReadback(bool enabled);
    void resetTimings() {
        history = {};
        paths = {};
        ++timingEpoch;
    }
    bool open{}, glyphs{}, overlay{true}, performance{}, readback{};
    bool proceduralOnly{};
    int ceiling{8};
    Mode mode{};
    uint64_t settings{}, bytes{};
    Session session;
    History history;
    tour::ProceduralPaths paths;
    Token next;
    std::vector<uint32_t> words;
    smvk::RetiredGpuTimings timings;

  private:
    uint64_t timingEpoch{};
    struct Gpu;
    std::unique_ptr<Gpu> gpu;
};
} // namespace editor::lighting
#endif

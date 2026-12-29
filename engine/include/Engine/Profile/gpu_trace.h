// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <span>
#include <string>
#include <vector>

namespace smvk {
struct RetiredGpuTimings;
}

namespace tour::profiler {

// Each column is one retired flight. Index 179 is always newest, including
// during warmup. Missing queries leave gaps rather than zero-duration passes.
class GpuTrace {
  public:
    static constexpr int Capacity = 180;
    static constexpr float BudgetMs = 1000.f / 60.f;
    enum Lane {
        Frame,
        Main,
        Shadows,
        Reflections,
        Volumetrics,
        Depth,
        TerrainDepth,
        PlacementDepth,
        Motion,
        Culling,
        GI,
        Post,
        Other,
        LaneCount
    };
    struct Pass {
        std::string name;
        double ms;
        Lane lane;
    };
    using Sample = std::array<float, LaneCount>;

    void Push(const smvk::RetiredGpuTimings& timing);
    void ToggleFreeze();
    void HoldPeak();
    void Select(int column);
    bool Held() const {
        return cursor_ >= 0;
    }
    int Index() const {
        return Held() ? cursor_ : Capacity - 1;
    }
    const Sample& At(int column) const;

    std::span<const Pass> SelectedPasses() const;

    std::vector<Pass> GroupedPasses(bool slowestFirst) const;

    // Called between NewFrame and AddPass on the host's ImGui context.
    void Draw(bool interactive);

  private:
    struct Ring {
        std::array<Sample, Capacity> frames{};
        std::array<std::vector<Pass>, Capacity> passes;
        int next = 0;
        int count = 0;
    };
    const Ring& History() const {
        return Held() ? frozen_ : live_;
    }
    // Keep recording while inspecting so unfreezing goes directly to live.
    Ring live_, frozen_;
    bool showPasses_ = false;
    bool slowestFirst_ = true;
    int cursor_ = -1;
};

} // namespace tour::profiler

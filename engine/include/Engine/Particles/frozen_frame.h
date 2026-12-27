// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Particles/motion_asset.h>
#include <Engine/Rendergraph/renderer.h>
#include <atomic>
#include <memory>

namespace tour::motion {
// Share one budget across all presenting views. Retired images still count
// until the RHI releases their final graphics submission.
class CaptureBudget {
  public:
    explicit CaptureBudget(uint64_t bytes = 96ull << 20);
    uint64_t limit() const;
    uint64_t used() const;
    uint64_t peak() const;
    uint64_t retiring() const;

  private:
    struct Ledger;
    std::shared_ptr<Ledger> ledger;
    friend class FrozenFrame;
};
struct View {
    uint64_t world{}, generation{};
    smvk::Extent2D extent{};
    smvk::Format format{};
    uint32_t x{}, y{};
};
struct FrameRoute {
    smvk::LogicalImageViewHandle target{};
    uint32_t x{}, y{};
    bool capture{};
};
enum class Phase { Idle, Pending, Active, Retiring };
struct CaptureStats {
    uint64_t captures{}, dropped{}, expired{}, bytes{}, started{}, revision{};
    uint32_t pieces{};
    std::string warning;
};
// Redirect the last resolved LDR pass on the trigger frame. Draw the
// captured shards to the original destination before any live UI. A
// swapchain needs color attachment usage only. Never sample the output.
class FrozenFrame {
  public:
    FrozenFrame();
    ~FrozenFrame();
    FrozenFrame(const FrozenFrame&) = delete;
    FrozenFrame& operator=(const FrozenFrame&) = delete;
    bool request(const Event&, uint64_t viewGeneration, std::shared_ptr<const Binding>);
    FrameRoute route(smvk::ResourceManager&,
                     smvk::RenderGraph&,
                     CaptureBudget&,
                     const View&,
                     uint64_t tick,
                     smvk::LogicalImageViewHandle output);
    void composite(smvk::RenderGraph&);
    void cancel(smvk::ResourceManager&, smvk::RenderGraph&);
    Phase phase() const;
    const CaptureStats& stats() const {
        return report;
    }

  private:
    struct State;
    std::unique_ptr<State> active;
    // One program per view, reused across triggers and attachment resizes.
    smvk::Holder<smvk::ShaderModuleHandle> vs, ps;
    smvk::ShaderProgram shader{};
    std::shared_ptr<const Binding> source;
    Event event{};
    uint64_t generation{};
    CaptureStats report;
    std::shared_ptr<std::atomic_uint32_t> retiring;
    bool reject(std::string why);
};

// Shared by the isolated Particle Lab and the GPU pixel tests. There is
// no scene or UI capture involved in rendering this animated test plate.
class CalibrationPlate {
  public:
    bool draw(smvk::ResourceManager&,
              smvk::RenderGraph&,
              smvk::LogicalImageViewHandle,
              smvk::Extent2D,
              uint32_t tick,
              uint32_t variant = 0);

  private:
    smvk::Holder<smvk::ShaderModuleHandle> vs, ps;
    smvk::ShaderProgram shader{};
};
} // namespace tour::motion

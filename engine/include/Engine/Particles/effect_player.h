// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Particles/effect_plan.h>
#include <Engine/Particles/frozen_frame.h>
#include <Engine/Particles/motion_gpu.h>
#include <glm/gtc/quaternion.hpp>

namespace tour::motion {
struct Launch {
    uint32_t instance{}, generation{};
    glm::vec3 origin{};
    glm::quat rotation{1, 0, 0, 0};
    uint32_t seed{};
    bool strict{};
    PoseProvider pose; // stable simulation mesh, independent of visual LOD
    // Nonzero requires pose to supply this many deformed positions at
    // every attached tick. Zero retains rigid motion for custom targets.
    uint32_t surfaceVertices{};
};
struct Playback {
    uint64_t revision{}, started{};
    uint32_t generation{}, sprites{}, meshes{};
    std::map<uint32_t, Stats> sinks;
    std::string warning;
};

// A single world/view pair. Submit game events between frames. Playback
// advances only on the application clock. Repeated renders stay on tick.
class EffectPlayer {
  public:
    explicit EffectPlayer(uint64_t world = 1,
                          uint64_t view = 1,
                          CaptureBudget captures = CaptureBudget{},
                          uint32_t worldSlots = 2 * maxSlots);
    ~EffectPlayer();
    EffectPlayer(const EffectPlayer&) = delete;
    EffectPlayer& operator=(const EffectPlayer&) = delete;
    bool play(const EffectPlan&,
              const Launch&,
              std::string& error,
              const SourceProvider& provider = {},
              std::span<const Override> overrides = {});
    bool stop(uint32_t instance, uint32_t generation);
    void advance(double seconds);
    uint64_t tick() const {
        return clock;
    }
    const Playback* inspect(uint32_t instance) const;
    const auto& instances() const {
        return reports;
    }
    const Budget& slots() const {
        return budget;
    }
    const FrozenFrame& screen() const {
        return overlay;
    }
    bool hasSprites() const;
    bool hasMeshes() const;
    void appendSprites(std::vector<smvk::ParticleEmitterGpu>&, uint32_t limit);
    void appendMeshes(std::vector<smvk::MeshParticleEmitterGpu>&, uint32_t limit, uint32_t bins);

    // Graph owner only. Record once per presentation, after MSAA resolve.
    void record(smvk::ResourceManager&,
                smvk::RenderGraph&,
                uint32_t flights,
                uint32_t flight,
                const glm::mat4& viewProjection,
                smvk::Extent2D extent,
                smvk::LogicalImageViewHandle color,
                smvk::LogicalImageViewHandle depth,
                const PieceLighting& light = {});
    FrameRoute route(smvk::ResourceManager&,
                     smvk::RenderGraph&,
                     smvk::LogicalImageViewHandle output,
                     smvk::Extent2D extent,
                     smvk::Format format,
                     uint32_t x = 0,
                     uint32_t y = 0);
    void composite(smvk::RenderGraph&);
    void clear(smvk::ResourceManager&, smvk::RenderGraph&);

  private:
    struct Instance;
    std::map<uint32_t, std::unique_ptr<Instance>> live;
    std::map<uint32_t, Playback> reports;
    uint64_t world, view, clock{}, sequence{};
    double fraction{};
    Budget budget;
    CaptureBudget captures;
    FrozenFrame overlay;
    uint32_t screenOwner{};
};
} // namespace tour::motion

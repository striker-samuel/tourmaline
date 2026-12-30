// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Particles/motion_asset.h>
#include <Engine/Rendergraph/meshparticles.h>
#include <functional>
#include <memory>

namespace tour::motion {
struct Counters {
    uint32_t requested{}, granted{}, expired{}, dropped{};
};
struct Budget {
    uint32_t limit = maxSlots;
    uint32_t continuous{}, reserved{};
    // Only opt-in deformed targets reserve position storage. Includes
    // all in-flight presentations and all sampled catch-up ticks.
    size_t poseLimitBytes = 16u << 20;
    size_t poseBytes{};
    uint32_t available() const {
        return limit - std::min(uint64_t(limit), uint64_t(continuous) + reserved);
    }
};
struct Sample {
    glm::mat4 model{1};
    uint64_t topology{};
    bool release{};
    // Mesh-local positions in original vertex order. Consumed before
    // the next callback. Return an empty span on loss of the skin stream.
    std::span<const glm::vec4> positions{};
};
using PoseProvider = std::function<Sample(uint32_t ageTicks)>;
// Irradiance already includes the Lambert factor. The defaults are
// studio illumination for a view with no world (Particle Lab).
struct alignas(16) PieceLighting {
    glm::vec4 toSun{.35f, .8f, .55f, 0.f};
    glm::vec4 sun{.9f, .9f, .9f, 0.f};
    glm::vec4 sky{.25f, .25f, .25f, 0.f};
};
static_assert(sizeof(PieceLighting) == 48);
struct Stats {
    Counters counts;                           // host grant and lifecycle
    Counters measured;                         // last retired GPU sample for this trigger
    uint64_t measuredTick{}, measurementAge{}; // age in presentations
    bool hasMeasurement{};
    uint64_t frame{}, key{};
    size_t bytes{}, poseBytes{};
    bool expired{}, released{};
    std::string warning;
};

// A separately reserved burst per active owner/sink. No continuous row or
// compute work until the host explicitly installs a compiled binding.
// Release with the graph and world budget alive, outside pass recording.
class Burst {
  public:
    Burst();
    ~Burst();
    Burst(const Burst&) = delete;
    Burst& operator=(const Burst&) = delete;
    bool create(smvk::ResourceManager&,
                smvk::RenderGraph&,
                uint32_t flights,
                const Binding&,
                Budget&,
                bool strict = false,
                uint32_t surfaceVertices = 0);
    void destroy(smvk::RenderGraph&, Budget&);
    bool trigger(const Event&);
    // Restart at a new generation with the same immutable resources.
    // A parameter-only edit never re-creates shader modules or descriptors.
    bool retune(const Plan&, glm::vec4 color, float size, const Event&);
    // When the preview is parked, collect pending counts on its next
    // retired flight without issuing draw or simulation work.
    void collect(smvk::ResourceManager&, uint32_t flight);
    // Record once per presentation, including catch-up. The provider
    // returns the simulation pose, independent of visibility or camera LOD.
    bool prepare(smvk::ResourceManager&,
                 smvk::RenderGraph&,
                 uint32_t flight,
                 uint64_t tick,
                 const glm::mat4& viewProjection,
                 const PoseProvider& source = {},
                 const PieceLighting& light = {});
    void draw(smvk::RenderGraph&, smvk::RenderPass&, bool depth = true);
    const Stats& stats() const {
        return report;
    }
    // For test and diagnostic readback only. No synchronous runtime reads.
    const smvk::MeshParticles* mesh() const;
    smvk::BufferHandle identities() const;
    smvk::BufferHandle counters() const;

  private:
    struct State;
    std::unique_ptr<State> gpu;
    Stats report;
};
} // namespace tour::motion

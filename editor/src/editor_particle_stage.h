// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Particles/frozen_frame.h>
#include <Engine/Particles/motion_gpu.h>
#include <Engine/Rendergraph/particles.h>
#include <array>
#include <imgui.h>
#include <vector>

namespace editor::particles {
// Allocated on the first visible isolated preview. The editor and all
// detached panels share this one fixed target and pool.
struct Stage {
    static constexpr smvk::Extent2D extent{512, 320};
    static constexpr uint32_t capacity = 8192;
    smvk::Particles pool;
    smvk::Holder<smvk::ImageHandle> image;
    smvk::Holder<smvk::ImageViewHandle> view;
    smvk::LogicalImageViewHandle logical{};
    smvk::Holder<smvk::BufferHandle> uniforms;
    smvk::LogicalBufferHandle uniformLogical{};
    ImTextureID texture{};
    uint64_t revision{}, frame{}, shown{};
    std::array<float, 3> camera{};
    bool orthographic = false;
    std::vector<smvk::ParticleEmitterGpu> lastRows;
    uint32_t generation{}, rowCount{};
    bool project{};
    tour::motion::Budget budget;
    std::map<uint32_t, tour::motion::Burst> bursts;
    smvk::Holder<smvk::ImageHandle> depth;
    smvk::Holder<smvk::ImageViewHandle> depthView;
    smvk::LogicalImageViewHandle depthLogical{};
    tour::motion::FrozenFrame screen;
    tour::motion::CalibrationPlate plate;
    tour::motion::CaptureBudget captures{8ull << 20};
    uint32_t screenSink{};
    void releaseMotion(smvk::ResourceManager&, smvk::RenderGraph&);
    bool prepareDepth(smvk::ResourceManager&, smvk::RenderGraph&);
};
} // namespace editor::particles

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Graph/procedural_frame.h>
#include <Engine/Graph/procedural_map.h>

namespace app::bistro {

// Game code publishes the current motion samples once after simulation.
// The procedural consumer owns all visual policy, including fields and sprites.
struct MotionSamples {
    using Body = tour::ProceduralFrame::Body;
    std::array<Body, tour::WindVolumes::Capacity> bodies{};
    unsigned count = 0;
};

using tour::MapEcotopes;
} // namespace app::bistro

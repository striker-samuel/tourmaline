// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/RHI/FrameConfig.h>
#include <Engine/RHI/table.h>
#include <Engine/Rendergraph/forwardplus.h>
namespace tour {
// ForwardPlusDecal is a WORLD-space, frame-packaged GPU descriptor.
// The WorldPage ::tour::SceneDecal remains the authored host abstraction.
using Decals = smvk::table::
    Table<smvk::ForwardPlusDecal, smvk::limits::MaxFramesInFlight, smvk::table::Layout::Packed>;
static_assert(Decals::DataLayout::Stride == 128);
} // namespace tour

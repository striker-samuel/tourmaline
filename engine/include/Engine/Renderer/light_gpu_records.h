// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/RHI/FrameConfig.h>
#include <Engine/RHI/table.h>
#include <Engine/Rendergraph/forwardplus.h>
namespace tour {
// Full raw GPU light ABI, including frame-derived shadowTile/mapIndex.
// Source parameters stay separate from the sorted frame snapshot.
// WorldRenderer uploads that snapshot and the probe tail via one FrameSlice.
using Lights = smvk::table::
    Table<smvk::ForwardPlusLight, smvk::limits::MaxFramesInFlight, smvk::table::Layout::Packed>;
static_assert(Lights::DataLayout::Stride == 96);
} // namespace tour

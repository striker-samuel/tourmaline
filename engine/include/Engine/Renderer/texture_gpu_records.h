// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/RHI/FrameConfig.h>
#include <Engine/RHI/table.h>
#include <Engine/Renderer/gfx_types.h>
namespace tour {
// TextureMeta is addressed by BINDLESS slot in existing shaders. Stable
// record handles and bindless indices differ: a future producer must keep an
// explicit mapping rather than assume generation slots == descriptor slots.
using TextureMetadata =
    smvk::table::Table<TextureMeta, smvk::limits::MaxFramesInFlight, smvk::table::Layout::Packed>;
static_assert(TextureMetadata::DataLayout::Stride == 8);
} // namespace tour

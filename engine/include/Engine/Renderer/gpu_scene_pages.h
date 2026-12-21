// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// GPU-scene storage keeps a single contiguous buffer device address per table.
// A "page" here is a fixed row-capacity growth quantum INSIDE that buffer,
// not an independently bound VkBuffer; existing shaders index rows directly.

#include <Engine/RHI/gpu_data.h>
#include <Engine/Renderer/gpu_scene.h>

namespace tour::gpu_scene {
inline constexpr size_t kGpuScenePageBytes = smvk::table::PageSize;
template <typename Payload> using TablePageLayout = smvk::table::PageLayout<Row<Payload>>;
} // namespace tour::gpu_scene

// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/RHI/FrameConfig.h>
#include <Engine/RHI/table.h>
#include <Engine/Renderer/mesh.h>
#include <cstddef>

namespace tour {
// Authored material identity remains engine-owned; raw GPU ABI is unchanged.
// Stable external indices match MaterialsBuffer.mats[worldMaterialId].
// CPU material pools remain the host source; this publishes resolved GPU rows.
using Materials = smvk::table::
    Table<MaterialValues, smvk::limits::MaxFramesInFlight, smvk::table::Layout::Indexed>;
static_assert(Materials::DataLayout::Stride == 128);
// Exact packed shader layout: bytewise equality must not observe padding.
static_assert(offsetof(tour::MaterialValues, ambient) == 0);
static_assert(offsetof(tour::MaterialValues, diffuse) == 16);
static_assert(offsetof(tour::MaterialValues, textures) == 32);
static_assert(offsetof(tour::MaterialValues, textures2) == 48);
static_assert(offsetof(tour::MaterialValues, params) == 64);
static_assert(offsetof(tour::MaterialValues, params2) == 80);
static_assert(offsetof(tour::MaterialValues, emissiveFactor) == 96);
static_assert(offsetof(tour::MaterialValues, layerMaterials) == 112);
} // namespace tour

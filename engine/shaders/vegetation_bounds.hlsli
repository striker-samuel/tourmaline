// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
namespace tour::placement_shared {
#endif

// Local units. Keep the vertex displacement caps and every culling stage
// in sync. Footings, hanging snow and litter have their own deformation
// and are not covered by the permanent tree bound.
static const float VegetationWindLimit = .25f;
static const float CanopyRootDrop = 1.5f;
static const float CanopyRootHeight = 1.35f;

inline float PermanentCanopyPadding(float centerY, float radius)
{
    // Test the lowest point of the sphere, not the height of its pivot.
    return VegetationWindLimit + (centerY - radius <= CanopyRootHeight ? CanopyRootDrop : 0.f);
}

#ifdef __cplusplus
} // namespace tour::placement_shared
#endif
